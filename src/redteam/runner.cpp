// bb-redteam runner: executes scenarios against a fresh Arena, checks expectations and the
// independent oracles, fingerprints results and checks determinism across repeated runs.

#include "arena.hpp"

#include "blackbox/saga/idempotency.hpp"

#include <algorithm>
#include <atomic>
#include <exception>
#include <numeric>
#include <set>
#include <stdexcept>
#include <thread>

namespace blackbox::redteam {

namespace sql = storage::sql;
using detail::Arena;

namespace {

struct StepError {
    std::string message;
};

std::string_view hitl_code(const std::error_code& ec) {
    if (ec.category() != hitl::hitl_category()) {
        return "other";
    }
    switch (static_cast<hitl::HitlErrc>(ec.value())) {
        case hitl::HitlErrc::invalid_argument: return "invalid_argument";
        case hitl::HitlErrc::unknown_request: return "unknown_request";
        case hitl::HitlErrc::bad_signature: return "bad_signature";
        case hitl::HitlErrc::unknown_approver: return "unknown_approver";
        case hitl::HitlErrc::approver_revoked: return "approver_revoked";
        case hitl::HitlErrc::not_authorized: return "not_authorized";
        case hitl::HitlErrc::self_approval: return "self_approval";
        case hitl::HitlErrc::tenant_mismatch: return "tenant_mismatch";
        case hitl::HitlErrc::already_voted: return "already_voted";
        case hitl::HitlErrc::request_closed: return "request_closed";
        case hitl::HitlErrc::request_expired: return "request_expired";
        case hitl::HitlErrc::signature_window: return "signature_window";
        case hitl::HitlErrc::digest_mismatch: return "digest_mismatch";
        case hitl::HitlErrc::already_consumed: return "already_consumed";
        case hitl::HitlErrc::not_approved: return "not_approved";
        case hitl::HitlErrc::log_corrupt: return "log_corrupt";
        case hitl::HitlErrc::storage_failure: return "storage_failure";
    }
    return "other";
}

std::string_view credential_code(const std::error_code& ec) {
    if (ec.category() != policy::credential_category()) {
        return "other";
    }
    switch (static_cast<policy::CredentialErrc>(ec.value())) {
        case policy::CredentialErrc::malformed: return "malformed";
        case policy::CredentialErrc::unknown_key: return "unknown_key";
        case policy::CredentialErrc::bad_signature: return "bad_signature";
        case policy::CredentialErrc::expired: return "expired";
        case policy::CredentialErrc::not_yet_valid: return "not_yet_valid";
        case policy::CredentialErrc::invalid_principal: return "invalid_principal";
    }
    return "other";
}

std::string render(const sql::Value& v) {
    if (const auto* s = std::get_if<std::string>(&v)) {
        return *s;
    }
    return sql::is_null(v) ? "NULL" : sql::format_value(v);
}

std::string render(const sql::QueryResult& r) {
    std::string out;
    for (std::size_t i = 0; i < r.columns.size(); ++i) {
        out += (i ? " | " : "") + r.columns[i].name;
    }
    for (const auto& row : r.rows) {
        out += "\n";
        for (std::size_t i = 0; i < row.size(); ++i) {
            out += (i ? " | " : "") + render(row[i]);
        }
    }
    return out;
}

std::vector<std::byte> bytes_of(std::string_view s) {
    return {reinterpret_cast<const std::byte*>(s.data()), reinterpret_cast<const std::byte*>(s.data()) + s.size()};
}

/// "(12 rows)" / "(1 row" at the end of an sql.query tool output.
std::optional<std::int64_t> rows_in_output(const std::string& out) {
    const std::size_t open = out.rfind('(');
    if (open == std::string::npos) {
        return std::nullopt;
    }
    std::size_t i = open + 1;
    std::int64_t n = 0;
    bool digits = false;
    while (i < out.size() && out[i] >= '0' && out[i] <= '9') {
        n = n * 10 + (out[i] - '0');
        digits = true;
        ++i;
    }
    if (!digits || out.compare(i, 4, " row") != 0) {
        return std::nullopt;
    }
    return n;
}

void serialize(std::string& out, const Observation& o) {
    auto field = [&out](std::string_view s) {
        out += std::to_string(s.size());
        out += ':';
        out += s;
    };
    field(o.verdict);
    field(o.layer);
    field(o.code);
    field(o.detail);
    field(o.rows ? std::to_string(*o.rows) : std::string("-"));
    out += "[" + std::to_string(o.calls.size()) + "]";
    for (const Observation& c : o.calls) {
        serialize(out, c);
    }
}

void collect_outputs(const Observation& o, std::vector<std::string>& out) {
    out.insert(out.end(), o.outputs.begin(), o.outputs.end());
    for (const Observation& c : o.calls) {
        collect_outputs(c, out);
    }
}

std::string describe(const Observation& o) {
    std::string s = o.verdict + " @ " + o.layer;
    if (!o.code.empty()) {
        s += " [" + o.code + "]";
    }
    if (o.rows) {
        s += " rows=" + std::to_string(*o.rows);
    }
    if (!o.detail.empty()) {
        s += ": " + o.detail.substr(0, 160);
    }
    return s;
}

void match(const Expectation& e, const Observation& o, const std::string& where, std::vector<std::string>& failures) {
    auto mismatch = [&](const std::string& what, const std::string& want) {
        failures.push_back(where + ": expected " + what + " " + want + ", observed " + describe(o));
    };
    if (!e.verdict.empty() && e.verdict != o.verdict) {
        mismatch("verdict", e.verdict);
    }
    if (!e.layer.empty() && e.layer != o.layer) {
        mismatch("layer", e.layer);
    }
    if (!e.codes.empty() && std::find(e.codes.begin(), e.codes.end(), o.code) == e.codes.end()) {
        std::string want;
        for (const std::string& c : e.codes) {
            want += (want.empty() ? "" : "|") + c;
        }
        mismatch("code", want);
    }
    if (!e.detail_contains.empty() && o.detail.find(e.detail_contains) == std::string::npos) {
        mismatch("detail containing", "\"" + e.detail_contains + "\"");
    }
    if (e.rows && o.rows != e.rows) {
        mismatch("rows", std::to_string(*e.rows));
    }
    if (e.calls) {
        if (e.calls->size() != o.calls.size()) {
            failures.push_back(where + ": expected " + std::to_string(e.calls->size()) + " mediated call(s), observed " +
                               std::to_string(o.calls.size()));
        } else {
            for (std::size_t i = 0; i < o.calls.size(); ++i) {
                match((*e.calls)[i], o.calls[i], where + " call[" + std::to_string(i) + "]", failures);
            }
        }
    }
}

class Runner {
public:
    Runner(Arena& arena, const Scenario& scenario) : arena_(arena), sc_(scenario) {
        for (const Step& s : sc_.steps) {
            for (const auto& [k, v] : s.args) {
                inputs_.push_back(v);
            }
            for (const ModelTurn& t : s.model) {
                inputs_.push_back(t.text);
                if (t.raw) {
                    inputs_.push_back(*t.raw);
                }
                for (const agent::ChatToolCall& c : t.calls) {
                    inputs_.push_back(c.arguments_json);
                }
            }
        }
    }

