#include "blackbox/hitl/gate.hpp"

#include "blackbox/policy/attributes.hpp"
#include "blackbox/policy/policy.hpp"
#include "blackbox/saga/idempotency.hpp"
#include "codec.hpp"

#include <algorithm>
#include <set>
#include <utility>

namespace blackbox::hitl {

// ------------------------------------------------------------------------------------- basics

namespace {

class HitlCategory final : public std::error_category {
public:
    const char* name() const noexcept override { return "bb-hitl"; }
    std::string message(int code) const override {
        switch (static_cast<HitlErrc>(code)) {
            case HitlErrc::invalid_argument: return "invalid argument";
            case HitlErrc::unknown_request: return "unknown approval request";
            case HitlErrc::bad_signature: return "the decision's signature does not verify";
            case HitlErrc::unknown_approver: return "unknown approver or key";
            case HitlErrc::approver_revoked: return "the approver's key is revoked";
            case HitlErrc::not_authorized: return "the approver is not authorized for this request";
            case HitlErrc::self_approval: return "a requester may not approve its own request";
            case HitlErrc::tenant_mismatch: return "the approver belongs to another tenant";
            case HitlErrc::already_voted: return "this approver already decided this request";
            case HitlErrc::request_closed: return "the request is no longer pending";
            case HitlErrc::request_expired: return "the request has expired";
            case HitlErrc::signature_window: return "the decision was signed outside the request's lifetime";
            case HitlErrc::digest_mismatch: return "the digest does not match the request";
            case HitlErrc::already_consumed: return "the approved request was already executed by another consumer";
            case HitlErrc::not_approved: return "the request is not approved";
            case HitlErrc::log_corrupt: return "the approval log is corrupt or was tampered with";
            case HitlErrc::storage_failure: return "the approval log could not be written";
        }
        return "unknown bb-hitl error";
    }
};

constexpr std::string_view kRequestDomain = "BLACKBOX-HITL-REQUEST-v1";
constexpr std::string_view kIdDomain = "BLACKBOX-HITL-ID-v1";
constexpr std::string_view kDecisionDomain = "BLACKBOX-HITL-DECISION-v1";
constexpr std::string_view kChainDomain = "BLACKBOX-HITL-LOG-v1";

}  // namespace

const std::error_category& hitl_category() noexcept {
    static const HitlCategory category;
    return category;
}

std::error_code make_error_code(HitlErrc code) noexcept { return {static_cast<int>(code), hitl_category()}; }

std::string hex(std::span<const std::byte> bytes) { return saga::to_hex(bytes); }

std::string_view to_string(RiskLevel level) noexcept {
    switch (level) {
        case RiskLevel::low: return "low";
        case RiskLevel::medium: return "medium";
        case RiskLevel::high: return "high";
        case RiskLevel::critical: return "critical";
    }
    return "unknown";
}

std::string_view to_string(RequestState state) noexcept {
    switch (state) {
        case RequestState::pending: return "pending";
        case RequestState::approved: return "approved";
        case RequestState::rejected: return "rejected";
        case RequestState::expired: return "expired";
        case RequestState::cancelled: return "cancelled";
        case RequestState::consumed: return "consumed";
    }
    return "unknown";
}

// ------------------------------------------------------------------------------- encodings

namespace {

void write_requirement(detail::ByteWriter& w, const Requirement& r) {
    w.u32(r.quorum);
    w.u32(static_cast<std::uint32_t>(r.approver_roles.size()));
    for (const std::string& role : r.approver_roles) {
        w.str(role);
    }
    w.u8(r.forbid_requester ? 1 : 0);
    w.u8(r.same_tenant ? 1 : 0);
    w.u8(r.veto ? 1 : 0);
}

bool read_requirement(detail::ByteReader& r, Requirement& out) {
    out.quorum = r.u32();
    const std::uint32_t roles = r.count(4);
    for (std::uint32_t i = 0; i < roles && r.ok(); ++i) {
        out.approver_roles.push_back(r.str());
    }
    const std::uint8_t a = r.u8();
    const std::uint8_t b = r.u8();
    const std::uint8_t c = r.u8();
    out.forbid_requester = a == 1;
    out.same_tenant = b == 1;
    out.veto = c == 1;
    return r.ok() && a <= 1 && b <= 1 && c <= 1 && out.quorum >= 1;
}

/// Every field except id and digest, canonically: the digest's preimage and the log record body.
void write_request_body(detail::ByteWriter& w, const ApprovalRequest& q) {
    w.u8(static_cast<std::uint8_t>(q.origin));
    w.str(q.tenant);
    w.str(q.requester);
    w.str(q.action);
    w.raw(q.payload_digest);
    w.str(q.summary);
    w.u32(static_cast<std::uint32_t>(q.attributes.size()));
    for (const auto& [k, v] : q.attributes) {  // std::map: sorted, so canonical
        w.str(k);
        w.str(v);
    }
    w.str(q.correlation);
    w.u8(static_cast<std::uint8_t>(q.risk));
    w.str(q.rule);
    write_requirement(w, q.requirement);
    w.i64(q.created_at_ms);
    w.i64(q.expires_at_ms);
}

bool read_request_body(detail::ByteReader& r, ApprovalRequest& q) {
    const std::uint8_t origin = r.u8();
    q.tenant = r.str();
    q.requester = r.str();
    q.action = r.str();
    r.raw(q.payload_digest);
    q.summary = r.str();
    const std::uint32_t n = r.count(8);
    for (std::uint32_t i = 0; i < n && r.ok(); ++i) {
        std::string k = r.str();
        std::string v = r.str();
        q.attributes.emplace(std::move(k), std::move(v));
    }
    q.correlation = r.str();
    const std::uint8_t risk = r.u8();
    q.rule = r.str();
    const bool requirement = read_requirement(r, q.requirement);
    q.created_at_ms = r.i64();
    q.expires_at_ms = r.i64();
    q.origin = static_cast<Origin>(origin);
    q.risk = static_cast<RiskLevel>(risk);
    return r.ok() && requirement && origin <= static_cast<std::uint8_t>(Origin::other) &&
           risk <= static_cast<std::uint8_t>(RiskLevel::critical);
}

std::string request_id(const ApprovalDraft& d, const Digest& payload) {
    saga::Sha256 h;
    std::vector<std::byte> bytes;
    detail::ByteWriter w(bytes);
    w.str(kIdDomain);
    w.str(d.correlation);
    w.str(d.action);
    w.str(d.tenant);
    w.str(d.requester);
    w.raw(payload);
    h.update(bytes);
    const saga::Digest digest = h.finish();
    return "apr-" + hex(std::span(digest.data(), 16));
}

void write_decision(detail::ByteWriter& w, const SignedDecision& d) {
    w.str(d.request_id);
    w.raw(d.request_digest);
    w.u8(static_cast<std::uint8_t>(d.verdict));
    w.str(d.approver);
    w.str(d.key_id);
    w.i64(d.signed_at_ms);
    w.str(d.comment);
    w.raw(d.signature);
}

bool read_decision(detail::ByteReader& r, SignedDecision& d) {
    d.request_id = r.str();
    r.raw(d.request_digest);
    const std::uint8_t verdict = r.u8();
    d.approver = r.str();
    d.key_id = r.str();
    d.signed_at_ms = r.i64();
    d.comment = r.str();
    r.raw(d.signature);
    d.verdict = static_cast<Verdict>(verdict);
    return r.ok() && (verdict == 1 || verdict == 2);
}

bool holds_any(const std::vector<std::string>& have, const std::vector<std::string>& accepted) {
    return accepted.empty() || std::any_of(accepted.begin(), accepted.end(), [&](const std::string& role) {
               return std::find(have.begin(), have.end(), role) != have.end();
           });
}

/// The requirement checks shared by decide() and verify_certificate().
std::error_code authorize(const ApprovalRequest& q, const Approver& a, const SignedDecision& d,
                          std::int64_t skew_ms) {
    if (a.revoked) {
        return HitlErrc::approver_revoked;
    }
    if (d.request_id != q.id || d.request_digest != q.digest) {
        return HitlErrc::digest_mismatch;
    }
    if (!ed25519::verify(a.key, decision_message(d), d.signature)) {
        return HitlErrc::bad_signature;
    }
    if (d.signed_at_ms < q.created_at_ms - skew_ms || d.signed_at_ms > q.expires_at_ms) {
        return HitlErrc::signature_window;
    }
    if (!holds_any(a.roles, q.requirement.approver_roles)) {
        return HitlErrc::not_authorized;
    }
    if (q.requirement.same_tenant && a.tenant != q.tenant) {
        return HitlErrc::tenant_mismatch;
    }
    if (q.requirement.forbid_requester && a.id == q.requester) {
        return HitlErrc::self_approval;
    }
    return {};
}

}  // namespace

Digest request_digest(const ApprovalRequest& request) {
    std::vector<std::byte> bytes;
    detail::ByteWriter w(bytes);
    w.str(kRequestDomain);
    w.str(request.id);
    write_request_body(w, request);
    return saga::sha256(bytes);
}

Digest payload_digest(std::span<const std::byte> payload) { return saga::sha256(payload); }

std::vector<std::byte> decision_message(const SignedDecision& d) {
    std::vector<std::byte> bytes;
    detail::ByteWriter w(bytes);
    w.str(kDecisionDomain);
    w.str(d.request_id);
    w.raw(d.request_digest);
    w.u8(static_cast<std::uint8_t>(d.verdict));
    w.str(d.approver);
    w.str(d.key_id);
    w.i64(d.signed_at_ms);
    w.str(d.comment);
    return bytes;
}

SignedDecision sign_decision(const ed25519::Seed& seed, const ApprovalRequest& request, Verdict verdict,
                             std::string approver, std::string key_id, std::int64_t now_ms, std::string comment) {
    SignedDecision d;
    d.request_id = request.id;
    d.request_digest = request.digest;
    d.verdict = verdict;
    d.approver = std::move(approver);
    d.key_id = std::move(key_id);
    d.signed_at_ms = now_ms;
    d.comment = std::move(comment);
    d.signature = ed25519::sign(seed, decision_message(d));
    return d;
}

std::uint32_t ApprovalRecord::approvals() const {
    return static_cast<std::uint32_t>(std::count_if(decisions.begin(), decisions.end(),
                                                    [](const SignedDecision& d) { return d.verdict == Verdict::approve; }));
}

// ------------------------------------------------------------------------------------- policy

std::optional<std::string> GatePolicy::validate() const {
    std::set<std::string> ids;
    for (const GateRule& rule : rules) {
        if (rule.id.empty() || !ids.insert(rule.id).second) {
            return "rule ids must be non-empty and unique ('" + rule.id + "')";
        }
        if (rule.action_pattern.empty()) {
            return "rule '" + rule.id + "' has no action pattern";
        }
        if (rule.requirement.quorum < 1 || rule.requirement.quorum > 16) {
            return "rule '" + rule.id + "' needs a quorum of 1..16";
        }
        if (rule.ttl_ms <= 0) {
            return "rule '" + rule.id + "' needs a positive ttl";
        }
        for (const Threshold& t : rule.any_of) {
            if (t.attribute.empty() || !policy::Amount::parse(t.at_least)) {
                return "rule '" + rule.id + "' has an invalid threshold on '" + t.attribute + "'";
            }
        }
    }
    return std::nullopt;
}

namespace {

const GateRule* match(const GatePolicy& policy, const ApprovalDraft& draft) {
    for (const GateRule& rule : policy.rules) {
        if (!policy::glob_match(rule.action_pattern, draft.action)) {
            continue;
        }
        if (rule.any_of.empty()) {
            return &rule;
        }
        for (const Threshold& t : rule.any_of) {
            const auto it = draft.attributes.find(t.attribute);
            if (it == draft.attributes.end()) {
                continue;
            }
            const std::optional<policy::Amount> value = policy::Amount::parse(it->second);
            const std::optional<policy::Amount> limit = policy::Amount::parse(t.at_least);
            const std::optional<policy::Amount> magnitude = value ? value->magnitude() : std::nullopt;
            // Not a decimal (or unrepresentable): fail closed, it needs approval.
            if (!magnitude || *magnitude >= *limit) {
                return &rule;
            }
        }
    }
    return nullptr;
}

}  // namespace

// --------------------------------------------------------------------------------- directory

bool ApproverDirectory::add(Approver approver) {
    if (approver.id.empty() || approver.key_id.empty()) {
        return false;
    }
    const std::lock_guard lock(mutex_);
    auto key = std::pair{approver.id, approver.key_id};
    return approvers_.emplace(std::move(key), std::move(approver)).second;
}

void ApproverDirectory::revoke(std::string_view id, std::string_view key_id) {
    const std::lock_guard lock(mutex_);
    const auto it = approvers_.find(std::pair{std::string(id), std::string(key_id)});
    if (it != approvers_.end()) {
        it->second.revoked = true;
    }
}

std::optional<Approver> ApproverDirectory::find(std::string_view id, std::string_view key_id) const {
    const std::lock_guard lock(mutex_);
    const auto it = approvers_.find(std::pair{std::string(id), std::string(key_id)});
    return it == approvers_.end() ? std::nullopt : std::optional<Approver>(it->second);
}

std::error_code verify_certificate(const ApprovalCertificate& certificate, const ApproverDirectory& directory) {
    const ApprovalRequest& q = certificate.request;
    if (request_digest(q) != q.digest) {
        return HitlErrc::digest_mismatch;
    }
    std::set<std::string> seen;
    for (const SignedDecision& d : certificate.approvals) {
        if (d.verdict != Verdict::approve) {
            return HitlErrc::invalid_argument;
        }
        const std::optional<Approver> a = directory.find(d.approver, d.key_id);
        if (!a) {
            return HitlErrc::unknown_approver;
        }
        if (std::error_code ec = authorize(q, *a, d, GateOptions{}.max_clock_skew_ms)) {
            return ec;
        }
        if (!seen.insert(d.approver).second) {
            return HitlErrc::already_voted;
        }
    }
    if (seen.size() < q.requirement.quorum) {
        return HitlErrc::not_approved;
    }
    return {};
}

// -------------------------------------------------------------------------------------- gate

namespace {

enum class RecordType : std::uint8_t { opened = 1, decision = 2, closed = 3, consumed = 4 };
constexpr std::size_t kMaxRecord = 1u << 20;

}  // namespace

struct ApprovalGate::Impl {
    const ApproverDirectory& directory;
    GatePolicy policy;
    GateClock clock;
    GateOptions options;
    std::shared_ptr<storage::LogStorage> log;
    std::uint64_t offset{0};
    Digest chain{};
    std::map<std::string, ApprovalRecord, std::less<>> records;
    std::vector<std::string> order;  ///< Creation order.
    std::map<std::uint64_t, GateListener> listener_map;
    std::uint64_t next_listener{1};
    GateStats stats;

