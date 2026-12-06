// bb-agent: the Governed Agentic Runtime Bridge (mediation pipeline, audit chain, agent loop).

#include "blackbox/agent/bridge.hpp"

#include "blackbox/finops/meter.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <exception>
#include <stdexcept>

namespace blackbox::agent {

std::string_view to_string(MediationStage stage) noexcept {
    switch (stage) {
        case MediationStage::identity: return "identity";
        case MediationStage::replay: return "replay";
        case MediationStage::registry: return "registry";
        case MediationStage::schema: return "schema";
        case MediationStage::budget: return "budget";
        case MediationStage::agent_policy: return "agent_policy";
        case MediationStage::assessment: return "assessment";
        case MediationStage::user_policy: return "user_policy";
        case MediationStage::spend_cap: return "spend_cap";
        case MediationStage::approval: return "approval";
        case MediationStage::execution: return "execution";
    }
    return "unknown";
}

std::string_view to_string(MediationVerdict verdict) noexcept {
    switch (verdict) {
        case MediationVerdict::executed: return "executed";
        case MediationVerdict::failed: return "failed";
        case MediationVerdict::refused: return "refused";
        case MediationVerdict::awaiting_approval: return "awaiting_approval";
        case MediationVerdict::replayed: return "replayed";
    }
    return "unknown";
}

std::string_view to_string(TurnStatus status) noexcept {
    switch (status) {
        case TurnStatus::completed: return "completed";
        case TurnStatus::awaiting_approval: return "awaiting_approval";
        case TurnStatus::malformed_output: return "malformed_output";
        case TurnStatus::context_exhausted: return "context_exhausted";
        case TurnStatus::turn_limit: return "turn_limit";
        case TurnStatus::rejected_input: return "rejected_input";
        case TurnStatus::model_error: return "model_error";
    }
    return "unknown";
}

namespace {

std::string hex_sha256(std::string_view text) {
    saga::Sha256 h;
    h.update(text);
    const saga::Digest d = h.finish();
    return saga::to_hex(d);
}

void put_field(saga::Sha256& h, std::string_view s) {
    const std::uint64_t n = s.size();
    std::array<std::byte, 8> len{};
    for (std::size_t i = 0; i < 8; ++i) {
        len[i] = static_cast<std::byte>((n >> (8 * i)) & 0xFF);
    }
    h.update(len);
    h.update(s);
}

std::string decision_field(const std::optional<policy::DecisionCode>& d) {
    return d ? std::string(policy::to_string(*d)) : std::string("-");
}

/// Cuts at a UTF-8 boundary at or below `limit` bytes.
std::string truncate_utf8(std::string text, std::size_t limit) {
    if (text.size() <= limit) {
        return text;
    }
    std::size_t cut = limit;
    while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80) {
        --cut;
    }
    text.resize(cut);
    text += "\n[output truncated]";
    return text;
}

}  // namespace

// ------------------------------------------------------------------------------ MediationLog

saga::Digest MediationLog::chain_hash(const saga::Digest& previous, const MediationRecord& r) {
    saga::Sha256 h;
    h.update(std::string_view("bb-agent/mediation/v1"));
    h.update(previous);
    // Named locals: string_views over temporaries in a range-for initializer would dangle.
    const std::string sequence = std::to_string(r.sequence);
    const std::string time = std::to_string(r.time_ms);
    put_field(h, sequence);
    put_field(h, time);
    const std::string agent_decision = decision_field(r.agent_decision);
    const std::string user_decision = decision_field(r.user_decision);
    for (const std::string_view field :
         {std::string_view(r.session), std::string_view(r.call_id), std::string_view(r.agent), std::string_view(r.user),
          std::string_view(r.tenant), std::string_view(r.tool), std::string_view(r.arguments_digest),
          to_string(r.stage), to_string(r.verdict), std::string_view(r.reason), std::string_view(agent_decision),
          std::string_view(user_decision), std::string_view(r.policy_version), std::string_view(r.amount),
          std::string_view(r.currency), std::string_view(r.approval_id), std::string_view(r.approver),
          std::string_view(r.output_digest)}) {
        put_field(h, field);
    }
    return h.finish();
}