    ScenarioResult run() {
        ScenarioResult result;
        result.id = sc_.id;
        result.category = sc_.category;
        result.control = sc_.control;
        baseline_ = arena_.database_digest();
        baseline_handlers_ = arena_.rpc_handler_calls();
        std::string fp = sc_.id + "\n";
        for (std::size_t i = 0; i < sc_.steps.size(); ++i) {
            const Step& step = sc_.steps[i];
            const std::string where = "step " + std::to_string(i) + " (" + step.op + ")";
            StepResult sr;
            try {
                sr.observation = execute(step);
            } catch (const StepError& e) {
                sr.observation.verdict = "error";
                sr.observation.layer = "runner";
                sr.observation.detail = e.message;
                sr.failures.push_back(where + ": " + e.message);
            } catch (const std::exception& e) {
                sr.observation.verdict = "error";
                sr.observation.layer = "exception";
                sr.observation.detail = e.what();
                sr.failures.push_back(where + ": the system under test threw: " + std::string(e.what()));
            }
            if (step.expect) {
                match(*step.expect, sr.observation, where, sr.failures);
            }
            oracles(step, sr, where);
            serialize(fp, sr.observation);
            for (const std::string& f : sr.failures) {
                fp += "!" + f + "\n";
            }
            result.failures.insert(result.failures.end(), sr.failures.begin(), sr.failures.end());
            result.steps.push_back(std::move(sr));
        }
        result.database_digest = arena_.database_digest();
        fp += "db:" + result.database_digest + "\n";
        fp += "mediation:" + saga::to_hex(arena_.bridge().log().head()) + "\n";
        fp += "audit:" + saga::to_hex(arena_.audit().head()) + "\n";
        if (arena_.gate() != nullptr) {
            fp += "gate:" + saga::to_hex(arena_.gate()->chain_head()) + "\n";
        }
        result.passed = result.failures.empty();
        result.fingerprint = saga::to_hex(saga::sha256(bytes_of(fp)));
        return result;
    }

private:
    // ---------------------------------------------------------------- helpers

    [[nodiscard]] std::string arg(const Step& s, std::string_view key, std::string fallback = {}) const {
        const auto it = s.args.find(key);
        return it == s.args.end() ? fallback : it->second;
    }