    [[nodiscard]] std::vector<GateListener> listeners() const {
        std::vector<GateListener> out;
        for (const auto& [id, l] : listener_map) {
            out.push_back(l);
        }
        return out;
    }
    mutable std::mutex mutex;

    Impl(const ApproverDirectory& d, GatePolicy p, GateClock c, GateOptions o)
        : directory(d), policy(std::move(p)), clock(std::move(c)), options(std::move(o)) {}

    static Digest next_chain(const Digest& previous, std::span<const std::byte> payload) {
        saga::Sha256 h;
        h.update(kChainDomain);
        h.update(previous);
        h.update(payload);
        return h.finish();
    }

    /// Frames, chains, writes and syncs one record. Nothing in memory changes on failure.
    std::error_code append(const std::vector<std::byte>& payload) {
        const Digest next = next_chain(chain, payload);
        if (log) {
            std::vector<std::byte> frame;
            detail::ByteWriter w(frame);
            // The length is stored with its complement: a damaged length is corruption, not a
            // torn tail that would silently drop every record after it.
            w.u32(static_cast<std::uint32_t>(payload.size()));
            w.u32(~static_cast<std::uint32_t>(payload.size()));
            w.raw(payload);
            w.raw(next);
            if (log->write_at(offset, frame) || log->sync()) {
                // Leave no half-written frame behind for the next append to follow.
                (void)log->truncate(offset);
                return HitlErrc::storage_failure;
            }
            offset += frame.size();
        }
        chain = next;
        return {};
    }

