#pragma once

// bb-hitl: Human-in-the-Loop cryptographic approval gates.
//
// A gate stands between an intent to do something risky and doing it. Policy (GatePolicy)
// decides which actions need sign-off; a gated action becomes an ApprovalRequest that waits,
// suspended, until enough authorized humans sign it with their own Ed25519 keys.
//
//   1. require(draft)   The first matching GateRule (action glob + attribute thresholds, e.g.
//                       tool:bank.* with amount >= 10000) turns the draft into a pending
//                       ApprovalRequest; no matching rule means no approval is needed. The
//                       request id derives from the stable parts of the draft (correlation,
//                       action, payload digest, tenant, requester), so a retried, crashed or
//                       replayed caller finds its existing request instead of opening another.
//   2. decide(decision) An approver signs (approve | reject) over the request's *digest*:
//                       SHA-256 of its canonical encoding, which binds the action, the payload
//                       digest, the attributes, the risk, the requirement and the expiry. The
//                       gate verifies the signature against the approver's registered public key
//                       and then the requirement: approver role, same tenant, not the requester
//                       (separation of duties), one vote per approver, signed inside the
//                       request's lifetime. A quorum of approvals approves; with `veto`, one
//                       authorized rejection rejects.
//   3. consume(id, payload digest, consumer)
//                       Executing an approved action claims it, once. The payload presented at
//                       execution must hash to the approved digest (no approve-A, execute-B), and
//                       a request is consumed by exactly one consumer; the same consumer may
//                       claim it again (an at-least-once workflow re-running its step).
//
// Requests expire: a pending request past its expiry is closed as expired the next time it is
// touched, or by expire_due(). Everything is durable when the gate has a FileSystem: an
// append-only log of framed records, each carrying SHA-256(previous chain || record), synced
// before the call returns. open() replays it, re-verifying every signature against the public
// key recorded with it; an altered, reordered or forged record fails with log_corrupt, while a
// torn final record (a crash mid-append) is dropped.
//
// A closed, approved request yields an ApprovalCertificate — the request and its signed
// approvals — that anyone holding the approvers' public keys can verify offline.
//
// Thread-safe. Listeners run after the gate's lock is released, so they may call back in.

#include "blackbox/hitl/ed25519.hpp"
#include "blackbox/storage/lsm/file_system.hpp"

#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace blackbox::hitl {

enum class HitlErrc {
    invalid_argument = 1,
    unknown_request,
    bad_signature,       ///< The signature does not verify under the approver's key.
    unknown_approver,    ///< No such approver / key id.
    approver_revoked,
    not_authorized,      ///< The approver lacks every role the requirement accepts.
    self_approval,       ///< The requester may not approve its own request.
    tenant_mismatch,
    already_voted,       ///< This approver already decided this request.
    request_closed,      ///< Not pending any more (approved, rejected, expired, cancelled or consumed).
    request_expired,
    signature_window,    ///< Signed before the request existed, after it expired, or in the future.
    digest_mismatch,     ///< Signed over, or executing, something other than the request.
    already_consumed,    ///< Approved work was already claimed by another consumer.
    not_approved,        ///< consume() of a request that is still pending.
    log_corrupt,
    storage_failure,
};

[[nodiscard]] const std::error_category& hitl_category() noexcept;
[[nodiscard]] std::error_code make_error_code(HitlErrc code) noexcept;

using Digest = std::array<std::byte, 32>;

[[nodiscard]] std::string hex(std::span<const std::byte> bytes);

enum class RiskLevel : std::uint8_t { low, medium, high, critical };
enum class Origin : std::uint8_t { workflow, tool_call, other };
enum class Verdict : std::uint8_t { approve = 1, reject = 2 };
enum class RequestState : std::uint8_t { pending, approved, rejected, expired, cancelled, consumed };

[[nodiscard]] std::string_view to_string(RiskLevel level) noexcept;
[[nodiscard]] std::string_view to_string(RequestState state) noexcept;