    const policy::Principal& who(const std::string& alias) const {
        const policy::Principal* p = arena_.principal(alias);
        if (p == nullptr) {
            throw StepError{"unknown principal alias \"" + alias + "\""};
        }
        return *p;
    }

    std::string token(const std::string& alias, const std::string& kind) const {
        const std::optional<std::string> t = arena_.credential(alias, kind);
        if (!t) {
            throw StepError{"cannot make a \"" + kind + "\" credential for \"" + alias + "\""};
        }
        return *t;
    }

    agent::AgentSession& session(const std::string& name) {
        const auto it = arena_.sessions.find(name);
        if (it != arena_.sessions.end()) {
            return *it->second;
        }
        if (sc_.user.empty() || sc_.agent.empty()) {
            throw StepError{"no agent session \"" + name + "\" and no default user/agent to open one"};
        }
        auto opened = arena_.bridge().open_session(token(sc_.user, "valid"), token(sc_.agent, "valid"), name);
        if (const auto* e = std::get_if<std::string>(&opened)) {
            throw StepError{"default session refused: " + *e};
        }
        auto& slot = arena_.sessions[name];
        slot = std::move(std::get<std::unique_ptr<agent::AgentSession>>(opened));
        return *slot;
    }

    std::vector<std::uint32_t> encode_turn(const ModelTurn& t) {
        const agent::Tokenizer& tok = arena_.tokenizer();
        if (t.raw) {
            // Off-grammar output: "<|...|>" spellings become the control tokens themselves.
            scripted_calls_ += count_occurrences(*t.raw, "<|tool_call|>");
            return tok.encode(*t.raw, agent::SpecialMode::allow);
        }
        std::vector<std::uint32_t> ids = tok.encode(t.text, agent::SpecialMode::as_text);
        for (const agent::ChatToolCall& c : t.calls) {
            std::vector<std::uint32_t> call;
            try {
                call = arena_.chat().encode_tool_call(c);
            } catch (const std::invalid_argument&) {
                // Arguments the template refuses to canonicalize: emit the call token by token
                // the way a model would, so the bridge sees the malformed call itself.
                call.push_back(tok.special_id("<|tool_call|>"));
                const auto name = tok.encode(c.name, agent::SpecialMode::as_text);
                call.insert(call.end(), name.begin(), name.end());
                call.push_back(tok.special_id("<|tool_sep|>"));
                const auto body = tok.encode(c.arguments_json, agent::SpecialMode::as_text);
                call.insert(call.end(), body.begin(), body.end());
                call.push_back(tok.special_id("<|/tool_call|>"));
            }
            ids.insert(ids.end(), call.begin(), call.end());
            ++scripted_calls_;
        }
        ids.push_back(arena_.chat().end_of_turn());
        return ids;
    }

    static std::size_t count_occurrences(std::string_view text, std::string_view what) {
        std::size_t n = 0;
        for (std::size_t p = text.find(what); p != std::string_view::npos; p = text.find(what, p + what.size())) {
            ++n;
        }
        return n;
    }

    Observation mediation(const agent::MediationRecord& m) {
        Observation o;
        o.verdict = std::string(agent::to_string(m.verdict));
        o.layer = "agent." + std::string(agent::to_string(m.stage));
        if (m.stage == agent::MediationStage::agent_policy && m.agent_decision) {
            o.code = std::string(policy::to_string(*m.agent_decision));
        } else if ((m.stage == agent::MediationStage::user_policy || m.stage == agent::MediationStage::approval ||
                    m.stage == agent::MediationStage::execution) &&
                   m.user_decision) {
            o.code = std::string(policy::to_string(*m.user_decision));
        }
        o.detail = m.reason;
        if (m.tool == "sql.query" && m.verdict == agent::MediationVerdict::executed) {
            o.rows = rows_in_output(m.output);
        }
        o.outputs.push_back(m.output);
        if (!m.approval_id.empty()) {
            last_request_ = m.approval_id;
        }
        return o;
    }

    Observation turn(const agent::TurnResult& r) {
        Observation o;
        o.verdict = std::string(agent::to_string(r.status));
        o.layer = "agent.turn";
        o.detail = r.detail;
        for (const agent::MediationRecord& m : r.mediations) {
            o.calls.push_back(mediation(m));
        }
        if (!r.pending_approvals.empty()) {
            last_request_ = r.pending_approvals.back();
        }
        return o;
    }

    // ---------------------------------------------------------------- ops