    // --- state transitions, shared by live calls and log replay --------------------------

    void apply_opened(ApprovalRequest request) {
        const std::string id = request.id;
        ApprovalRecord record;
        record.request = std::move(request);
        records.emplace(id, std::move(record));
        order.push_back(id);
        ++stats.requests;
    }

    void apply_decision(ApprovalRecord& r, const SignedDecision& d) {
        r.decisions.push_back(d);
        ++stats.decisions;
        if (d.verdict == Verdict::reject && r.request.requirement.veto) {
            r.state = RequestState::rejected;
            r.closed_reason = "rejected by " + d.approver + (d.comment.empty() ? "" : ": " + d.comment);
            r.closed_at_ms = d.signed_at_ms;
            ++stats.rejected;
        } else if (r.approvals() >= r.request.requirement.quorum) {
            r.state = RequestState::approved;
            r.closed_reason = "approved by " + std::to_string(r.approvals()) + " of " +
                              std::to_string(r.request.requirement.quorum) + " required";
            r.closed_at_ms = d.signed_at_ms;
            ++stats.approved;
        }
    }

    void apply_closed(ApprovalRecord& r, RequestState state, std::string reason, std::int64_t at) {
        r.state = state;
        r.closed_reason = std::move(reason);
        r.closed_at_ms = at;
        if (state == RequestState::expired) {
            ++stats.expired;
        }
    }

