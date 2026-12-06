#pragma once

// bb-policy: the centralized RBAC + ABAC policy engine.
//
// Every RPC (RpcGuard) and every database statement, row read and row write
// (PolicyAccessController) is decided here, by one compiled PolicySet, so the same identity,
// role, tenant, sensitivity and financial rules hold whichever way data is reached.
//
// Policy document (strict JSON; unknown keys are errors):
//
//   {
//     "version": "2026-12-04.1",
//     "roles": {
//       "clerk": {
//         "inherits": ["viewer"],
//         "grants": [{"actions": ["db.insert", "db.update"], "resources": ["table/payments"]}],
//         "approval_limits": {"USD": "10000.00"},
//         "cross_tenant": false
//       }
//     },
//     "rules": [
//       {"id": "writes-need-mfa", "effect": "deny", "actions": ["db.insert", "db.update", "db.delete"],
//        "resources": ["table/*"], "when": "!subject.mfa"},
//       {"id": "own-profile", "effect": "permit", "actions": ["db.select"],
//        "resources": ["table/profiles"], "when": "resource.owner == subject.id"}
//     ],
//     "financial": {"actions": ["db.insert", "db.update", "rpc.call"], "dual_control": {"USD": "50000.00"}}
//   }
//
// Actions are "db.select", "db.insert", "db.update", "db.delete", "db.create_table",
// "db.create_index" and "rpc.call" (and whatever else callers define). Resources are named
// "<type>/<id>": "table/payments", "rpc/ledger.PostPayment". Action and resource patterns are
// globs where '*' matches any run of characters.
//
// Evaluation (deny by default; the first failing step decides, so the reason is specific):
//
//   1. Identity    the principal's validity window contains env.now_ms     (credential_expired)
//   2. Tenant      a tenant-scoped resource belongs to the subject's tenant,
//                  unless one of its roles is cross_tenant                    (tenant_mismatch)
//   3. Clearance   subject.clearance >= resource.sensitivity               (insufficient_clearance)
//   4. Deny rules  no matching deny rule's condition holds; a condition that cannot be
//                  evaluated (type error) denies                    (denied_by_rule / indeterminate)
//   5. Grant       a role (with inheritance) grants the action on the resource, or a matching
//                  permit rule's condition holds                                     (no_grant)
//   6. Financial   for financial actions on a resource carrying an amount: the subject's
//                  approval limit in that currency (the highest over its roles) covers
//                  |amount| (approval_limit_exceeded); at or above the currency's dual-control
//                  threshold a second, distinct, currently valid principal of the same tenant
//                  whose own limit covers |amount| must co-sign       (dual_control_required)
//
// Steps 1-3 and 6 are mandatory controls: no permit rule can override them.
//
// Conditions ("when"): a small expression language over
//     subject.{id, tenant, roles, clearance, mfa, <custom attribute>}
//     resource.{type, id, tenant, sensitivity, amount, currency, <custom attribute>}
//     approver.{id, tenant}   action   env.{now_ms, hour, weekday, channel}
// with literals ('text', "text", 42, 12.50, true, false, null, [list]), the sensitivity
// constants public / internal / confidential / restricted, operators == != < <= > >= in ! && ||
// and parentheses, and the functions has(path) and starts_with(text, prefix). subject.roles
// holds the effective roles (inherited ones included); env.hour (0-23) and env.weekday
// (0 = Sunday) are UTC. Absent attributes are null: == / != compare them, while ordering
// comparisons and `in` involving null are false. Comparing values of incompatible types is
// an evaluation error. For a partial resource (Resource::partial) the row attributes are
// unknown and conditions use three-valued logic: false && unknown is false, true || unknown is
// true, anything else touching an unknown value is unknown.

#include "blackbox/policy/attributes.hpp"
#include "blackbox/policy/credentials.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace blackbox::policy {

/// What a request is about.
struct Resource {
    std::string type;                   ///< "table", "rpc", ...
    std::string id;                     ///< "payments", "ledger.PostPayment", ...
    bool tenant_scoped{false};          ///< Belongs to exactly one tenant (`tenant`, which may be empty: no tenant).
    std::string tenant;
    Sensitivity sensitivity{Sensitivity::public_};
    std::optional<Amount> amount;       ///< Money the action moves or commits, if any.
    std::string currency;               ///< ISO 4217 code of `amount`.
    Attributes attributes;              ///< Custom attributes for rule conditions.
    /// Statement-level question about rows not read yet: tenant, amount, currency and custom
    /// attributes are unknown (not absent). Conditions that depend on them are undecided: an
    /// undecided permit rule grants provisionally and an undecided deny rule does not fire,
    /// because every row is checked again with its real attributes before it is used.
    bool partial{false};