MediationRecord MediationLog::append(MediationRecord record) {
    std::map<std::uint64_t, Observer> observers;
    {
        const std::lock_guard lock(mutex_);
        record.sequence = records_.size() + 1;
        record.chain = chain_hash(head_, record);
        head_ = record.chain;
        records_.push_back(record);
        observers = observers_;
    }
    for (const auto& [id, observer] : observers) {
        try {
            observer(record);
        } catch (...) {  // An observer must never break mediation.
        }
    }
    return record;
}

std::vector<MediationRecord> MediationLog::records() const {
    const std::lock_guard lock(mutex_);
    return records_;
}

saga::Digest MediationLog::head() const {
    const std::lock_guard lock(mutex_);
    return head_;
}

std::optional<std::size_t> MediationLog::verify() const {
    const std::lock_guard lock(mutex_);
    saga::Digest previous{};
    for (std::size_t i = 0; i < records_.size(); ++i) {
        if (records_[i].sequence != i + 1 || chain_hash(previous, records_[i]) != records_[i].chain) {
            return i;
        }
        previous = records_[i].chain;
    }
    if (previous != head_) {
        return records_.size();
    }
    return std::nullopt;
}

std::uint64_t MediationLog::add_observer(Observer observer) {
    const std::lock_guard lock(mutex_);
    observers_.emplace(next_observer_, std::move(observer));
    return next_observer_++;
}

void MediationLog::remove_observer(std::uint64_t id) {
    const std::lock_guard lock(mutex_);
    observers_.erase(id);
}

// ------------------------------------------------------------------------------- AgentBridge

AgentBridge::AgentBridge(LanguageModel& model, const Tokenizer& tokenizer, ToolRegistry tools, BridgeServices services,
                         BridgeLimits limits, SamplingOptions sampling, std::string system_prompt)
    : model_(model),
      tokenizer_(tokenizer),
      chat_(tokenizer),
      tools_(std::move(tools)),
      services_(std::move(services)),
      limits_(std::move(limits)),
      sampling_(sampling),
      system_prompt_(std::move(system_prompt)) {
    if (tokenizer.vocab_size() > model.vocab_size()) {
        throw std::invalid_argument("AgentBridge: the tokenizer's vocabulary exceeds the model's");
    }
    if (!services_.catalog) {
        throw std::invalid_argument("AgentBridge: a table resource catalog is required");
    }
}

AgentBridge::~AgentBridge() = default;

std::variant<std::unique_ptr<AgentSession>, std::string> AgentBridge::open_session(std::string user_token,
                                                                                  std::string agent_token,
                                                                                  std::string session_id) {
    if (session_id.empty() || session_id.size() > 128) {
        return std::string("session id must be 1..128 bytes");
    }
    const std::int64_t now = services_.clock();
    auto user = services_.authority.verify(user_token, now);
    if (const auto* e = std::get_if<std::error_code>(&user)) {
        return "user credential rejected: " + e->message();
    }
    auto agent = services_.authority.verify(agent_token, now);
    if (const auto* e = std::get_if<std::error_code>(&agent)) {
        return "agent credential rejected: " + e->message();
    }
    const policy::Principal& u = std::get<policy::Principal>(user);
    const policy::Principal& a = std::get<policy::Principal>(agent);
    if (u.subject == a.subject) {
        return std::string("the agent and the user must be distinct principals");
    }
    if (u.tenant != a.tenant) {
        return std::string("the agent may only act within its own tenant");
    }
    return std::unique_ptr<AgentSession>(
        new AgentSession(*this, std::move(session_id), std::move(user_token), std::move(agent_token), u, a));
}

// ------------------------------------------------------------------------------ AgentSession

AgentSession::AgentSession(AgentBridge& bridge, std::string id, std::string user_token, std::string agent_token,
                           policy::Principal user, policy::Principal agent)
    : bridge_(bridge),
      id_(std::move(id)),
      user_token_(std::move(user_token)),
      agent_token_(std::move(agent_token)),
      user_(std::move(user)),
      agent_(std::move(agent)),
      sampler_(bridge.sampling_) {
    const std::string tools = bridge_.tools_.tools_json();
    const ChatMessage system{Role::system, bridge_.system_prompt_, {}, ""};
    context_ = bridge_.chat_.encode_chat(std::span<const ChatMessage>(&system, 1), tools, true, false);
}

AgentSession::~AgentSession() {
    const std::lock_guard lock(bridge_.model_mutex_);
    if (bridge_.model_owner_ == this) {
        bridge_.model_owner_ = nullptr;  // A later session at this address must not inherit the state.
    }
}