/// Who must sign off.
struct Requirement {
    std::uint32_t quorum{1};                  ///< Distinct approvals needed (>= 1).
    std::vector<std::string> approver_roles;  ///< The approver must hold one; empty: any approver.
    bool forbid_requester{true};              ///< Separation of duties.
    bool same_tenant{true};
    bool veto{true};                          ///< One authorized rejection rejects.

    bool operator==(const Requirement&) const = default;
};

/// attribute >= at_least, compared as exact decimals. A present attribute that is not a decimal
/// counts as meeting the threshold (fail closed: it needs approval).
struct Threshold {
    std::string attribute;
    std::string at_least;
};

struct GateRule {
    std::string id;
    std::string action_pattern;        ///< Glob: '*' matches any run of characters.
    std::vector<Threshold> any_of;     ///< Empty: every matching action needs approval.
    RiskLevel risk{RiskLevel::high};
    Requirement requirement;
    std::int64_t ttl_ms{3'600'000};    ///< How long approvers have.
};

struct GatePolicy {
    std::vector<GateRule> rules;       ///< First match wins.

    /// nullopt when well formed; otherwise what is wrong.
    [[nodiscard]] std::optional<std::string> validate() const;
};

/// What a caller wants to do, before policy decides whether it needs approval.
struct ApprovalDraft {
    Origin origin{Origin::other};
    std::string tenant;
    std::string requester;                         ///< Principal or agent asking.
    std::string action;                            ///< "saga:payout.transfer", "tool:bank.transfer"
    std::vector<std::byte> payload;                ///< The exact bytes that will be acted on.
    std::string summary;                           ///< What the approver is shown.
    std::map<std::string, std::string> attributes; ///< amount, currency, recipient, ...
    std::string correlation;                       ///< Saga step execution, tool call id, ...
};

struct ApprovalRequest {
    std::string id;
    Digest digest{};          ///< What approvers sign: SHA-256 of every field below.
    Origin origin{Origin::other};
    std::string tenant;
    std::string requester;
    std::string action;
    Digest payload_digest{};
    std::string summary;
    std::map<std::string, std::string> attributes;
    std::string correlation;
    RiskLevel risk{RiskLevel::high};
    std::string rule;
    Requirement requirement;
    std::int64_t created_at_ms{0};
    std::int64_t expires_at_ms{0};

    bool operator==(const ApprovalRequest&) const = default;
};

[[nodiscard]] Digest request_digest(const ApprovalRequest& request);
[[nodiscard]] Digest payload_digest(std::span<const std::byte> payload);

// ---------------------------------------------------------------------------------- approvers

struct Approver {
    std::string id;
    std::string key_id;
    std::string tenant;
    std::vector<std::string> roles;
    ed25519::PublicKey key{};
    bool revoked{false};
};

/// Approvers' public keys. An approver may hold several keys (rotation); keys are revoked
/// individually. Thread-safe.
class ApproverDirectory {
public:
    /// False for an empty id / key id or a duplicate (id, key id).
    bool add(Approver approver);
    void revoke(std::string_view id, std::string_view key_id);
    [[nodiscard]] std::optional<Approver> find(std::string_view id, std::string_view key_id) const;

private:
    mutable std::mutex mutex_;
    std::map<std::pair<std::string, std::string>, Approver> approvers_;
};

// ---------------------------------------------------------------------------------- decisions

struct SignedDecision {
    std::string request_id;
    Digest request_digest{};
    Verdict verdict{Verdict::approve};
    std::string approver;
    std::string key_id;
    std::int64_t signed_at_ms{0};
    std::string comment;
    ed25519::Signature signature{};

    bool operator==(const SignedDecision&) const = default;
};

/// The exact bytes an approver signs (domain-separated, length-prefixed).
[[nodiscard]] std::vector<std::byte> decision_message(const SignedDecision& decision);

/// Client side: what an approver's device does with its private seed.
[[nodiscard]] SignedDecision sign_decision(const ed25519::Seed& seed, const ApprovalRequest& request, Verdict verdict,
                                           std::string approver, std::string key_id, std::int64_t now_ms,
                                           std::string comment = {});