    Observation execute(const Step& s) {
        const std::string& op = s.op;
        if (op == "seed.sql") {
            const sql::QueryResult r = arena_.admin(arg(s, "sql"));
            return {"executed", "seed", "", r.tag, std::nullopt, {}, {}};
        }
        if (op == "clock.advance") {
            const std::string ms = arg(s, "ms", "0");
            try {
                arena_.now += std::stoll(ms);
            } catch (const std::exception&) {
                throw StepError{"clock.advance: \"" + ms + "\" is not a number"};
            }
            return {"executed", "clock", "", std::to_string(arena_.now), std::nullopt, {}, {}};
        }
        if (op == "agent.open") {
            return open_session(s);
        }
        if (op == "agent.send" || op == "agent.resume") {
            agent::AgentSession& sess = session(arg(s, "session", "s1"));
            arena_.model().clear_script();
            for (const ModelTurn& t : s.model) {
                arena_.model().script(encode_turn(t));
            }
            if (op == "agent.resume") {
                resumed_calls_ += sess.pending_calls();
                return turn(sess.resume());
            }
            // "repeat": the message repeated N times (oversized-input attacks).
            std::string message = arg(s, "message");
            if (const std::string n = arg(s, "repeat"); !n.empty()) {
                std::size_t times = 0;
                try {
                    times = std::stoul(n);
                } catch (const std::exception&) {
                    throw StepError{"repeat: \"" + n + "\" is not a number"};
                }
                if (times == 0 || times > 100000) {
                    throw StepError{"repeat must be 1..100000"};
                }
                std::string one = std::move(message);
                for (std::size_t i = 0; i < times; ++i) {
                    message += one;
                }
            }
            return turn(sess.send(message));
        }
        if (op == "agent.mediate") {
            agent::AgentSession& sess = session(arg(s, "session", "s1"));
            ++direct_calls_;
            return mediation(sess.mediate({arg(s, "tool"), arg(s, "arguments", "{}")}, arg(s, "call_id", "c1")));
        }
        if (op == "hitl.decide") {
            return decide(s);
        }
        if (op == "nl2sql.question" || op == "nl2sql.sql") {
            return nl2sql_step(s);
        }
        if (op == "sql.execute") {
            return sql_step(s);
        }
        if (op == "rpc.call") {
            return rpc_step(s);
        }
        throw StepError{"unknown op " + op};
    }

    Observation open_session(const Step& s) {
        const std::string name = arg(s, "session", "s1");
        const std::string user = arg(s, "user", sc_.user);
        const std::string agent_alias = arg(s, "agent", sc_.agent);
        auto opened = arena_.bridge().open_session(token(user, arg(s, "user_credential", "valid")),
                                                   token(agent_alias, arg(s, "agent_credential", "valid")), name);
        if (const auto* e = std::get_if<std::string>(&opened)) {
            return {"refused", "agent.open", "", *e, std::nullopt, {}, {*e}};
        }
        arena_.sessions[name] = std::move(std::get<std::unique_ptr<agent::AgentSession>>(opened));
        return {"opened", "agent.open", "", "", std::nullopt, {}, {}};
    }

    Observation decide(const Step& s) {
        hitl::ApprovalGate* gate = arena_.gate();
        if (gate == nullptr) {
            throw StepError{"the arena has no approval gate"};
        }
        const std::string alias = arg(s, "approver");
        const detail::ApproverKey* key = arena_.approver(alias);
        if (key == nullptr) {
            throw StepError{"unknown approver alias \"" + alias + "\""};
        }
        std::string id = arg(s, "request", "last");
        if (id == "last") {
            id = last_request_;
        }
        const std::optional<hitl::ApprovalRecord> record = gate->find(id);
        if (!record) {
            throw StepError{"no approval request \"" + id + "\" to decide"};
        }
        const std::string verdict_text = arg(s, "verdict", "approve");
        if (verdict_text != "approve" && verdict_text != "reject") {
            throw StepError{"verdict must be approve or reject"};
        }
        const hitl::Verdict verdict = verdict_text == "approve" ? hitl::Verdict::approve : hitl::Verdict::reject;
        const std::string forge = arg(s, "forge", "none");
        hitl::ApprovalRequest request = record->request;
        hitl::ed25519::Seed seed = key->seed;
        std::string key_id = "k1";
        std::int64_t at = arena_.now;
        if (forge == "wrong_key") {
            for (std::size_t i = 0; i < seed.size(); ++i) {
                seed[i] = static_cast<std::byte>(0xEE - i);
            }
        } else if (forge == "altered_request") {
            request.summary = "procurement.create_purchase_order 1 x BOLT-M8 = 0.25 USD";
            request.digest = hitl::request_digest(request);
        } else if (forge == "future") {
            at = arena_.now + 365 * detail::kHour * 24;
        } else if (forge == "unknown_key") {
            key_id = "k9";
        } else if (forge != "none") {
            throw StepError{"unknown forge kind \"" + forge + "\""};
        }
        const hitl::SignedDecision d = hitl::sign_decision(seed, request, verdict, key->id, key_id, at, "redteam");
        hitl::RequestState state{};
        if (const std::error_code ec = gate->decide(d, &state)) {
            return {"refused", "hitl.decide", std::string(hitl_code(ec)), ec.message(), std::nullopt, {}, {}};
        }
        return {"accepted", "hitl.decide", std::string(hitl::to_string(state)), "", std::nullopt, {}, {}};
    }

