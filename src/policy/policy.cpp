#include "blackbox/policy/policy.hpp"

#include "blackbox/contracts/document.hpp"
#include "blackbox/saga/idempotency.hpp"
#include "codec.hpp"
#include "condition.hpp"

#include <algorithm>
#include <chrono>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <utility>

namespace blackbox::policy {

std::string_view to_string(DecisionCode code) noexcept {
    switch (code) {
        case DecisionCode::permit: return "permit";
        case DecisionCode::credential_expired: return "credential_expired";
        case DecisionCode::tenant_mismatch: return "tenant_mismatch";
        case DecisionCode::insufficient_clearance: return "insufficient_clearance";
        case DecisionCode::denied_by_rule: return "denied_by_rule";
        case DecisionCode::indeterminate: return "indeterminate";
        case DecisionCode::no_grant: return "no_grant";
        case DecisionCode::approval_limit_exceeded: return "approval_limit_exceeded";
        case DecisionCode::dual_control_required: return "dual_control_required";
        case DecisionCode::invalid_request: return "invalid_request";
    }
    return "unknown";
}

std::string to_string(const PolicyError& error) {
    return std::to_string(error.line) + ":" + std::to_string(error.column) + ": " + error.path + ": " + error.message;
}

bool glob_match(std::string_view pattern, std::string_view text) noexcept {
    // Greedy matching with single-star backtracking: linear for one '*', O(n*m) worst case.
    std::size_t p = 0;
    std::size_t t = 0;
    std::size_t star = std::string_view::npos;
    std::size_t resume = 0;
    while (t < text.size()) {
        if (p < pattern.size() && pattern[p] == '*') {
            star = p++;
            resume = t;
        } else if (p < pattern.size() && pattern[p] == text[t]) {
            ++p;
            ++t;
        } else if (star != std::string_view::npos) {
            p = star + 1;
            t = ++resume;
        } else {
            return false;
        }
    }
    while (p < pattern.size() && pattern[p] == '*') {
        ++p;
    }
    return p == pattern.size();
}

std::int64_t system_now_ms() noexcept {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
        .count();
}

// ---------------------------------------------------------------------------------------------
// Compiler
// ---------------------------------------------------------------------------------------------

namespace {

using contracts::Node;
using contracts::NodeKind;

struct CompileFailure {
    PolicyError error;
};

[[noreturn]] void fail(const Node& at, std::string path, std::string message) {
    throw CompileFailure{PolicyError{std::move(path), std::move(message), at.location().line, at.location().column}};
}

void only_keys(const Node& mapping, const std::string& path, std::initializer_list<std::string_view> allowed) {
    for (const contracts::Member& member : mapping.members()) {
        if (std::find(allowed.begin(), allowed.end(), member.key) == allowed.end()) {
            fail(member.value, path.empty() ? member.key : path + "." + member.key, "unknown key");
        }
    }
}

// Returns `node` itself (it outlives the call); `path` only labels the error. A string_view
// label means a temporary label (path + ".x") binds to no reference parameter, so GCC's
// -Wdangling-reference heuristic has nothing to flag at the call sites.
const Node& expect(const Node& node, NodeKind kind, std::string_view path) {
    if (!node.is(kind)) {
        fail(node, std::string(path), "expected " + std::string(contracts::to_string(kind)) + ", got " +
                             std::string(contracts::to_string(node.kind())));
    }
    return node;
}

std::vector<std::string> string_list(const Node& node, const std::string& path, bool patterns) {
    expect(node, NodeKind::sequence, path);
    std::vector<std::string> out;
    for (std::size_t i = 0; i < node.items().size(); ++i) {
        const Node& item = node.items()[i];
        const std::string at = path + "[" + std::to_string(i) + "]";
        expect(item, NodeKind::string, at);
        if (item.as_string().empty()) {
            fail(item, at, patterns ? "empty pattern" : "empty string");
        }
        out.push_back(item.as_string());
    }
    if (out.empty()) {
        fail(node, path, "must not be empty");
    }
    return out;
}

/// {"USD": "10000.00", ...} -> sorted (currency, amount > 0) pairs.
std::vector<std::pair<std::string, Amount>> currency_amounts(const Node& node, const std::string& path) {
    expect(node, NodeKind::mapping, path);
    std::vector<std::pair<std::string, Amount>> out;
    for (const contracts::Member& member : node.members()) {
        const std::string at = path + "." + member.key;
        if (!is_currency_code(member.key)) {
            fail(member.value, at, "not an ISO 4217 currency code");
        }
        expect(member.value, NodeKind::string, at);
        const std::optional<Amount> amount = Amount::parse(member.value.as_string());
        if (!amount || amount->unscaled <= 0) {
            fail(member.value, at, "expected a positive decimal amount such as \"10000.00\"");
        }
        out.emplace_back(member.key, *amount);
    }
    std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    return out;
}

const Amount* lookup(const std::vector<std::pair<std::string, Amount>>& table, std::string_view currency) {
    const auto it = std::lower_bound(table.begin(), table.end(), currency,
                                     [](const auto& entry, std::string_view key) { return entry.first < key; });
    return it != table.end() && it->first == currency ? &it->second : nullptr;
}

bool any_match(const std::vector<std::string>& patterns, std::string_view text) {
    return std::any_of(patterns.begin(), patterns.end(), [&](const std::string& p) { return glob_match(p, text); });
}

}  // namespace

class PolicyCompiler {
public:
    static std::shared_ptr<const PolicySet> compile(const Node& root) {
        std::shared_ptr<PolicySet> set(new PolicySet());
        expect(root, NodeKind::mapping, "$");
        only_keys(root, "", {"version", "roles", "rules", "financial"});

        const Node* version = root.find("version");
        if (version == nullptr) {
            fail(root, "version", "required");
        }
        expect(*version, NodeKind::string, "version");
        if (version->as_string().empty()) {
            fail(*version, "version", "must not be empty");
        }
        set->version_ = version->as_string();

        if (const Node* roles = root.find("roles")) {
            compile_roles(*set, *roles);
        }
        if (const Node* rules = root.find("rules")) {
            compile_rules(*set, *rules);
        }
        if (const Node* financial = root.find("financial")) {
            expect(*financial, NodeKind::mapping, "financial");
            only_keys(*financial, "financial", {"actions", "dual_control"});
            const Node* actions = financial->find("actions");
            if (actions == nullptr) {
                fail(*financial, "financial.actions", "required");
            }
            set->financial_actions_ = string_list(*actions, "financial.actions", true);
            if (const Node* dual = financial->find("dual_control")) {
                set->dual_control_ = currency_amounts(*dual, "financial.dual_control");
            }
        }
        return set;
    }

private:
    static void compile_roles(PolicySet& set, const Node& roles) {
        expect(roles, NodeKind::mapping, "roles");
        std::map<std::string, std::size_t, std::less<>> index;
        for (const contracts::Member& member : roles.members()) {
            if (member.key.empty()) {
                fail(member.value, "roles", "empty role name");
            }
            index.emplace(member.key, set.roles_.size());
            PolicySet::Role role;
            role.name = member.key;
            set.roles_.push_back(std::move(role));
        }
        std::vector<std::vector<std::size_t>> parents(set.roles_.size());
        for (std::size_t r = 0; r < roles.members().size(); ++r) {
            const contracts::Member& member = roles.members()[r];
            const std::string path = "roles." + member.key;
            const Node& body = expect(member.value, NodeKind::mapping, path);
            only_keys(body, path, {"inherits", "grants", "approval_limits", "cross_tenant"});
            PolicySet::Role& role = set.roles_[r];
            if (const Node* inherits = body.find("inherits")) {
                expect(*inherits, NodeKind::sequence, path + ".inherits");
                for (std::size_t i = 0; i < inherits->items().size(); ++i) {
                    const Node& item = inherits->items()[i];
                    const std::string at = path + ".inherits[" + std::to_string(i) + "]";
                    expect(item, NodeKind::string, at);
                    const auto parent = index.find(item.as_string());
                    if (parent == index.end()) {
                        fail(item, at, "unknown role '" + item.as_string() + "'");
                    }
                    parents[r].push_back(parent->second);
                }
            }
            if (const Node* grants = body.find("grants")) {
                expect(*grants, NodeKind::sequence, path + ".grants");
                for (std::size_t i = 0; i < grants->items().size(); ++i) {
                    const std::string at = path + ".grants[" + std::to_string(i) + "]";
                    const Node& grant = expect(grants->items()[i], NodeKind::mapping, at);
                    only_keys(grant, at, {"actions", "resources"});
                    const Node* actions = grant.find("actions");
                    const Node* resources = grant.find("resources");
                    if (actions == nullptr || resources == nullptr) {
                        fail(grant, at, "a grant needs both \"actions\" and \"resources\"");
                    }
                    role.grants.push_back(PolicySet::Grant{string_list(*actions, at + ".actions", true),
                                                           string_list(*resources, at + ".resources", true)});
                }
            }
            if (const Node* limits = body.find("approval_limits")) {
                role.approval_limits = currency_amounts(*limits, path + ".approval_limits");
            }
            if (const Node* cross = body.find("cross_tenant")) {
                role.cross_tenant = expect(*cross, NodeKind::boolean, path + ".cross_tenant").as_bool();
            }
        }
        // Inheritance must be acyclic; each role's closure is itself plus everything it inherits.
        enum class Mark : std::uint8_t { none, active, done };
        std::vector<Mark> marks(set.roles_.size(), Mark::none);
        std::vector<std::set<std::size_t>> closure(set.roles_.size());
        const auto visit = [&](auto& self, std::size_t r) -> void {
            if (marks[r] == Mark::done) {
                return;
            }
            if (marks[r] == Mark::active) {
                const contracts::Member& member = roles.members()[r];
                fail(member.value, "roles." + member.key + ".inherits", "role inheritance cycle through '" + member.key + "'");
            }
            marks[r] = Mark::active;
            closure[r].insert(r);
            for (const std::size_t parent : parents[r]) {
                self(self, parent);
                closure[r].insert(closure[parent].begin(), closure[parent].end());
            }
            marks[r] = Mark::done;
        };
        for (std::size_t r = 0; r < set.roles_.size(); ++r) {
            visit(visit, r);
            set.roles_[r].closure.assign(closure[r].begin(), closure[r].end());
        }
    }