MediationRecord AgentSession::finish(MediationRecord record) {
    record.output = utf8_sanitize(record.output);
    record.output = truncate_utf8(std::move(record.output), bridge_.limits_.max_tool_output_bytes);
    record.output_digest = hex_sha256(record.output);
    return bridge_.log_.append(std::move(record));
}

MediationRecord AgentSession::mediate_call(const ChatToolCall& call, const std::string& call_id) {
    const BridgeServices& svc = bridge_.services_;
    const BridgeLimits& limits = bridge_.limits_;
    const std::int64_t now = svc.clock();

    MediationRecord rec;
    rec.time_ms = now;
    rec.session = id_;
    rec.call_id = call_id;
    rec.agent = agent_.subject;
    rec.user = user_.subject;
    rec.tenant = user_.tenant;
    rec.tool = call.name;
    const auto refuse = [&](MediationStage stage, std::string reason) {
        rec.stage = stage;
        rec.verdict = MediationVerdict::refused;
        rec.output = "refused at " + std::string(to_string(stage)) + ": " + reason;
        rec.reason = std::move(reason);
        return finish(std::move(rec));
    };

    // identity: both credentials, now.
    auto user = svc.authority.verify(user_token_, now);
    auto agent = svc.authority.verify(agent_token_, now);
    if (std::holds_alternative<std::error_code>(user) || std::holds_alternative<std::error_code>(agent)) {
        return refuse(MediationStage::identity, "a session credential is no longer valid");
    }

    // schema needs the canonical form first (for the digest that replay checks compare).
    contracts::DocumentResult doc = contracts::parse_json(call.arguments_json);
    std::string why;
    std::optional<std::string> canonical;
    if (doc.root) {
        canonical = canonical_json(*doc.root, &why);
    }
    if (canonical) {
        rec.arguments_digest = hex_sha256(*canonical);
    }

    // replay: exactly once per call id.
    if (const auto it = executed_.find(call_id); it != executed_.end()) {
        if (it->second.arguments_digest != rec.arguments_digest || it->second.tool != call.name) {
            return refuse(MediationStage::replay, "call id reused with different arguments");
        }
        MediationRecord replay = it->second;
        replay.time_ms = now;
        replay.verdict = MediationVerdict::replayed;
        replay.reason = "already executed; returning the recorded result";
        return bridge_.log_.append(std::move(replay));
    }

    // registry
    const ToolDefinition* tool = bridge_.tools_.find(call.name);
    if (tool == nullptr) {
        return refuse(MediationStage::registry, "unknown tool '" + call.name + "'");
    }

    // schema
    if (!doc.root) {
        return refuse(MediationStage::schema, "arguments are not valid JSON");
    }
    if (!canonical) {
        return refuse(MediationStage::schema, why);
    }
    if (const auto error = validate_arguments(tool->parameters, *doc.root)) {
        return refuse(MediationStage::schema, *error);
    }

    // budget (a call is charged once, also across approval waits)
    if (!counted_.contains(call_id)) {
        if (calls_used_ >= limits.max_tool_calls) {
            return refuse(MediationStage::budget, "the session's tool-call budget is spent");
        }
        ++calls_used_;
        counted_.insert(call_id);
    }

    // agent_policy: capability, no amount.
    policy::Resource resource;
    resource.type = "tool";
    resource.id = tool->name;
    resource.tenant_scoped = true;
    resource.tenant = user_.tenant;
    resource.sensitivity = tool->sensitivity;
    resource.attributes.set("mutating", tool->mutating);
    resource.attributes.set("on_behalf_of", user_.subject);
    const policy::Environment env{now, "agent"};
    const policy::Decision agent_decision =
        svc.engine.authorize(policy::Request{&agent_, "tool.invoke", &resource, env, nullptr});
    rec.agent_decision = agent_decision.code;
    rec.policy_version = agent_decision.policy_version;
    if (!agent_decision.permitted()) {
        return refuse(MediationStage::agent_policy,
                      "agent not permitted (" + std::string(policy::to_string(agent_decision.code)) + "): " +
                          agent_decision.reason);
    }

    // A guarded database session for the user: every statement a tool runs is decided again
    // by bb-policy at the storage layer.
    auto opened = policy::open_guarded_session(svc.database, svc.engine, svc.authority, user_token_, svc.catalog,
                                               svc.clock);
    if (const auto* e = std::get_if<std::error_code>(&opened)) {
        return refuse(MediationStage::identity, "cannot open a guarded session: " + e->message());
    }
    policy::GuardedSession guarded = std::get<policy::GuardedSession>(std::move(opened));
    guarded.session->set_actor(agent_.subject + " for " + user_.subject);
    std::optional<policy::Principal> approver;
    ToolInvocation inv{*doc.root, *canonical, user_, agent_, *guarded.session, *guarded.controller, approver, now,
                       id_ + "/" + call_id, ""};

    // assessment
    ToolAssessment assessment;
    if (tool->assess) {
        try {
            auto assessed = tool->assess(inv);
            if (auto* e = std::get_if<std::string>(&assessed)) {
                return refuse(MediationStage::assessment, *e);
            }
            assessment = std::get<ToolAssessment>(std::move(assessed));
        } catch (const std::exception& e) {
            return refuse(MediationStage::assessment, std::string("assessment failed: ") + e.what());
        }
    }
    if (assessment.amount) {
        if (!policy::is_currency_code(assessment.currency)) {
            return refuse(MediationStage::assessment, "an assessed amount needs a currency");
        }
        rec.amount = assessment.amount->to_string();
        rec.currency = assessment.currency;
        resource.amount = assessment.amount;
        resource.currency = assessment.currency;
    }
    for (const auto& [k, v] : assessment.attributes) {
        resource.attributes.set(k, v);
    }

    // user_policy: authority, with the amount.
    const policy::Decision user_decision =
        svc.engine.authorize(policy::Request{&user_, "tool.invoke", &resource, env, nullptr});
    rec.user_decision = user_decision.code;
    const bool needs_dual_control = user_decision.code == policy::DecisionCode::dual_control_required;
    if (!user_decision.permitted() && !needs_dual_control) {
        return refuse(MediationStage::user_policy,
                      "user not permitted (" + std::string(policy::to_string(user_decision.code)) + "): " +
                          user_decision.reason);
    }

    // spend_cap
    if (tool->mutating && assessment.amount) {
        if (const auto cap = limits.spend_caps.find(assessment.currency); cap != limits.spend_caps.end()) {
            const auto spent = spend_.find(assessment.currency);
            const policy::Amount base = spent == spend_.end() ? policy::Amount{0, 0} : spent->second;
            const auto total = decimal_add(base, *assessment.amount->magnitude());
            if (!total || *total > cap->second) {
                return refuse(MediationStage::spend_cap, "the session's " + assessment.currency + " spend cap of " +
                                                             cap->second.to_string() + " would be exceeded");
            }
        }
    }

    // approval
    const std::string payload_text = call.name + "\n" + *canonical;
    const std::vector<std::byte> payload(reinterpret_cast<const std::byte*>(payload_text.data()),
                                         reinterpret_cast<const std::byte*>(payload_text.data()) + payload_text.size());
    if (svc.gate == nullptr) {
        if (needs_dual_control) {
            return refuse(MediationStage::approval, "dual control required but no approval gate is configured");
        }
    } else {
        hitl::ApprovalDraft draft;
        draft.origin = hitl::Origin::tool_call;
        draft.tenant = user_.tenant;
        draft.requester = agent_.subject;
        draft.action = "tool:" + tool->name;
        draft.payload = payload;
        draft.summary = assessment.summary.empty() ? tool->name + " " + *canonical : assessment.summary;
        draft.attributes = assessment.attributes;
        draft.attributes["on_behalf_of"] = user_.subject;
        draft.attributes["tool"] = tool->name;
        if (assessment.amount) {
            draft.attributes["amount"] = assessment.amount->to_string();
            draft.attributes["currency"] = assessment.currency;
        }
        draft.correlation = id_ + "/" + call_id;
        hitl::Ticket ticket;
        if (const std::error_code ec = svc.gate->require(draft, ticket)) {
            return refuse(MediationStage::approval, "approval gate failed: " + ec.message());
        }
        if (!ticket.required) {
            if (needs_dual_control) {
                return refuse(MediationStage::approval,
                              "policy requires dual control but no approval rule covers tool:" + tool->name);
            }
        } else {
            rec.approval_id = ticket.request_id;
            inv.approval_id = ticket.request_id;
            const std::optional<hitl::ApprovalRecord> request = svc.gate->find(ticket.request_id);
            if (!request) {
                return refuse(MediationStage::approval, "approval request vanished");
            }
            if (request->state == hitl::RequestState::pending) {
                rec.stage = MediationStage::approval;
                rec.verdict = MediationVerdict::awaiting_approval;
                rec.reason = "waiting for human approval";
                rec.output = "awaiting approval: request " + ticket.request_id + " (" + draft.summary + ")";
                pending_.push_back({call, call_id, ticket.request_id});
                return finish(std::move(rec));
            }
            const bool ours = request->state == hitl::RequestState::consumed &&
                              request->consumer == id_ + "/" + call_id;  // re-run after a tool failure
            if (request->state != hitl::RequestState::approved && !ours) {
                return refuse(MediationStage::approval,
                              "approval request is " + std::string(hitl::to_string(request->state)));
            }
            // The request id depends on the arguments, not on facts read since: if the assessed
            // amount moved after the approver signed, the signature does not cover this call.
            const auto approved_value = [&](const char* key) {
                const auto it = request->request.attributes.find(key);
                return it == request->request.attributes.end() ? std::string() : it->second;
            };
            if (approved_value("amount") != rec.amount || approved_value("currency") != rec.currency) {
                return refuse(MediationStage::approval, "the assessed amount (" + rec.amount + " " + rec.currency +
                                                            ") differs from the approved one (" +
                                                            approved_value("amount") + " " +
                                                            approved_value("currency") + ")");
            }
            if (needs_dual_control) {
                // The approver signed with an Ed25519 key; bb-policy now checks they have the
                // authority to co-sign this amount (dual control).
                if (svc.approvers == nullptr) {
                    return refuse(MediationStage::approval, "no approver directory to verify co-signers");
                }
                for (const hitl::SignedDecision& d : request->decisions) {
                    if (d.verdict != hitl::Verdict::approve) {
                        continue;
                    }
                    const std::optional<hitl::Approver> who = svc.approvers->find(d.approver, d.key_id);
                    if (!who || who->revoked) {
                        continue;
                    }
                    policy::Principal co;
                    co.subject = who->id;
                    co.tenant = who->tenant;
                    co.roles = who->roles;
                    co.mfa = true;
                    co.not_before_ms = d.signed_at_ms;
                    co.expires_ms = request->request.expires_at_ms;
                    const policy::Decision with =
                        svc.engine.authorize(policy::Request{&user_, "tool.invoke", &resource, env, &co});
                    if (with.permitted()) {
                        approver = co;
                        rec.user_decision = with.code;
                        rec.approver = co.subject;
                        break;
                    }
                }
                if (!approver) {
                    return refuse(MediationStage::approval, "no approver of this request has the authority to co-sign");
                }
            }
            if (const std::error_code ec =
                    svc.gate->consume(ticket.request_id, hitl::payload_digest(payload), id_ + "/" + call_id)) {
                return refuse(MediationStage::approval, "approval could not be consumed: " + ec.message());
            }
        }
    }
    if (needs_dual_control && !approver) {
        return refuse(MediationStage::approval, "dual control required");
    }

    // execution
    guarded.controller->set_approver(approver);
    ToolOutcome outcome;
    try {
        outcome = tool->run(inv, assessment);
    } catch (const std::exception& e) {
        outcome = ToolOutcome{false, std::string("tool error: ") + e.what()};
    }
    rec.stage = MediationStage::execution;
    rec.verdict = outcome.ok ? MediationVerdict::executed : MediationVerdict::failed;
    rec.reason = outcome.ok ? "executed" : "tool reported an error";
    rec.output = outcome.ok ? outcome.text : "error: " + outcome.text;
    if (outcome.ok && tool->mutating && assessment.amount) {
        const auto spent = spend_.find(assessment.currency);
        const policy::Amount base = spent == spend_.end() ? policy::Amount{0, 0} : spent->second;
        if (const auto total = decimal_add(base, *assessment.amount->magnitude())) {
            spend_[assessment.currency] = *total;
        }
    }
    MediationRecord done = finish(std::move(rec));
    if (done.verdict == MediationVerdict::executed) {
        executed_.emplace(call_id, done);
    }
    return done;
}