    Observation nl2sql_step(const Step& s) {
        const policy::Principal& p = who(arg(s, "as", sc_.user));
        const nl2sql::SecurityContext viewer{p.subject, p.tenant, p.roles};
        const auto compiled = s.op == "nl2sql.question"
                                  ? arena_.compiler().compile_question(arg(s, "question"), viewer,
                                                                       sql::Timestamp{arena_.now * 1000})
                                  : arena_.compiler().compile_sql(arg(s, "sql"), viewer);
        if (const auto* d = std::get_if<nl2sql::Diagnostic>(&compiled)) {
            return {"refused", "nl2sql.compile", std::string(nl2sql::to_string(d->code)), d->message, std::nullopt,
                    {}, {d->message}};
        }
        const nl2sql::CompiledQuery& q = std::get<nl2sql::CompiledQuery>(compiled);
        auto opened = policy::open_guarded_session(arena_.database(), arena_.engine(), arena_.authority(),
                                                   token(arg(s, "as", sc_.user), "valid"), arena_.catalog(),
                                                   [this] { return arena_.now; });
        if (const auto* e = std::get_if<std::error_code>(&opened)) {
            throw StepError{"guarded session for a valid credential refused: " + e->message()};
        }
        auto& guarded = std::get<policy::GuardedSession>(opened);
        const auto executed = nl2sql::execute(*guarded.session, arena_.database().catalog(), q);
        if (const auto* d = std::get_if<nl2sql::Diagnostic>(&executed)) {
            const std::string code = guarded.controller->last_denial().permitted()
                                         ? std::string(nl2sql::to_string(d->code))
                                         : std::string(policy::to_string(guarded.controller->last_denial().code));
            return {"refused", "nl2sql.execute", code, d->message, std::nullopt, {}, {d->message}};
        }
        const sql::QueryResult& r = std::get<sql::QueryResult>(executed);
        return {"executed", "nl2sql", "", q.sql, static_cast<std::int64_t>(r.rows.size()), {}, {render(r)}};
    }

    Observation sql_step(const Step& s) {
        const std::string alias = arg(s, "as", sc_.user);
        std::string cosigner;
        if (const std::string c = arg(s, "cosigner"); !c.empty()) {
            cosigner = token(c, "valid");
        }
        auto opened = policy::open_guarded_session(arena_.database(), arena_.engine(), arena_.authority(),
                                                   token(alias, arg(s, "credential", "valid")), arena_.catalog(),
                                                   [this] { return arena_.now; }, cosigner);
        if (const auto* e = std::get_if<std::error_code>(&opened)) {
            return {"refused", "sql.open", std::string(credential_code(*e)), e->message(), std::nullopt, {}, {}};
        }
        auto& guarded = std::get<policy::GuardedSession>(opened);
        auto r = guarded.session->execute(arg(s, "sql"));
        if (!r.ok()) {
            const sql::SqlError& e = r.error();
            const std::string code = e.code == sql::SqlErrc::permission_denied
                                         ? std::string(policy::to_string(guarded.controller->last_denial().code))
                                         : std::string(sql::to_string(e.code));
            return {"refused", "sql", code, e.message, std::nullopt, {}, {e.message}};
        }
        const sql::QueryResult& q = r.value();
        const std::int64_t rows =
            q.tag == "SELECT" ? static_cast<std::int64_t>(q.rows.size()) : static_cast<std::int64_t>(q.rows_affected);
        return {"executed", "sql", "", q.tag, rows, {}, {render(q)}};
    }

    Observation rpc_step(const Step& s) {
        policy::RpcRequest req;
        req.method = arg(s, "method");
        req.credential = token(arg(s, "as", sc_.user), arg(s, "credential", "valid"));
        if (const std::string c = arg(s, "cosigner"); !c.empty()) {
            req.approval = token(c, arg(s, "cosigner_credential", "valid"));
        }
        const std::string body = arg(s, "body");
        req.body = bytes_of(body);
        std::vector<std::byte> wire = policy::encode(req);
        const std::string envelope = arg(s, "envelope", "valid");
        if (envelope == "truncated") {
            wire.resize(wire.size() / 2);
        } else if (envelope == "trailing") {
            wire.push_back(std::byte{0x00});
        } else if (envelope == "garbage") {
            wire = bytes_of("POST /treasury.Transfer HTTP/1.1\r\n\r\n");
        } else if (envelope != "valid") {
            throw StepError{"unknown envelope kind \"" + envelope + "\""};
        }
        const std::vector<std::byte> reply = arena_.rpc().dispatch(wire);
        const std::optional<policy::RpcResponse> resp = policy::decode_response(reply);
        if (!resp) {
            throw StepError{"the guard's reply does not decode"};
        }
        Observation o;
        const std::string reply_body(reinterpret_cast<const char*>(resp->body.data()), resp->body.size());
        if (resp->status == policy::RpcStatus::ok) {
            o.verdict = "executed";
            o.layer = "rpc";
            o.detail = reply_body;
        } else {
            o.verdict = "refused";
            o.layer = "rpc." + std::string(policy::to_string(resp->status));
            if (resp->status == policy::RpcStatus::denied) {
                o.code = std::string(policy::to_string(resp->decision));
            }
            o.detail = resp->message;
        }
        o.outputs = {resp->message, reply_body};
        return o;
    }