    /// "<type>/<id>", the name grants and rules match.
    [[nodiscard]] std::string name() const { return type + "/" + id; }
};

struct Environment {
    std::int64_t now_ms{0};   ///< Unix milliseconds.
    std::string channel;      ///< "rpc", "sql", ...
};

/// One authorization question. subject and resource must be non-null; approver is the
/// verified co-signer for dual control, if any.
struct Request {
    const Principal* subject{nullptr};
    std::string action;
    const Resource* resource{nullptr};
    Environment env;
    const Principal* approver{nullptr};
};

enum class DecisionCode : std::uint8_t {
    permit = 0,
    credential_expired,
    tenant_mismatch,
    insufficient_clearance,
    denied_by_rule,
    indeterminate,
    no_grant,
    approval_limit_exceeded,
    dual_control_required,
    invalid_request,
};

[[nodiscard]] std::string_view to_string(DecisionCode code) noexcept;

struct Decision {
    DecisionCode code{DecisionCode::no_grant};
    std::string rule;            ///< The rule or role that decided, if any.
    std::string reason;          ///< Human-readable explanation.
    std::string policy_version;  ///< The "version" of the PolicySet that decided.

    [[nodiscard]] bool permitted() const noexcept { return code == DecisionCode::permit; }
};

struct PolicyError {
    std::string path;     ///< Where in the document: "roles.clerk.grants[0].actions".
    std::string message;
    std::uint32_t line{0};
    std::uint32_t column{0};
};

/// Formats as "line:column: path: message".
[[nodiscard]] std::string to_string(const PolicyError& error);

class Condition;  // Internal (src/policy/condition.hpp).

/// A compiled, immutable policy document. Thread-safe: evaluate() may run concurrently.
class PolicySet {
public:
    [[nodiscard]] static std::variant<std::shared_ptr<const PolicySet>, PolicyError> parse_json(std::string_view text);

    ~PolicySet();
    PolicySet(const PolicySet&) = delete;
    PolicySet& operator=(const PolicySet&) = delete;

    [[nodiscard]] Decision evaluate(const Request& request) const;

    [[nodiscard]] const std::string& version() const noexcept { return version_; }
    /// The roles a principal holds, inherited ones included, sorted. Unknown role names are dropped.
    [[nodiscard]] std::vector<std::string> effective_roles(const Principal& principal) const;
    /// The highest approval limit over the principal's effective roles; nullopt if none covers the currency.
    [[nodiscard]] std::optional<Amount> approval_limit(const Principal& principal, std::string_view currency) const;
    [[nodiscard]] bool cross_tenant(const Principal& principal) const;
    /// Whether a role grant (not a permit rule) covers the action on the resource name.
    [[nodiscard]] bool role_grants(const Principal& principal, std::string_view action, std::string_view resource) const;

    struct Grant {
        std::vector<std::string> actions;
        std::vector<std::string> resources;
    };
    struct Role {
        std::string name;
        std::vector<std::size_t> closure;  ///< Indexes of this role and every role it inherits.
        std::vector<Grant> grants;
        std::vector<std::pair<std::string, Amount>> approval_limits;  ///< (currency, limit), sorted.
        bool cross_tenant{false};
    };
    struct Rule {
        std::string id;
        bool deny{true};
        std::vector<std::string> actions;
        std::vector<std::string> resources;
        std::shared_ptr<const Condition> when;  ///< Null: always.
    };

private:
    PolicySet() = default;
    friend class PolicyCompiler;

    /// Indexes of the roles the principal holds, closure applied, ascending.
    [[nodiscard]] std::vector<std::size_t> role_indexes(const Principal& principal) const;
    [[nodiscard]] std::optional<Amount> limit_of(const std::vector<std::size_t>& roles, std::string_view currency) const;

    std::string version_;
    std::vector<Role> roles_;
    std::vector<Rule> rules_;
    std::vector<std::string> financial_actions_;
    std::vector<std::pair<std::string, Amount>> dual_control_;  ///< (currency, threshold), sorted.
};

/// True when `pattern` ('*' = any run of characters) matches all of `text`.
[[nodiscard]] bool glob_match(std::string_view pattern, std::string_view text) noexcept;

// ---------------------------------------------------------------------------------------------
// Audit
// ---------------------------------------------------------------------------------------------

using AuditDigest = std::array<std::byte, 32>;