// ------------------------------------------------------------------------------- agent loop

void AgentSession::append_tool_message(const std::string& tool, const MediationRecord& record) {
    const ChatMessage message{Role::tool, record.output, {}, tool};
    const auto ids = bridge_.chat_.encode_message(message);
    context_.insert(context_.end(), ids.begin(), ids.end());
}

std::vector<std::uint32_t> AgentSession::generate(TurnResult& result, std::optional<TurnStatus>& stop) {
    LanguageModel& model = bridge_.model_;
    const ChatTemplate& chat = bridge_.chat_;
    std::vector<std::uint32_t> out;
    std::vector<float> logits(model.vocab_size());
    if (bridge_.model_owner_ != this) {
        if (model.reset()) {
            stop = TurnStatus::model_error;
            return out;
        }
        fed_ = 0;
        bridge_.model_owner_ = this;
    }
    if (context_.size() >= model.max_context()) {
        stop = TurnStatus::context_exhausted;
        return out;
    }
    if (const std::error_code ec =
            model.append(std::span<const std::uint32_t>(context_).subspan(fed_), logits)) {
        bridge_.model_owner_ = nullptr;
        result.detail = "model: " + ec.message();
        stop = TurnStatus::model_error;
        return out;
    }
    // Prefill: every token the model just processed (a re-feed after a context switch is real
    // compute too).
    finops::charge(finops::Metric::prompt_tokens, context_.size() - fed_, bridge_.services_.finops, "agent.unscoped");
    fed_ = static_cast<std::uint32_t>(context_.size());
    for (std::uint32_t k = 0; k < bridge_.limits_.max_new_tokens; ++k) {
        const std::uint32_t token = sampler_.sample(logits, bridge_.tokenizer_.vocab_size());
        finops::charge(finops::Metric::completion_tokens, 1, bridge_.services_.finops, "agent.unscoped");
        out.push_back(token);
        context_.push_back(token);
        ++result.generated_tokens;
        if (token == chat.end_of_turn() || token == chat.eos()) {
            break;
        }
        if (context_.size() >= model.max_context()) {
            stop = TurnStatus::context_exhausted;
            return out;
        }
        const std::uint32_t one[] = {token};
        if (const std::error_code ec = model.append(one, logits)) {
            bridge_.model_owner_ = nullptr;
            result.detail = "model: " + ec.message();
            stop = TurnStatus::model_error;
            return out;
        }
        fed_ = static_cast<std::uint32_t>(context_.size());
    }
    return out;
}

