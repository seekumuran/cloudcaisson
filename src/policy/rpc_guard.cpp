#include "blackbox/policy/rpc_guard.hpp"

#include "blackbox/finops/meter.hpp"

#include "codec.hpp"

#include <exception>

namespace blackbox::policy {

std::string_view to_string(RpcStatus status) noexcept {
    switch (status) {
        case RpcStatus::ok: return "ok";
        case RpcStatus::bad_request: return "bad_request";
        case RpcStatus::unknown_method: return "unknown_method";
        case RpcStatus::unauthenticated: return "unauthenticated";
        case RpcStatus::denied: return "denied";
        case RpcStatus::handler_failed: return "handler_failed";
    }
    return "unknown";
}

namespace {

constexpr std::uint32_t kRequestMagic = 0x51525042;   // "BPRQ"
constexpr std::uint32_t kResponseMagic = 0x53525042;  // "BPRS"
constexpr std::uint8_t kEnvelopeVersion = 1;
constexpr std::size_t kMaxMethodBytes = 256;

}  // namespace

std::vector<std::byte> encode(const RpcRequest& request) {
    std::vector<std::byte> out;
    detail::ByteWriter w(out);
    w.u32(kRequestMagic);
    w.u8(kEnvelopeVersion);
    w.str(request.method);
    w.str(request.credential);
    w.str(request.approval);
    w.bytes(request.body);
    return out;
}

std::optional<RpcRequest> decode_request(std::span<const std::byte> bytes) {
    detail::ByteReader r(bytes);
    if (r.u32() != kRequestMagic || r.u8() != kEnvelopeVersion || !r.ok()) {
        return std::nullopt;
    }
    RpcRequest request;
    request.method = r.str();
    request.credential = r.str();
    request.approval = r.str();
    request.body = r.bytes();
    if (!r.done() || request.method.empty() || request.method.size() > kMaxMethodBytes) {
        return std::nullopt;
    }
    return request;
}

std::vector<std::byte> encode(const RpcResponse& response) {
    std::vector<std::byte> out;
    detail::ByteWriter w(out);
    w.u32(kResponseMagic);
    w.u8(kEnvelopeVersion);
    w.u8(static_cast<std::uint8_t>(response.status));
    w.u8(static_cast<std::uint8_t>(response.decision));
    w.str(response.message);
    w.bytes(response.body);
    return out;
}

std::optional<RpcResponse> decode_response(std::span<const std::byte> bytes) {
    detail::ByteReader r(bytes);
    if (r.u32() != kResponseMagic || r.u8() != kEnvelopeVersion || !r.ok()) {
        return std::nullopt;
    }
    RpcResponse response;
    const std::uint8_t status = r.u8();
    const std::uint8_t decision = r.u8();
    response.message = r.str();
    response.body = r.bytes();
    if (!r.done() || status > static_cast<std::uint8_t>(RpcStatus::handler_failed) ||
        decision > static_cast<std::uint8_t>(DecisionCode::invalid_request)) {
        return std::nullopt;
    }
    response.status = static_cast<RpcStatus>(status);
    response.decision = static_cast<DecisionCode>(decision);
    return response;
}

RpcGuard::RpcGuard(const CredentialAuthority& authority, PolicyEngine& engine, std::function<std::int64_t()> clock)
    : authority_(authority), engine_(engine), clock_(std::move(clock)) {}

bool RpcGuard::add_method(RpcMethod method) {
    if (method.name.empty() || method.name.size() > kMaxMethodBytes || !method.handler) {
        return false;
    }
    std::string name = method.name;
    return methods_.emplace(std::move(name), std::move(method)).second;
}

RpcGuardStats RpcGuard::stats() const {
    const std::lock_guard lock(stats_mutex_);
    return stats_;
}

RpcResponse RpcGuard::refuse(RpcStatus status, std::string message, const RpcRequest* request,
                             const Principal* caller, DecisionCode code) {
    {
        const std::lock_guard lock(stats_mutex_);
        switch (status) {
            case RpcStatus::bad_request: ++stats_.bad_requests; break;
            case RpcStatus::unknown_method: ++stats_.unknown_methods; break;
            case RpcStatus::unauthenticated: ++stats_.unauthenticated; break;
            case RpcStatus::denied: ++stats_.denied; break;
            case RpcStatus::handler_failed: ++stats_.handler_failures; break;
            case RpcStatus::ok: break;
        }
    }
    // Refusals before authorization never reached the engine: audit them here.
    if (status != RpcStatus::denied && status != RpcStatus::handler_failed && engine_.audit() != nullptr) {
        Resource resource;
        resource.type = "rpc";
        resource.id = request != nullptr ? request->method : std::string();
        Request audited;
        audited.subject = caller;
        audited.action = "rpc.call";
        audited.resource = &resource;
        audited.env.now_ms = clock_();
        audited.env.channel = "rpc";
        Decision decision;
        decision.code = DecisionCode::invalid_request;
        decision.reason = std::string(to_string(status)) + ": " + message;
        if (const auto policy = engine_.snapshot()) {
            decision.policy_version = policy->version();
        }
        engine_.audit()->append(audited, decision);
    }
    RpcResponse response;
    response.status = status;
    response.decision = code;
    response.message = std::move(message);
    return response;
}

void RpcGuard::report(RpcAudit& audit, const RpcResponse& response) const {
    if (!observer_) {
        return;
    }
    audit.status = response.status;
    audit.decision = response.decision;
    audit.message = response.message;
    audit.time_ms = clock_();
    try {
        observer_(audit);
    } catch (...) {
        // Auditing must not change the answer.
    }
}

RpcResponse RpcGuard::handle(const RpcRequest& request) {
    RpcAudit audit;
    audit.method = request.method;
    audit.body = request.body;
    RpcResponse response = handle_call(request, audit);
    report(audit, response);
    return response;
}

RpcResponse RpcGuard::handle_call(const RpcRequest& request, RpcAudit& audit) {
    {
        const std::lock_guard lock(stats_mutex_);
        ++stats_.calls;
    }
    const auto method = methods_.find(request.method);
    if (method == methods_.end()) {
        return refuse(RpcStatus::unknown_method, "no method '" + request.method + "'", &request, nullptr,
                      DecisionCode::invalid_request);
    }
    const std::int64_t now = clock_();
    CredentialResult<Principal> verified = authority_.verify(request.credential, now);
    if (const auto* error = std::get_if<std::error_code>(&verified)) {
        return refuse(RpcStatus::unauthenticated, "caller: " + error->message(), &request, nullptr,
                      DecisionCode::invalid_request);
    }
    const Principal caller = std::move(std::get<Principal>(verified));
    audit.caller = caller.subject;
    audit.tenant = caller.tenant;
    std::optional<Principal> approver;
    if (!request.approval.empty()) {
        CredentialResult<Principal> co_signer = authority_.verify(request.approval, now);
        if (const auto* error = std::get_if<std::error_code>(&co_signer)) {
            return refuse(RpcStatus::unauthenticated, "co-signer: " + error->message(), &request, &caller,
                          DecisionCode::invalid_request);
        }
        approver = std::move(std::get<Principal>(co_signer));
        audit.approver = approver->subject;
    }

    const RpcMethod& spec = method->second;
    Resource resource;
    resource.type = "rpc";
    resource.id = spec.name;
    resource.sensitivity = spec.sensitivity;
    if (spec.describe) {
        bool described = false;
        try {
            described = spec.describe(caller, request.body, resource);
        } catch (const std::exception&) {
            described = false;
        }
        // The describer may not rename the resource or lower its classification.
        if (!described || resource.type != "rpc" || resource.id != spec.name ||
            static_cast<std::uint8_t>(resource.sensitivity) < static_cast<std::uint8_t>(spec.sensitivity)) {
            return refuse(RpcStatus::bad_request, "request body is not valid for '" + spec.name + "'", &request,
                          &caller, DecisionCode::invalid_request);
        }
    }

    Request question;
    question.subject = &caller;
    question.action = "rpc.call";
    question.resource = &resource;
    question.env.now_ms = now;
    question.env.channel = "rpc";
    question.approver = approver ? &*approver : nullptr;
    const Decision decision = engine_.authorize(question);
    if (!decision.permitted()) {
        return refuse(RpcStatus::denied, decision.reason, &request, &caller, decision.code);
    }

    RpcResponse response;
    try {
        RpcResult result = spec.handler(RpcCall{caller, question.approver, resource, request.body});
        if (auto* error = std::get_if<std::string>(&result)) {
            return refuse(RpcStatus::handler_failed, std::move(*error), &request, &caller, DecisionCode::permit);
        }
        response.body = std::move(std::get<std::vector<std::byte>>(result));
    } catch (const std::exception& failure) {
        return refuse(RpcStatus::handler_failed, std::string("handler threw: ") + failure.what(), &request, &caller,
                      DecisionCode::permit);
    }
    {
        const std::lock_guard lock(stats_mutex_);
        ++stats_.permitted;
    }
    response.status = RpcStatus::ok;
    response.decision = DecisionCode::permit;
    return response;
}

std::vector<std::byte> RpcGuard::dispatch(std::span<const std::byte> bytes) {
    finops::TransactionScope tx(finops_, "rpc", "(malformed)");
    finops::charge(finops::Metric::net_rx_bytes, bytes.size(), finops_, "rpc");
    std::vector<std::byte> reply = dispatch_in(bytes, tx);
    finops::charge(finops::Metric::net_tx_bytes, reply.size(), finops_, "rpc");
    return reply;
}

std::vector<std::byte> RpcGuard::dispatch_in(std::span<const std::byte> bytes, finops::TransactionScope& tx) {
    try {
        const std::optional<RpcRequest> request = decode_request(bytes);
        if (!request) {
            tx.set_outcome("bad_request");
            {
                const std::lock_guard lock(stats_mutex_);
                ++stats_.calls;
            }
            RpcResponse refused = refuse(RpcStatus::bad_request, "malformed request envelope", nullptr, nullptr,
                                         DecisionCode::invalid_request);
            RpcAudit audit;
            audit.body = bytes;
            report(audit, refused);
            return encode(refused);
        }
        tx.set_name(request->method);
        RpcAudit audit;
        audit.method = request->method;
        audit.body = request->body;
        const RpcResponse response = handle_call(*request, audit);
        report(audit, response);
        tx.set_tenant(audit.tenant);
        tx.set_principal(audit.caller);
        tx.set_outcome(std::string(to_string(response.status)));
        return encode(response);
    } catch (const std::exception& failure) {
        // Allocation failure or similar: still answer, and still deny.
        RpcResponse response;
        response.status = RpcStatus::handler_failed;
        response.decision = DecisionCode::invalid_request;
        response.message = std::string("internal error: ") + failure.what();
        return encode(response);
    }
}

}  // namespace blackbox::policy