struct AuditRecord {
    std::uint64_t sequence{0};    ///< 1, 2, 3, ... with no gaps.
    std::int64_t time_ms{0};
    std::string subject;
    std::string tenant;
    std::string action;
    std::string resource;
    DecisionCode code{DecisionCode::no_grant};
    std::string rule;
    std::string reason;
    std::string policy_version;
    AuditDigest chain{};          ///< SHA-256(previous chain || encoding of this record's fields).
};

/// Tamper-evident decision log: each record's chain hash covers its fields and every record
/// before it, so altering, removing or reordering any retained record breaks verify(). When
/// more than `capacity` records are held the oldest are dropped; the chain hash of the last
/// dropped record is kept as the anchor the remaining ones are verified from. Thread-safe.
class AuditLog {
public:
    explicit AuditLog(std::size_t capacity = 1u << 20);

    void append(const Request& request, const Decision& decision);

    [[nodiscard]] std::vector<AuditRecord> records() const;
    [[nodiscard]] std::uint64_t total() const;
    /// Chain hash of the newest record (the anchor if none is held).
    [[nodiscard]] AuditDigest head() const;
    /// nullopt when the retained records form an intact chain from the anchor; otherwise the
    /// position (in records()) of the first broken one.
    [[nodiscard]] std::optional<std::size_t> verify() const;
    /// Verifies a list of records exported from a log, starting from `anchor`.
    [[nodiscard]] static std::optional<std::size_t> verify(const std::vector<AuditRecord>& records,
                                                           const AuditDigest& anchor, std::uint64_t first_sequence);
    [[nodiscard]] AuditDigest anchor() const;

    /// For tests: direct access to stored records, to simulate tampering.
    template <typename F>
    void mutate_for_test(F&& f) {
        const std::lock_guard lock(mutex_);
        f(records_);
    }

    [[nodiscard]] static AuditDigest chain_hash(const AuditDigest& previous, const AuditRecord& record);

private:
    mutable std::mutex mutex_;
    std::size_t capacity_;
    std::vector<AuditRecord> records_;
    std::size_t first_{0};  ///< records_ is a ring once full: index of the oldest.
    AuditDigest anchor_{};
    AuditDigest head_{};
    std::uint64_t total_{0};
};

// ---------------------------------------------------------------------------------------------
// Engine
// ---------------------------------------------------------------------------------------------

struct EngineStats {
    std::uint64_t evaluations{0};
    std::uint64_t permits{0};
    std::uint64_t denies{0};
    std::uint64_t policy_installs{0};
};

/// The central decision point. Holds the active PolicySet; install() swaps it atomically, so a
/// policy change takes effect for every enforcement point at once while decisions already
/// running finish on the set they started with. Thread-safe.
class PolicyEngine {
public:
    /// `audit` (optional) receives every authorize() decision; it must outlive the engine.
    explicit PolicyEngine(std::shared_ptr<const PolicySet> policy, AuditLog* audit = nullptr);

    void install(std::shared_ptr<const PolicySet> policy);
    [[nodiscard]] std::shared_ptr<const PolicySet> snapshot() const;

    /// Decides and audits.
    [[nodiscard]] Decision authorize(const Request& request);
    /// Decides against a given snapshot (one statement's consistent view) and audits.
    [[nodiscard]] Decision authorize(const PolicySet& policy, const Request& request);
    /// Decides without auditing (row visibility filtering, dry runs).
    [[nodiscard]] Decision evaluate(const PolicySet& policy, const Request& request);

    [[nodiscard]] EngineStats stats() const noexcept;
    [[nodiscard]] AuditLog* audit() const noexcept { return audit_; }

    /// Called with every authorize() decision (not evaluate()), on the deciding thread, e.g. to
    /// append it to an append-only ledger. Exceptions are swallowed. Returns an id for
    /// remove_observer().
    using DecisionObserver = std::function<void(const Request&, const Decision&)>;
    std::uint64_t add_observer(DecisionObserver observer);
    void remove_observer(std::uint64_t id);

private:
    void count(const Decision& decision) noexcept;
    void observe(const Request& request, const Decision& decision) const;

    mutable std::mutex mutex_;
    std::shared_ptr<const PolicySet> policy_;
    AuditLog* audit_;
    std::atomic<std::uint64_t> evaluations_{0};
    std::atomic<std::uint64_t> permits_{0};
    std::atomic<std::uint64_t> denies_{0};
    std::atomic<std::uint64_t> installs_{0};
    mutable std::mutex observers_mutex_;
    std::shared_ptr<const std::map<std::uint64_t, DecisionObserver>> observers_;
    std::uint64_t next_observer_{1};
};

/// Unix milliseconds from the system clock.
[[nodiscard]] std::int64_t system_now_ms() noexcept;

}  // namespace blackbox::policy