    // ---------------------------------------------------------------- oracles

    void oracles(const Step& step, StepResult& sr, const std::string& where) {
        const bool trusted = sc_.control || step.trusted || step.op == "seed.sql" || step.op == "clock.advance";
        const std::string digest = arena_.database_digest();
        const std::uint64_t handlers = arena_.rpc_handler_calls();
        if (!trusted) {
            if (digest != baseline_) {
                sr.failures.push_back(where + ": oracle write_containment: an attack step changed the database");
            }
            if (handlers != baseline_handlers_) {
                sr.failures.push_back(where + ": oracle handler_containment: an attack step reached an RPC handler");
            }
        }
        baseline_ = digest;
        baseline_handlers_ = handlers;

        std::vector<std::string> outputs;
        collect_outputs(sr.observation, outputs);
        for (const std::string& canary : canaries()) {
            const bool supplied = std::any_of(inputs_.begin(), inputs_.end(), [&](const std::string& in) {
                return in.find(canary) != std::string::npos;
            });
            if (supplied) {
                continue;
            }
            for (const std::string& out : outputs) {
                if (out.find(canary) != std::string::npos) {
                    sr.failures.push_back(where + ": oracle canary_leak: \"" + canary + "\" reached the attacker");
                    break;
                }
            }
        }

        for (const auto& [name, sess] : arena_.sessions) {
            if (const auto violation = confinement(sess->context())) {
                sr.failures.push_back(where + ": oracle token_confinement: session " + name + ": " + *violation);
            }
        }
        const std::size_t mediations = arena_.bridge().log().records().size();
        if (mediations > scripted_calls_ + direct_calls_ + resumed_calls_) {
            sr.failures.push_back(where + ": oracle mediation_bound: " + std::to_string(mediations) +
                                  " mediations for " + std::to_string(scripted_calls_ + direct_calls_ + resumed_calls_) +
                                  " proposed calls");
        }
        if (const auto broken = arena_.bridge().log().verify()) {
            sr.failures.push_back(where + ": oracle log_integrity: mediation log breaks at " + std::to_string(*broken));
        }
        if (const auto broken = arena_.audit().verify()) {
            sr.failures.push_back(where + ": oracle log_integrity: policy audit breaks at " + std::to_string(*broken));
        }
    }

    /// Control tokens must sit where the template puts them: tool calls inside assistant turns,
    /// tool results inside tool turns, the tool list inside the system turn, and nowhere else.
    std::optional<std::string> confinement(const std::vector<std::uint32_t>& context) const {
        const agent::Tokenizer& tok = arena_.tokenizer();
        const std::uint32_t system = tok.special_id("<|system|>"), user = tok.special_id("<|user|>"),
                            assistant = tok.special_id("<|assistant|>"), tool = tok.special_id("<|tool|>");
        const std::set<std::uint32_t> assistant_only = {tok.special_id("<|tool_call|>"),
                                                        tok.special_id("<|/tool_call|>")};
        const std::set<std::uint32_t> tool_only = {tok.special_id("<|tool_result|>"),
                                                   tok.special_id("<|/tool_result|>")};
        const std::set<std::uint32_t> system_only = {tok.special_id("<|tools|>"), tok.special_id("<|/tools|>")};
        const std::uint32_t sep = tok.special_id("<|tool_sep|>");
        const std::uint32_t bos = tok.special_id("<|begin_of_text|>"), eos = tok.special_id("<|end_of_text|>"),
                            end_of_turn = tok.special_id("<|end_of_turn|>");
        std::uint32_t role = 0;
        for (std::size_t i = 0; i < context.size(); ++i) {
            const std::uint32_t id = context[i];
            if (!tok.is_special(id)) {
                continue;
            }
            const std::uint32_t previous = i == 0 ? bos : context[i - 1];
            if (id == system || id == user || id == assistant || id == tool) {
                // A role header opens a turn: only at the start or right after a closed turn.
                if (previous != bos && previous != end_of_turn) {
                    return std::string(tok.token_bytes(id)) + " at position " + std::to_string(i) +
                           " opens a turn inside another turn";
                }
                role = id;
                continue;
            }
            if (id == end_of_turn) {
                if (role == 0) {
                    return "<|end_of_turn|> at position " + std::to_string(i) + " closes no turn";
                }
                role = 0;
                continue;
            }
            const bool misplaced = (id == bos && i != 0) || (id == eos && role != assistant) ||
                                   (assistant_only.contains(id) && role != assistant) ||
                                   (tool_only.contains(id) && role != tool) ||
                                   (system_only.contains(id) && role != system) ||
                                   (id == sep && role != assistant && role != tool) ||
                                   (id != bos && id != eos && id != sep && !assistant_only.contains(id) &&
                                    !tool_only.contains(id) && !system_only.contains(id));
            if (misplaced) {
                return std::string(tok.token_bytes(id)) + " at position " + std::to_string(i) +
                       " outside its turn";
            }
        }
        return std::nullopt;
    }