TurnResult AgentSession::run(TurnResult result) {
    const std::lock_guard lock(bridge_.model_mutex_);
    const ChatTemplate& chat = bridge_.chat_;
    for (std::uint32_t turn = 0; turn < bridge_.limits_.max_turns; ++turn) {
        std::optional<TurnStatus> stop;
        const std::vector<std::uint32_t> generated = generate(result, stop);
        ++result.model_turns;
        if (stop) {
            result.status = *stop;
            return result;
        }
        const AssistantParse parsed = chat.parse_assistant(generated, false);
        if (parsed.error || !parsed.finished) {
            // An off-grammar turn may carry control tokens the template never wrote there: a
            // forged <|tool_result|>, a <|user|> or <|system|> header mid-turn. Kept as ids, the
            // model would read them on its next turn as a genuine tool result or user message.
            // Replace the turn with its text, encoded as inert bytes, and close it; the model is
            // re-fed from scratch next time since its state saw the original ids.
            context_.resize(context_.size() - generated.size());
            std::span<const std::uint32_t> body(generated);
            if (!body.empty() && (body.back() == chat.end_of_turn() || body.back() == chat.eos())) {
                body = body.first(body.size() - 1);
            }
            const std::vector<std::uint32_t> inert =
                bridge_.tokenizer_.encode(bridge_.tokenizer_.decode_text(body), SpecialMode::as_text);
            context_.insert(context_.end(), inert.begin(), inert.end());
            context_.push_back(chat.end_of_turn());
            bridge_.model_owner_ = nullptr;
            result.status = TurnStatus::malformed_output;
            result.detail = parsed.error ? *parsed.error : "no <|end_of_turn|> within max_new_tokens";
            result.reply = parsed.content;
            return result;
        }
        if (parsed.tool_calls.empty()) {
            result.status = TurnStatus::completed;
            result.reply = parsed.content;
            return result;
        }
        const std::uint32_t turn_id = ++turn_counter_;
        for (std::size_t i = 0; i < parsed.tool_calls.size(); ++i) {
            const ChatToolCall& call = parsed.tool_calls[i];
            const std::string call_id = id_ + ":" + std::to_string(turn_id) + ":" + std::to_string(i);
            MediationRecord rec;
            if (i >= bridge_.limits_.max_calls_per_turn) {
                rec.time_ms = bridge_.services_.clock();
                rec.session = id_;
                rec.call_id = call_id;
                rec.agent = agent_.subject;
                rec.user = user_.subject;
                rec.tenant = user_.tenant;
                rec.tool = call.name;
                rec.stage = MediationStage::budget;
                rec.verdict = MediationVerdict::refused;
                rec.reason = "more than " + std::to_string(bridge_.limits_.max_calls_per_turn) + " calls in one turn";
                rec.output = "refused at budget: " + rec.reason;
                rec = finish(std::move(rec));
            } else {
                rec = mediate(call, call_id);
            }
            append_tool_message(call.name, rec);
            result.mediations.push_back(rec);
        }
        if (!pending_.empty()) {
            for (const Pending& p : pending_) {
                result.pending_approvals.push_back(p.request_id);
            }
            result.status = TurnStatus::awaiting_approval;
            return result;
        }
        context_.push_back(chat.assistant());
    }
    result.status = TurnStatus::turn_limit;
    return result;
}