    // --- durable operations (caller holds the lock) ---------------------------------------

    std::error_code close(ApprovalRecord& r, RequestState state, std::string reason) {
        const std::int64_t now = clock();
        std::vector<std::byte> payload;
        detail::ByteWriter w(payload);
        w.u8(static_cast<std::uint8_t>(RecordType::closed));
        w.str(r.request.id);
        w.u8(static_cast<std::uint8_t>(state));
        w.str(reason);
        w.i64(now);
        if (std::error_code ec = append(payload)) {
            return ec;
        }
        apply_closed(r, state, std::move(reason), now);
        return {};
    }

    /// Closes a pending request whose time is up. True if it did.
    bool expire_if_due(ApprovalRecord& r) {
        if (r.state != RequestState::pending || clock() < r.request.expires_at_ms) {
            return false;
        }
        return !close(r, RequestState::expired, "no decision before expiry");
    }

    // --- recovery ------------------------------------------------------------------------

    std::error_code replay_record(std::span<const std::byte> payload) {
        detail::ByteReader r(payload);
        const auto type = static_cast<RecordType>(r.u8());
        switch (type) {
            case RecordType::opened: {
                ApprovalRequest q;
                q.id = r.str();
                r.raw(q.digest);
                if (!read_request_body(r, q) || !r.done() || records.count(q.id) != 0 || request_digest(q) != q.digest) {
                    return HitlErrc::log_corrupt;
                }
                apply_opened(std::move(q));
                return {};
            }
            case RecordType::decision: {
                SignedDecision d;
                ed25519::PublicKey key{};
                if (!read_decision(r, d)) {
                    return HitlErrc::log_corrupt;
                }
                r.raw(key);
                const auto it = records.find(d.request_id);
                if (!r.done() || it == records.end() || it->second.state != RequestState::pending ||
                    d.request_digest != it->second.request.digest || !ed25519::verify(key, decision_message(d), d.signature)) {
                    return HitlErrc::log_corrupt;  // a record nobody signed cannot have been accepted
                }
                apply_decision(it->second, d);
                return {};
            }
            case RecordType::closed: {
                const std::string id = r.str();
                const std::uint8_t state = r.u8();
                std::string reason = r.str();
                const std::int64_t at = r.i64();
                const auto it = records.find(id);
                if (!r.done() || it == records.end() || state > static_cast<std::uint8_t>(RequestState::consumed)) {
                    return HitlErrc::log_corrupt;
                }
                apply_closed(it->second, static_cast<RequestState>(state), std::move(reason), at);
                return {};
            }
            case RecordType::consumed: {
                const std::string id = r.str();
                std::string consumer = r.str();
                const std::int64_t at = r.i64();
                const auto it = records.find(id);
                if (!r.done() || it == records.end() || it->second.state != RequestState::approved) {
                    return HitlErrc::log_corrupt;
                }
                it->second.state = RequestState::consumed;
                it->second.consumer = std::move(consumer);
                it->second.closed_at_ms = at;
                ++stats.consumed;
                return {};
            }
        }
        return HitlErrc::log_corrupt;
    }