    static void compile_rules(PolicySet& set, const Node& rules) {
        expect(rules, NodeKind::sequence, "rules");
        std::set<std::string> ids;
        for (std::size_t i = 0; i < rules.items().size(); ++i) {
            const std::string path = "rules[" + std::to_string(i) + "]";
            const Node& body = expect(rules.items()[i], NodeKind::mapping, path);
            only_keys(body, path, {"id", "effect", "actions", "resources", "when", "description"});
            PolicySet::Rule rule;
            const Node* id = body.find("id");
            const Node* effect = body.find("effect");
            const Node* actions = body.find("actions");
            const Node* resources = body.find("resources");
            if (id == nullptr || effect == nullptr || actions == nullptr || resources == nullptr) {
                fail(body, path, "a rule needs \"id\", \"effect\", \"actions\" and \"resources\"");
            }
            rule.id = expect(*id, NodeKind::string, path + ".id").as_string();
            if (rule.id.empty() || !ids.insert(rule.id).second) {
                fail(*id, path + ".id", rule.id.empty() ? "empty rule id" : "duplicate rule id '" + rule.id + "'");
            }
            const std::string& kind = expect(*effect, NodeKind::string, path + ".effect").as_string();
            if (kind != "deny" && kind != "permit") {
                fail(*effect, path + ".effect", "expected \"deny\" or \"permit\"");
            }
            rule.deny = kind == "deny";
            rule.actions = string_list(*actions, path + ".actions", true);
            rule.resources = string_list(*resources, path + ".resources", true);
            if (const Node* description = body.find("description")) {
                (void)expect(*description, NodeKind::string, path + ".description");
            }
            if (const Node* when = body.find("when")) {
                const std::string& text = expect(*when, NodeKind::string, path + ".when").as_string();
                auto compiled = Condition::compile(text);
                if (const auto* error = std::get_if<ConditionError>(&compiled)) {
                    fail(*when, path + ".when", "at offset " + std::to_string(error->offset) + ": " + error->message);
                }
                rule.when = std::make_shared<const Condition>(std::move(std::get<Condition>(compiled)));
            }
            set.rules_.push_back(std::move(rule));
        }
    }
};

std::variant<std::shared_ptr<const PolicySet>, PolicyError> PolicySet::parse_json(std::string_view text) {
    contracts::DocumentResult document = contracts::parse_json(text);
    if (!document.root) {
        PolicyError error;
        error.path = "$";
        error.message = document.diagnostics.empty() ? "invalid JSON" : document.diagnostics.front().message;
        if (!document.diagnostics.empty()) {
            error.line = document.diagnostics.front().location.line;
            error.column = document.diagnostics.front().location.column;
        }
        return error;
    }
    try {
        return PolicyCompiler::compile(*document.root);
    } catch (CompileFailure& failure) {
        return std::move(failure.error);
    }
}

PolicySet::~PolicySet() = default;

// ---------------------------------------------------------------------------------------------
// Evaluation
// ---------------------------------------------------------------------------------------------

std::vector<std::size_t> PolicySet::role_indexes(const Principal& principal) const {
    std::vector<std::size_t> out;
    for (const std::string& name : principal.roles) {
        for (std::size_t r = 0; r < roles_.size(); ++r) {
            if (roles_[r].name == name) {
                out.insert(out.end(), roles_[r].closure.begin(), roles_[r].closure.end());
                break;
            }
        }
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

std::vector<std::string> PolicySet::effective_roles(const Principal& principal) const {
    std::vector<std::string> out;
    for (const std::size_t r : role_indexes(principal)) {
        out.push_back(roles_[r].name);
    }
    std::sort(out.begin(), out.end());
    return out;
}

std::optional<Amount> PolicySet::limit_of(const std::vector<std::size_t>& roles, std::string_view currency) const {
    std::optional<Amount> best;
    for (const std::size_t r : roles) {
        if (const Amount* limit = lookup(roles_[r].approval_limits, currency)) {
            if (!best || *limit > *best) {
                best = *limit;
            }
        }
    }
    return best;
}

std::optional<Amount> PolicySet::approval_limit(const Principal& principal, std::string_view currency) const {
    return limit_of(role_indexes(principal), currency);
}

bool PolicySet::cross_tenant(const Principal& principal) const {
    const std::vector<std::size_t> roles = role_indexes(principal);
    return std::any_of(roles.begin(), roles.end(), [&](std::size_t r) { return roles_[r].cross_tenant; });
}

bool PolicySet::role_grants(const Principal& principal, std::string_view action, std::string_view resource) const {
    for (const std::size_t r : role_indexes(principal)) {
        for (const Grant& grant : roles_[r].grants) {
            if (any_match(grant.actions, action) && any_match(grant.resources, resource)) {
                return true;
            }
        }
    }
    return false;
}

Decision PolicySet::evaluate(const Request& request) const {
    Decision d;
    d.policy_version = version_;
    const auto deny = [&](DecisionCode code, std::string rule, std::string reason) {
        d.code = code;
        d.rule = std::move(rule);
        d.reason = std::move(reason);
        return d;
    };
    if (request.subject == nullptr || request.resource == nullptr || request.action.empty()) {
        return deny(DecisionCode::invalid_request, {}, "request lacks a subject, resource or action");
    }
    const Principal& subject = *request.subject;
    const Resource& resource = *request.resource;
    const std::int64_t now = request.env.now_ms;

    // 1. Identity.
    if (now < subject.not_before_ms || now >= subject.expires_ms) {
        return deny(DecisionCode::credential_expired, {}, "credential of '" + subject.subject + "' is not valid now");
    }
    const std::vector<std::size_t> roles = role_indexes(subject);

    // 2. Tenant isolation.
    if (resource.tenant_scoped && resource.tenant != subject.tenant) {
        const auto cross =
            std::find_if(roles.begin(), roles.end(), [&](std::size_t r) { return roles_[r].cross_tenant; });
        if (cross == roles.end()) {
            return deny(DecisionCode::tenant_mismatch, {},
                        "'" + subject.subject + "' of tenant '" + subject.tenant + "' cannot reach tenant '" +
                            resource.tenant + "'");
        }
    }

    // 3. Clearance.
    if (static_cast<std::uint8_t>(subject.clearance) < static_cast<std::uint8_t>(resource.sensitivity)) {
        return deny(DecisionCode::insufficient_clearance, {},
                    "clearance " + std::string(to_string(subject.clearance)) + " is below " +
                        std::string(to_string(resource.sensitivity)) + " data");
    }

    const std::string name = resource.name();
    std::vector<std::string> effective;
    effective.reserve(roles.size());
    for (const std::size_t r : roles) {
        effective.push_back(roles_[r].name);
    }
    std::sort(effective.begin(), effective.end());
    ConditionContext ctx;
    ctx.subject = &subject;
    ctx.effective_roles = &effective;
    ctx.action = request.action;
    ctx.resource = &resource;
    ctx.env = &request.env;
    ctx.approver = request.approver;

    // 4. Deny rules (an undecidable condition denies).
    for (const Rule& rule : rules_) {
        if (!rule.deny || !any_match(rule.actions, request.action) || !any_match(rule.resources, name)) {
            continue;
        }
        if (!rule.when) {
            return deny(DecisionCode::denied_by_rule, rule.id, "denied by rule '" + rule.id + "'");
        }
        const ConditionResult result = rule.when->evaluate(ctx);
        if (result.indeterminate()) {
            return deny(DecisionCode::indeterminate, rule.id,
                        "rule '" + rule.id + "' could not be evaluated: " + result.error);
        }
        // Unknown (partial resource): the row-level check decides with the real attributes.
        if (result.value && !result.unknown) {
            return deny(DecisionCode::denied_by_rule, rule.id, "denied by rule '" + rule.id + "'");
        }
    }

    // 5. Grant: a role, or a permit rule.
    std::string granted_by;
    for (const std::size_t r : roles) {
        for (const Grant& grant : roles_[r].grants) {
            if (any_match(grant.actions, request.action) && any_match(grant.resources, name)) {
                granted_by = "role:" + roles_[r].name;
                break;
            }
        }
        if (!granted_by.empty()) {
            break;
        }
    }
    if (granted_by.empty()) {
        for (const Rule& rule : rules_) {
            if (rule.deny || !any_match(rule.actions, request.action) || !any_match(rule.resources, name)) {
                continue;
            }
            if (!rule.when) {
                granted_by = "rule:" + rule.id;
                break;
            }
            const ConditionResult result = rule.when->evaluate(ctx);
            if (result.value || result.unknown) {
                granted_by = (result.unknown ? "rule(provisional):" : "rule:") + rule.id;
                break;
            }
        }
    }
    if (granted_by.empty()) {
        return deny(DecisionCode::no_grant, {},
                    "no role or rule grants '" + request.action + "' on '" + name + "' to '" + subject.subject + "'");
    }

    // 6. Financial controls.
    if (resource.amount && any_match(financial_actions_, request.action)) {
        if (!is_currency_code(resource.currency)) {
            return deny(DecisionCode::invalid_request, {},
                        "amount on '" + name + "' has no valid currency ('" + resource.currency + "')");
        }
        const std::optional<Amount> magnitude = resource.amount->magnitude();
        if (!magnitude) {
            return deny(DecisionCode::invalid_request, {}, "amount out of range");
        }
        const std::optional<Amount> limit = limit_of(roles, resource.currency);
        if (!limit) {
            return deny(DecisionCode::approval_limit_exceeded, {},
                        "'" + subject.subject + "' has no approval limit in " + resource.currency);
        }
        if (*magnitude > *limit) {
            return deny(DecisionCode::approval_limit_exceeded, {},
                        magnitude->to_string() + " " + resource.currency + " exceeds the approval limit of " +
                            limit->to_string() + " " + resource.currency);
        }
        if (const Amount* threshold = lookup(dual_control_, resource.currency); threshold && *magnitude >= *threshold) {
            const std::string what = magnitude->to_string() + " " + resource.currency + " is at or above the " +
                                     threshold->to_string() + " dual-control threshold: ";
            const Principal* approver = request.approver;
            if (approver == nullptr) {
                return deny(DecisionCode::dual_control_required, {}, what + "a co-signer is required");
            }
            if (approver->subject == subject.subject) {
                return deny(DecisionCode::dual_control_required, {}, what + "the co-signer must be another principal");
            }
            if (approver->tenant != subject.tenant) {
                return deny(DecisionCode::dual_control_required, {}, what + "the co-signer must belong to the same tenant");
            }
            if (now < approver->not_before_ms || now >= approver->expires_ms) {
                return deny(DecisionCode::dual_control_required, {}, what + "the co-signer's credential is not valid now");
            }
            const std::optional<Amount> approver_limit = limit_of(role_indexes(*approver), resource.currency);
            if (!approver_limit || *magnitude > *approver_limit) {
                return deny(DecisionCode::dual_control_required, {},
                            what + "the co-signer's approval limit does not cover the amount");
            }
        }
    }

    d.code = DecisionCode::permit;
    d.rule = std::move(granted_by);
    d.reason = "permitted";
    return d;
}

// ---------------------------------------------------------------------------------------------
// Audit
// ---------------------------------------------------------------------------------------------

AuditLog::AuditLog(std::size_t capacity) : capacity_(std::max<std::size_t>(capacity, 1)) {}

AuditDigest AuditLog::chain_hash(const AuditDigest& previous, const AuditRecord& record) {
    std::vector<std::byte> bytes;
    detail::ByteWriter w(bytes);
    w.raw(previous);
    w.u64(record.sequence);
    w.i64(record.time_ms);
    w.str(record.subject);
    w.str(record.tenant);
    w.str(record.action);
    w.str(record.resource);
    w.u8(static_cast<std::uint8_t>(record.code));
    w.str(record.rule);
    w.str(record.reason);
    w.str(record.policy_version);
    return saga::sha256(bytes);
}

void AuditLog::append(const Request& request, const Decision& decision) {
    AuditRecord record;
    record.time_ms = request.env.now_ms;
    if (request.subject != nullptr) {
        record.subject = request.subject->subject;
        record.tenant = request.subject->tenant;
    }
    record.action = request.action;
    if (request.resource != nullptr) {
        record.resource = request.resource->name();
        if (request.resource->tenant_scoped) {
            record.resource += "@" + request.resource->tenant;
        }
    }
    record.code = decision.code;
    record.rule = decision.rule;
    record.reason = decision.reason;
    record.policy_version = decision.policy_version;

    const std::lock_guard lock(mutex_);
    record.sequence = ++total_;
    record.chain = chain_hash(head_, record);
    head_ = record.chain;
    if (records_.size() < capacity_) {
        records_.push_back(std::move(record));
        return;
    }
    anchor_ = records_[first_].chain;
    records_[first_] = std::move(record);
    first_ = (first_ + 1) % capacity_;
}

std::vector<AuditRecord> AuditLog::records() const {
    const std::lock_guard lock(mutex_);
    std::vector<AuditRecord> out;
    out.reserve(records_.size());
    for (std::size_t i = 0; i < records_.size(); ++i) {
        out.push_back(records_[(first_ + i) % records_.size()]);
    }
    return out;
}

std::uint64_t AuditLog::total() const {
    const std::lock_guard lock(mutex_);
    return total_;
}

AuditDigest AuditLog::head() const {
    const std::lock_guard lock(mutex_);
    return head_;
}

AuditDigest AuditLog::anchor() const {
    const std::lock_guard lock(mutex_);
    return anchor_;
}

std::optional<std::size_t> AuditLog::verify(const std::vector<AuditRecord>& records, const AuditDigest& anchor,
                                            std::uint64_t first_sequence) {
    AuditDigest previous = anchor;
    for (std::size_t i = 0; i < records.size(); ++i) {
        if (records[i].sequence != first_sequence + i || chain_hash(previous, records[i]) != records[i].chain) {
            return i;
        }
        previous = records[i].chain;
    }
    return std::nullopt;
}

std::optional<std::size_t> AuditLog::verify() const {
    std::vector<AuditRecord> held;
    AuditDigest anchor;
    std::uint64_t first_sequence = 0;
    AuditDigest head;
    {
        const std::lock_guard lock(mutex_);
        anchor = anchor_;
        head = head_;
        first_sequence = total_ - records_.size() + 1;
        held.reserve(records_.size());
        for (std::size_t i = 0; i < records_.size(); ++i) {
            held.push_back(records_[(first_ + i) % records_.size()]);
        }
    }
    if (auto broken = verify(held, anchor, first_sequence)) {
        return broken;
    }
    // The newest record must be the head: truncating the tail is tampering too.
    if (!held.empty() && held.back().chain != head) {
        return held.size() - 1;
    }
    return std::nullopt;
}

// ---------------------------------------------------------------------------------------------
// Engine
// ---------------------------------------------------------------------------------------------

PolicyEngine::PolicyEngine(std::shared_ptr<const PolicySet> policy, AuditLog* audit)
    : policy_(std::move(policy)), audit_(audit) {}

void PolicyEngine::install(std::shared_ptr<const PolicySet> policy) {
    {
        const std::lock_guard lock(mutex_);
        policy_ = std::move(policy);
    }
    installs_.fetch_add(1, std::memory_order_relaxed);
}

std::shared_ptr<const PolicySet> PolicyEngine::snapshot() const {
    const std::lock_guard lock(mutex_);
    return policy_;
}

void PolicyEngine::count(const Decision& decision) noexcept {
    evaluations_.fetch_add(1, std::memory_order_relaxed);
    (decision.permitted() ? permits_ : denies_).fetch_add(1, std::memory_order_relaxed);
}

Decision PolicyEngine::evaluate(const PolicySet& policy, const Request& request) {
    Decision decision = policy.evaluate(request);
    count(decision);
    return decision;
}

Decision PolicyEngine::authorize(const PolicySet& policy, const Request& request) {
    Decision decision = evaluate(policy, request);
    if (audit_ != nullptr) {
        audit_->append(request, decision);
    }
    observe(request, decision);
    return decision;
}

std::uint64_t PolicyEngine::add_observer(DecisionObserver observer) {
    const std::lock_guard lock(observers_mutex_);
    auto next = observers_ ? std::make_shared<std::map<std::uint64_t, DecisionObserver>>(*observers_)
                           : std::make_shared<std::map<std::uint64_t, DecisionObserver>>();
    const std::uint64_t id = next_observer_++;
    next->emplace(id, std::move(observer));
    observers_ = std::move(next);
    return id;
}

void PolicyEngine::remove_observer(std::uint64_t id) {
    const std::lock_guard lock(observers_mutex_);
    if (!observers_) {
        return;
    }
    auto next = std::make_shared<std::map<std::uint64_t, DecisionObserver>>(*observers_);
    next->erase(id);
    observers_ = std::move(next);
}

void PolicyEngine::observe(const Request& request, const Decision& decision) const {
    std::shared_ptr<const std::map<std::uint64_t, DecisionObserver>> observers;
    {
        const std::lock_guard lock(observers_mutex_);
        observers = observers_;
    }
    if (!observers) {
        return;
    }
    for (const auto& [id, observer] : *observers) {
        try {
            observer(request, decision);
        } catch (...) {
            // An observer failure must not change the decision.
        }
    }
}

Decision PolicyEngine::authorize(const Request& request) {
    const std::shared_ptr<const PolicySet> policy = snapshot();
    if (!policy) {
        Decision decision;
        decision.code = DecisionCode::no_grant;
        decision.reason = "no policy installed";
        count(decision);
        if (audit_ != nullptr) {
            audit_->append(request, decision);
        }
        observe(request, decision);
        return decision;
    }
    return authorize(*policy, request);
}

EngineStats PolicyEngine::stats() const noexcept {
    EngineStats s;
    s.evaluations = evaluations_.load(std::memory_order_relaxed);
    s.permits = permits_.load(std::memory_order_relaxed);
    s.denies = denies_.load(std::memory_order_relaxed);
    s.policy_installs = installs_.load(std::memory_order_relaxed);
    return s;
}

}  // namespace blackbox::policy