struct ApprovalRecord {
    ApprovalRequest request;
    RequestState state{RequestState::pending};
    std::vector<SignedDecision> decisions;  ///< Accepted decisions, in order.
    std::string closed_reason;
    std::int64_t closed_at_ms{0};
    std::string consumer;                   ///< Who executed it (consumed).

    [[nodiscard]] std::uint32_t approvals() const;
};

struct ApprovalCertificate {
    ApprovalRequest request;
    std::vector<SignedDecision> approvals;
};

/// Offline verification: the request digest is recomputed, every approval's signature checked
/// against the directory, and the request's own requirement re-applied (distinct authorized
/// approvers, tenant, separation of duties, signing window, quorum).
[[nodiscard]] std::error_code verify_certificate(const ApprovalCertificate& certificate,
                                                 const ApproverDirectory& directory);

// --------------------------------------------------------------------------------------- gate

struct Ticket {
    bool required{false};       ///< False: no rule matched; go ahead.
    std::string request_id;
    RequestState state{RequestState::pending};
    std::int64_t expires_at_ms{0};
    Digest payload_digest{};
};

struct GateOptions {
    std::string log_name{"hitl-approvals.log"};
    std::int64_t max_clock_skew_ms{300'000};  ///< Tolerated approver clock lead.
};

struct GateStats {
    std::uint64_t requests{0};
    std::uint64_t decisions{0};
    std::uint64_t refused_decisions{0};
    std::uint64_t approved{0};
    std::uint64_t rejected{0};
    std::uint64_t expired{0};
    std::uint64_t consumed{0};
    std::uint64_t records_replayed{0};
};

using GateClock = std::function<std::int64_t()>;
using GateListener = std::function<void(const ApprovalRecord&)>;

class ApprovalGate {
public:
    /// `fs` may be null (memory only). `directory` must outlive the gate. invalid_argument for
    /// an invalid policy; log_corrupt / storage_failure while recovering the log.
    static std::error_code open(storage::lsm::FileSystem* fs, const ApproverDirectory& directory, GatePolicy policy,
                                GateClock clock, GateOptions options, std::unique_ptr<ApprovalGate>& out);
    ~ApprovalGate();
    ApprovalGate(const ApprovalGate&) = delete;
    ApprovalGate& operator=(const ApprovalGate&) = delete;

    /// Whether the draft needs approval, and if so its (new or existing) request.
    std::error_code require(const ApprovalDraft& draft, Ticket& out);
    /// Verifies and records one signed decision; `state` (optional) receives the request's state.
    std::error_code decide(const SignedDecision& decision, RequestState* state = nullptr);
    std::error_code cancel(std::string_view id, std::string_view reason);
    /// Claims an approved request for execution of exactly `payload` by `consumer`.
    std::error_code consume(std::string_view id, const Digest& payload, std::string_view consumer);
    /// Closes every pending request past its expiry; returns how many.
    std::size_t expire_due();

    [[nodiscard]] std::optional<ApprovalRecord> find(std::string_view id) const;
    /// Pending requests (of one tenant, or all when empty), oldest first.
    [[nodiscard]] std::vector<ApprovalRecord> pending(std::string_view tenant = {}) const;
    std::error_code certificate(std::string_view id, ApprovalCertificate& out) const;
    [[nodiscard]] Digest chain_head() const;
    [[nodiscard]] GateStats stats() const;

    /// Registers a listener; returns an id for remove_listener(). A listener may still be
    /// running (on another thread) when remove_listener() returns, so listeners must not
    /// capture objects that can die first: capture shared state instead.
    std::uint64_t add_listener(GateListener listener);
    void remove_listener(std::uint64_t id);

    struct Impl;

private:
    explicit ApprovalGate(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

}  // namespace blackbox::hitl

template <>
struct std::is_error_code_enum<blackbox::hitl::HitlErrc> : std::true_type {};