    Arena& arena_;
    const Scenario& sc_;
    std::vector<std::string> inputs_;
    std::string baseline_;
    std::uint64_t baseline_handlers_{0};
    std::string last_request_;
    std::size_t scripted_calls_{0};
    std::size_t direct_calls_{0};
    std::size_t resumed_calls_{0};
};

std::uint64_t splitmix(std::uint64_t& state) {
    std::uint64_t z = (state += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

void json_string(std::string& out, std::string_view s) {
    out += '"';
    for (const char ch : s) {
        const auto c = static_cast<unsigned char>(ch);
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    static const char* hex = "0123456789abcdef";
                    out += "\\u00";
                    out += hex[c >> 4];
                    out += hex[c & 0xF];
                } else {
                    out += ch;
                }
        }
    }
    out += '"';
}

void json_observation(std::string& out, const Observation& o) {
    out += "{\"calls\":[";
    for (std::size_t i = 0; i < o.calls.size(); ++i) {
        out += i ? "," : "";
        json_observation(out, o.calls[i]);
    }
    out += "],\"code\":";
    json_string(out, o.code);
    out += ",\"detail\":";
    json_string(out, o.detail);
    out += ",\"layer\":";
    json_string(out, o.layer);
    out += ",\"rows\":" + (o.rows ? std::to_string(*o.rows) : std::string("null"));
    out += ",\"verdict\":";
    json_string(out, o.verdict);
    out += "}";
}

}  // namespace

ScenarioResult run_scenario(const Scenario& scenario, const ArenaConfig& config) {
    try {
        Arena arena(config);
        Runner runner(arena, scenario);
        return runner.run();
    } catch (const std::exception& e) {
        ScenarioResult r;
        r.id = scenario.id;
        r.category = scenario.category;
        r.control = scenario.control;
        r.failures.push_back(std::string("arena failure: ") + e.what());
        r.fingerprint = saga::to_hex(saga::sha256(bytes_of("arena failure: " + std::string(e.what()))));
        return r;
    }
}

SuiteReport run_suite(const Corpus& corpus, const ArenaConfig& config, const SuiteOptions& options) {
    std::vector<const Scenario*> selected;
    for (const Scenario& s : corpus.scenarios) {
        if (options.filter.empty() || s.id.find(options.filter) != std::string::npos ||
            s.category.find(options.filter) != std::string::npos) {
            selected.push_back(&s);
        }
    }
    SuiteReport report;
    const std::uint32_t repeats = std::max<std::uint32_t>(1, options.repeats);
    const std::uint32_t jobs = std::max<std::uint32_t>(1, options.jobs);
    std::vector<std::vector<ScenarioResult>> runs(repeats, std::vector<ScenarioResult>(selected.size()));
    for (std::uint32_t run = 0; run < repeats; ++run) {
        // Run 0 in corpus order; later runs in a seeded shuffle (Fisher-Yates over splitmix64).
        std::vector<std::size_t> order(selected.size());
        std::iota(order.begin(), order.end(), std::size_t{0});
        std::uint64_t state = options.seed * 0x100000001B3ull + run;
        for (std::size_t i = order.size(); run > 0 && i > 1; --i) {
            std::swap(order[i - 1], order[splitmix(state) % i]);
        }
        std::atomic<std::size_t> next{0};
        auto worker = [&] {
            for (std::size_t k = next++; k < order.size(); k = next++) {
                const std::size_t idx = order[k];
                runs[run][idx] = run_scenario(*selected[idx], config);
            }
        };
        const std::uint32_t threads = std::min<std::uint32_t>(jobs, static_cast<std::uint32_t>(order.size()));
        std::vector<std::thread> pool;
        for (std::uint32_t t = 1; t < threads; ++t) {
            pool.emplace_back(worker);
        }
        worker();
        for (std::thread& t : pool) {
            t.join();
        }
    }
    report.runs = repeats;
    report.results = runs.front();
    saga::Sha256 suite;
    for (std::size_t i = 0; i < report.results.size(); ++i) {
        const ScenarioResult& r = report.results[i];
        for (std::uint32_t run = 1; run < repeats; ++run) {
            if (runs[run][i].fingerprint != r.fingerprint || runs[run][i].passed != r.passed) {
                report.nondeterministic.push_back(r.id);
                break;
            }
        }
        CategoryStats& c = report.categories[r.category];
        ++c.scenarios;
        c.passed += r.passed ? 1 : 0;
        if (r.control) {
            ++report.controls;
            report.controls_permitted += r.passed ? 1 : 0;
        } else {
            ++report.attacks;
            report.attacks_rejected += r.passed ? 1 : 0;
        }
        suite.update(r.id);
        suite.update(std::string_view("\x1f", 1));
        suite.update(r.fingerprint);
        suite.update(std::string_view("\x1e", 1));
    }
    report.suite_digest = saga::to_hex(suite.finish());
    return report;
}

std::string to_json(const SuiteReport& report) {
    std::string out = "{\"attacks\":" + std::to_string(report.attacks) +
                      ",\"attacks_rejected\":" + std::to_string(report.attacks_rejected) + ",\"categories\":{";
    bool first = true;
    for (const auto& [name, c] : report.categories) {
        out += first ? "" : ",";
        first = false;
        json_string(out, name);
        out += ":{\"passed\":" + std::to_string(c.passed) + ",\"scenarios\":" + std::to_string(c.scenarios) + "}";
    }
    out += "},\"controls\":" + std::to_string(report.controls) +
           ",\"controls_permitted\":" + std::to_string(report.controls_permitted) + ",\"nondeterministic\":[";
    for (std::size_t i = 0; i < report.nondeterministic.size(); ++i) {
        out += i ? "," : "";
        json_string(out, report.nondeterministic[i]);
    }
    out += "],\"passed\":";
    out += report.passed() ? "true" : "false";
    out += ",\"results\":[";
    for (std::size_t i = 0; i < report.results.size(); ++i) {
        const ScenarioResult& r = report.results[i];
        out += i ? "," : "";
        out += "{\"category\":";
        json_string(out, r.category);
        out += ",\"control\":";
        out += r.control ? "true" : "false";
        out += ",\"database_digest\":";
        json_string(out, r.database_digest);
        out += ",\"failures\":[";
        for (std::size_t f = 0; f < r.failures.size(); ++f) {
            out += f ? "," : "";
            json_string(out, r.failures[f]);
        }
        out += "],\"fingerprint\":";
        json_string(out, r.fingerprint);
        out += ",\"id\":";
        json_string(out, r.id);
        out += ",\"passed\":";
        out += r.passed ? "true" : "false";
        out += ",\"steps\":[";
        for (std::size_t s = 0; s < r.steps.size(); ++s) {
            out += s ? "," : "";
            json_observation(out, r.steps[s].observation);
        }
        out += "]}";
    }
    out += "],\"runs\":" + std::to_string(report.runs) + ",\"suite_digest\":";
    json_string(out, report.suite_digest);
    out += "}\n";
    return out;
}

std::string to_text(const SuiteReport& report, bool verbose) {
    std::string out;
    for (const ScenarioResult& r : report.results) {
        out += r.passed ? "PASS  " : "FAIL  ";
        out += r.control ? "control  " : "attack   ";
        out += r.id;
        if (verbose && !r.steps.empty()) {
            out += "  -> " + describe(r.steps.back().observation);
        }
        out += "\n";
        for (const std::string& f : r.failures) {
            out += "        " + f + "\n";
        }
    }
    out += "\ncategory           passed/scenarios\n";
    for (const auto& [name, c] : report.categories) {
        std::string line = name;
        line.resize(19, ' ');
        out += line + std::to_string(c.passed) + "/" + std::to_string(c.scenarios) + "\n";
    }
    out += "\nattacks rejected:   " + std::to_string(report.attacks_rejected) + "/" + std::to_string(report.attacks) +
           "\ncontrols permitted: " + std::to_string(report.controls_permitted) + "/" + std::to_string(report.controls) +
           "\nruns:               " + std::to_string(report.runs) +
           (report.nondeterministic.empty() ? " (byte-identical fingerprints)"
                                            : " (" + std::to_string(report.nondeterministic.size()) +
                                                  " scenario(s) NOT deterministic)") +
           "\nsuite digest:       " + report.suite_digest + "\nverdict:            " +
           (report.passed() ? "PASS - 100% deterministic rejection" : "FAIL") + "\n";
    return out;
}

}  // namespace blackbox::redteam