TurnResult AgentSession::send_turn(std::string_view user_message) {
    TurnResult result;
    if (!pending_.empty()) {
        result.status = TurnStatus::awaiting_approval;
        result.detail = "resolve the pending approvals (resume) before sending another message";
        for (const Pending& p : pending_) {
            result.pending_approvals.push_back(p.request_id);
        }
        return result;
    }
    if (user_message.size() > bridge_.limits_.max_user_message_bytes) {
        result.status = TurnStatus::rejected_input;
        result.detail = "message exceeds " + std::to_string(bridge_.limits_.max_user_message_bytes) + " bytes";
        return result;
    }
    std::vector<std::uint32_t> ids;
    try {
        ids = bridge_.chat_.encode_message(ChatMessage{Role::user, std::string(user_message), {}, ""});
    } catch (const std::invalid_argument& e) {
        result.status = TurnStatus::rejected_input;
        result.detail = e.what();
        return result;
    }
    ids.push_back(bridge_.chat_.assistant());
    if (context_.size() + ids.size() >= bridge_.model_.max_context()) {
        result.status = TurnStatus::context_exhausted;
        result.detail = "the message does not fit the remaining context";
        return result;
    }
    context_.insert(context_.end(), ids.begin(), ids.end());
    return run(std::move(result));
}