    std::error_code recover() {
        std::uint64_t size = 0;
        if (log->size(size)) {
            return HitlErrc::storage_failure;
        }
        std::vector<std::byte> all(static_cast<std::size_t>(size));
        std::size_t read = 0;
        if (size > 0 && (log->read_at(0, all, read) || read != all.size())) {
            return HitlErrc::storage_failure;
        }
        std::size_t pos = 0;
        while (pos < all.size()) {
            if (all.size() - pos < 8) {
                break;  // torn header: the crash happened mid-append
            }
            detail::ByteReader header{std::span(all).subspan(pos, 8)};
            const std::uint32_t length = header.u32();
            const std::uint32_t check = header.u32();
            if (check != ~length || length > kMaxRecord) {
                return HitlErrc::log_corrupt;
            }
            if (all.size() - pos - 8 < static_cast<std::size_t>(length) + 32) {
                break;  // torn record: the crash happened mid-append
            }
            const std::span<const std::byte> payload(all.data() + pos + 8, length);
            Digest stored{};
            std::copy_n(all.data() + pos + 8 + length, 32, stored.begin());
            const Digest expected = next_chain(chain, payload);
            if (stored != expected) {
                return HitlErrc::log_corrupt;
            }
            if (std::error_code ec = replay_record(payload)) {
                return ec;
            }
            chain = expected;
            ++stats.records_replayed;
            pos += 8 + length + 32;
        }
        if (pos != all.size() && log->truncate(pos)) {
            return HitlErrc::storage_failure;
        }
        offset = pos;
        return {};
    }
};

std::error_code ApprovalGate::open(storage::lsm::FileSystem* fs, const ApproverDirectory& directory, GatePolicy policy,
                                   GateClock clock, GateOptions options, std::unique_ptr<ApprovalGate>& out) {
    if (policy.validate() || !clock) {
        return HitlErrc::invalid_argument;
    }
    auto impl = std::make_unique<Impl>(directory, std::move(policy), std::move(clock), std::move(options));
    if (fs != nullptr) {
        if (fs->open(impl->options.log_name, true, impl->log)) {
            return HitlErrc::storage_failure;
        }
        if (std::error_code ec = impl->recover()) {
            return ec;
        }
    }
    out.reset(new ApprovalGate(std::move(impl)));
    return {};
}

ApprovalGate::ApprovalGate(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
ApprovalGate::~ApprovalGate() = default;

std::uint64_t ApprovalGate::add_listener(GateListener listener) {
    const std::lock_guard lock(impl_->mutex);
    const std::uint64_t id = impl_->next_listener++;
    impl_->listener_map.emplace(id, std::move(listener));
    return id;
}

void ApprovalGate::remove_listener(std::uint64_t id) {
    const std::lock_guard lock(impl_->mutex);
    impl_->listener_map.erase(id);
}

namespace {

/// Runs listeners outside the lock.
void notify(const std::vector<GateListener>& listeners, const std::optional<ApprovalRecord>& record) {
    if (!record) {
        return;
    }
    for (const GateListener& l : listeners) {
        l(*record);
    }
}

}  // namespace

std::error_code ApprovalGate::require(const ApprovalDraft& draft, Ticket& out) {
    out = Ticket{};
    if (draft.tenant.empty() || draft.requester.empty() || draft.action.empty() || draft.correlation.empty()) {
        return HitlErrc::invalid_argument;
    }
    std::optional<ApprovalRecord> changed;
    std::vector<GateListener> listeners;
    {
        const std::lock_guard lock(impl_->mutex);
        const GateRule* rule = match(impl_->policy, draft);
        out.payload_digest = payload_digest(draft.payload);
        if (rule == nullptr) {
            return {};  // Not gated.
        }
        out.required = true;
        const std::string id = request_id(draft, out.payload_digest);
        auto it = impl_->records.find(id);
        if (it == impl_->records.end()) {
            ApprovalRequest q;
            q.id = id;
            q.origin = draft.origin;
            q.tenant = draft.tenant;
            q.requester = draft.requester;
            q.action = draft.action;
            q.payload_digest = out.payload_digest;
            q.summary = draft.summary;
            q.attributes = draft.attributes;
            q.correlation = draft.correlation;
            q.risk = rule->risk;
            q.rule = rule->id;
            q.requirement = rule->requirement;
            q.created_at_ms = impl_->clock();
            q.expires_at_ms = q.created_at_ms + rule->ttl_ms;
            q.digest = request_digest(q);
            std::vector<std::byte> payload;
            detail::ByteWriter w(payload);
            w.u8(static_cast<std::uint8_t>(RecordType::opened));
            w.str(q.id);
            w.raw(q.digest);
            write_request_body(w, q);
            if (std::error_code ec = impl_->append(payload)) {
                return ec;
            }
            impl_->apply_opened(std::move(q));
            it = impl_->records.find(id);
            changed = it->second;
        } else if (impl_->expire_if_due(it->second)) {
            changed = it->second;
        }
        out.request_id = id;
        out.state = it->second.state;
        out.expires_at_ms = it->second.request.expires_at_ms;
        listeners = impl_->listeners();
    }
    notify(listeners, changed);
    return {};
}

std::error_code ApprovalGate::decide(const SignedDecision& decision, RequestState* state) {
    std::optional<ApprovalRecord> changed;
    std::vector<GateListener> listeners;
    std::error_code result;
    {
        const std::lock_guard lock(impl_->mutex);
        const auto it = impl_->records.find(decision.request_id);
        if (it == impl_->records.end()) {
            ++impl_->stats.refused_decisions;
            return HitlErrc::unknown_request;
        }
        ApprovalRecord& r = it->second;
        const auto refuse = [&](std::error_code ec) {
            ++impl_->stats.refused_decisions;
            if (state != nullptr) {
                *state = r.state;
            }
            return ec;
        };
        // Re-delivery of a decision already accepted: idempotent.
        if (std::find(r.decisions.begin(), r.decisions.end(), decision) != r.decisions.end()) {
            if (state != nullptr) {
                *state = r.state;
            }
            return {};
        }
        if (impl_->expire_if_due(r)) {
            changed = r;
            result = refuse(HitlErrc::request_expired);
        } else if (r.state != RequestState::pending) {
            return refuse(HitlErrc::request_closed);
        } else {
            const std::optional<Approver> approver = impl_->directory.find(decision.approver, decision.key_id);
            const std::int64_t now = impl_->clock();
            if (!approver) {
                return refuse(HitlErrc::unknown_approver);
            }
            if (std::error_code ec = authorize(r.request, *approver, decision, impl_->options.max_clock_skew_ms)) {
                return refuse(ec);
            }
            if (decision.signed_at_ms > now + impl_->options.max_clock_skew_ms) {
                return refuse(HitlErrc::signature_window);
            }
            if (std::any_of(r.decisions.begin(), r.decisions.end(),
                            [&](const SignedDecision& d) { return d.approver == decision.approver; })) {
                return refuse(HitlErrc::already_voted);
            }
            std::vector<std::byte> payload;
            detail::ByteWriter w(payload);
            w.u8(static_cast<std::uint8_t>(RecordType::decision));
            write_decision(w, decision);
            w.raw(approver->key);  // replay re-verifies against the key that was trusted then
            if (std::error_code ec = impl_->append(payload)) {
                return refuse(ec);
            }
            impl_->apply_decision(r, decision);
            changed = r;
        }
        if (state != nullptr) {
            *state = r.state;
        }
        listeners = impl_->listeners();
    }
    notify(listeners, changed);
    return result;
}

std::error_code ApprovalGate::cancel(std::string_view id, std::string_view reason) {
    std::optional<ApprovalRecord> changed;
    std::vector<GateListener> listeners;
    {
        const std::lock_guard lock(impl_->mutex);
        const auto it = impl_->records.find(id);
        if (it == impl_->records.end()) {
            return HitlErrc::unknown_request;
        }
        if (it->second.state != RequestState::pending) {
            return HitlErrc::request_closed;
        }
        if (std::error_code ec = impl_->close(it->second, RequestState::cancelled, std::string(reason))) {
            return ec;
        }
        changed = it->second;
        listeners = impl_->listeners();
    }
    notify(listeners, changed);
    return {};
}

std::error_code ApprovalGate::consume(std::string_view id, const Digest& payload, std::string_view consumer) {
    std::optional<ApprovalRecord> changed;
    std::vector<GateListener> listeners;
    {
        const std::lock_guard lock(impl_->mutex);
        const auto it = impl_->records.find(id);
        if (it == impl_->records.end()) {
            return HitlErrc::unknown_request;
        }
        ApprovalRecord& r = it->second;
        if (consumer.empty()) {
            return HitlErrc::invalid_argument;
        }
        if (payload != r.request.payload_digest) {
            return HitlErrc::digest_mismatch;
        }
        if (r.state == RequestState::consumed) {
            return r.consumer == consumer ? std::error_code{} : std::error_code(HitlErrc::already_consumed);
        }
        if (impl_->expire_if_due(r)) {
            return HitlErrc::request_expired;
        }
        if (r.state == RequestState::pending) {
            return HitlErrc::not_approved;
        }
        if (r.state != RequestState::approved) {
            return HitlErrc::request_closed;
        }
        if (impl_->clock() >= r.request.expires_at_ms) {
            return HitlErrc::request_expired;  // An approval is only good for the request's lifetime.
        }
        const std::int64_t now = impl_->clock();
        std::vector<std::byte> bytes;
        detail::ByteWriter w(bytes);
        w.u8(static_cast<std::uint8_t>(RecordType::consumed));
        w.str(r.request.id);
        w.str(consumer);
        w.i64(now);
        if (std::error_code ec = impl_->append(bytes)) {
            return ec;
        }
        r.state = RequestState::consumed;
        r.consumer = std::string(consumer);
        r.closed_at_ms = now;
        ++impl_->stats.consumed;
        changed = r;
        listeners = impl_->listeners();
    }
    notify(listeners, changed);
    return {};
}

std::size_t ApprovalGate::expire_due() {
    std::vector<ApprovalRecord> changed;
    std::vector<GateListener> listeners;
    {
        const std::lock_guard lock(impl_->mutex);
        for (const std::string& id : impl_->order) {
            ApprovalRecord& r = impl_->records.at(id);
            if (impl_->expire_if_due(r)) {
                changed.push_back(r);
            }
        }
        listeners = impl_->listeners();
    }
    for (const ApprovalRecord& r : changed) {
        notify(listeners, r);
    }
    return changed.size();
}

std::optional<ApprovalRecord> ApprovalGate::find(std::string_view id) const {
    const std::lock_guard lock(impl_->mutex);
    const auto it = impl_->records.find(id);
    return it == impl_->records.end() ? std::nullopt : std::optional<ApprovalRecord>(it->second);
}

std::vector<ApprovalRecord> ApprovalGate::pending(std::string_view tenant) const {
    const std::lock_guard lock(impl_->mutex);
    std::vector<ApprovalRecord> out;
    for (const std::string& id : impl_->order) {
        const ApprovalRecord& r = impl_->records.at(id);
        if (r.state == RequestState::pending && (tenant.empty() || r.request.tenant == tenant)) {
            out.push_back(r);
        }
    }
    return out;
}

std::error_code ApprovalGate::certificate(std::string_view id, ApprovalCertificate& out) const {
    const std::lock_guard lock(impl_->mutex);
    const auto it = impl_->records.find(id);
    if (it == impl_->records.end()) {
        return HitlErrc::unknown_request;
    }
    if (it->second.state != RequestState::approved && it->second.state != RequestState::consumed) {
        return HitlErrc::not_approved;
    }
    out.request = it->second.request;
    out.approvals.clear();
    for (const SignedDecision& d : it->second.decisions) {
        if (d.verdict == Verdict::approve) {
            out.approvals.push_back(d);
        }
    }
    return {};
}

Digest ApprovalGate::chain_head() const {
    const std::lock_guard lock(impl_->mutex);
    return impl_->chain;
}

GateStats ApprovalGate::stats() const {
    const std::lock_guard lock(impl_->mutex);
    return impl_->stats;
}

}  // namespace blackbox::hitl