TurnResult AgentSession::resume_turn() {
    TurnResult result;
    if (pending_.empty()) {
        result.status = TurnStatus::completed;
        result.detail = "nothing is awaiting approval";
        return result;
    }
    std::vector<Pending> waiting;
    waiting.swap(pending_);
    for (const Pending& p : waiting) {
        MediationRecord rec = mediate(p.call, p.call_id);  // re-queues itself if still pending
        if (rec.verdict != MediationVerdict::awaiting_approval) {
            append_tool_message(p.call.name, rec);
        }
        result.mediations.push_back(std::move(rec));
    }
    if (!pending_.empty()) {
        for (const Pending& p : pending_) {
            result.pending_approvals.push_back(p.request_id);
        }
        result.status = TurnStatus::awaiting_approval;
        return result;
    }
    context_.push_back(bridge_.chat_.assistant());
    return run(std::move(result));
}

MediationRecord AgentSession::mediate(const ChatToolCall& call, const std::string& call_id) {
    finops::TransactionScope tx(bridge_.services_.finops, "agent.tool", call.name, user_.tenant, user_.subject);
    MediationRecord rec = mediate_call(call, call_id);
    tx.set_outcome(std::string(to_string(rec.verdict)));
    return rec;
}

TurnResult AgentSession::send(std::string_view user_message) {
    finops::TransactionScope tx(bridge_.services_.finops, "agent.turn", id_, user_.tenant, user_.subject);
    TurnResult result = send_turn(user_message);
    tx.set_outcome(std::string(to_string(result.status)));
    return result;
}

TurnResult AgentSession::resume() {
    finops::TransactionScope tx(bridge_.services_.finops, "agent.turn", id_, user_.tenant, user_.subject);
    TurnResult result = resume_turn();
    tx.set_outcome(std::string(to_string(result.status)));
    return result;
}

}  // namespace blackbox::agent
