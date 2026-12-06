#pragma once

// Policy enforcement for every RPC: a guarded dispatcher in front of CloudCaisson-RPC methods.
//
// Each request message is an RpcRequest envelope: the method name, the caller's credential
// token, an optional co-signer token (dual control) and the method's body. RpcGuard::dispatch
// runs, for every message and before any handler code:
//
//   1. decode the envelope                                     -> bad_request
//   2. look the method up (unregistered methods are refused)   -> unknown_method
//   3. verify the credential (and co-signer) at the guard clock -> unauthenticated
//   4. describe the resource from the body, server side: the tenant, amount and currency the
//      policy judges come from the payload the handler will act on, never from a claim the
//      caller makes alongside it                               -> bad_request
//   5. engine.authorize("rpc.call", "rpc/<method>")            -> denied (with the decision code)
//   6. the handler; an exception from it becomes handler_failed
//
// Every outcome is audited when the engine has an AuditLog: authorization decisions as they
// are made, and refusals before authorization (envelope, method, credential, describe) as
// invalid_request records. The response tells the caller which step refused it.
//
// attach() wires a guard into a bb-wire Connection (where the platform has a reactor): every
// message on every peer stream is dispatched and answered with reply() on success or
// reply_error() otherwise.

#include "blackbox/policy/credentials.hpp"
#include "blackbox/policy/policy.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace blackbox::wire {
class Connection;
}

namespace blackbox::finops {
class Collector;
class TransactionScope;
}

namespace blackbox::policy {

struct RpcRequest {
    std::string method;
    std::string credential;
    std::string approval;  ///< Co-signer's credential; empty for none.
    std::vector<std::byte> body;

    friend bool operator==(const RpcRequest&, const RpcRequest&) = default;
};

enum class RpcStatus : std::uint8_t {
    ok = 0,
    bad_request = 1,
    unknown_method = 2,
    unauthenticated = 3,
    denied = 4,
    handler_failed = 5,
};

[[nodiscard]] std::string_view to_string(RpcStatus status) noexcept;

struct RpcResponse {
    RpcStatus status{RpcStatus::ok};
    DecisionCode decision{DecisionCode::permit};  ///< Meaningful for `denied`.
    std::string message;
    std::vector<std::byte> body;

    friend bool operator==(const RpcResponse&, const RpcResponse&) = default;
};

/// Envelope encodings: magic, version, fields; decoding rejects truncation and trailing bytes.
[[nodiscard]] std::vector<std::byte> encode(const RpcRequest& request);
[[nodiscard]] std::optional<RpcRequest> decode_request(std::span<const std::byte> bytes);
[[nodiscard]] std::vector<std::byte> encode(const RpcResponse& response);
[[nodiscard]] std::optional<RpcResponse> decode_response(std::span<const std::byte> bytes);

/// What a handler sees: the verified caller, co-signer and the authorized resource.
struct RpcCall {
    const Principal& caller;
    const Principal* approver;
    const Resource& resource;
    std::span<const std::byte> body;
};

/// A handler's result: the response body, or an error message (sent as handler_failed).
using RpcResult = std::variant<std::vector<std::byte>, std::string>;
using RpcHandler = std::function<RpcResult(const RpcCall& call)>;

/// Fills in what the policy needs to know about one call (tenant, amount, currency, custom
/// attributes) from the verified caller and the body. type / id / sensitivity are preset by
/// the guard from the method. Returns false for a body it cannot interpret.
using ResourceDescriber = std::function<bool(const Principal& caller, std::span<const std::byte> body, Resource& out)>;

struct RpcMethod {
    std::string name;                          ///< "ledger.PostPayment"
    Sensitivity sensitivity{Sensitivity::internal};
    ResourceDescriber describe;                ///< Optional: none means no tenant, no amount.
    RpcHandler handler;
};

/// What RpcGuard reports about every call it answers (see RpcGuard::set_observer). Carries
/// the verified identities, never the bearer credentials themselves.
struct RpcAudit {
    std::string method;
    std::string caller;    ///< Verified subject; empty if authentication failed.
    std::string tenant;
    std::string approver;  ///< Verified co-signer, if any.
    RpcStatus status{RpcStatus::ok};
    DecisionCode decision{DecisionCode::permit};
    std::string message;
    std::span<const std::byte> body;  ///< The request body (valid during the callback).
    std::int64_t time_ms{0};
};

struct RpcGuardStats {
    std::uint64_t calls{0};
    std::uint64_t permitted{0};
    std::uint64_t bad_requests{0};
    std::uint64_t unknown_methods{0};
    std::uint64_t unauthenticated{0};
    std::uint64_t denied{0};
    std::uint64_t handler_failures{0};
};

class RpcGuard {
public:
    RpcGuard(const CredentialAuthority& authority, PolicyEngine& engine, std::function<std::int64_t()> clock = system_now_ms);

    /// Registers a method. False for an empty name, a missing handler or a duplicate.
    /// Register before serving: dispatch() may then run on any number of threads.
    bool add_method(RpcMethod method);

    /// Decodes, authenticates, authorizes and runs one request. Never throws.
    [[nodiscard]] std::vector<std::byte> dispatch(std::span<const std::byte> request);
    [[nodiscard]] RpcResponse handle(const RpcRequest& request);

    [[nodiscard]] RpcGuardStats stats() const;

    /// Called after every call, on the dispatching thread. Set before serving.
    void set_observer(std::function<void(const RpcAudit&)> observer) { observer_ = std::move(observer); }
    /// bb-finops: every dispatch() becomes an "rpc" transaction named after the method, with the
    /// verified caller's tenant and subject, request / reply bytes as net_rx / net_tx and the
    /// handler's CPU and I/O. Set before serving; null (the default) turns metering off.
    void set_finops(finops::Collector* collector) noexcept { finops_ = collector; }

private:
    [[nodiscard]] RpcResponse handle_call(const RpcRequest& request, RpcAudit& audit);
    void report(RpcAudit& audit, const RpcResponse& response) const;
    RpcResponse refuse(RpcStatus status, std::string message, const RpcRequest* request, const Principal* caller,
                       DecisionCode code);

    const CredentialAuthority& authority_;
    PolicyEngine& engine_;
    std::function<std::int64_t()> clock_;
    std::map<std::string, RpcMethod, std::less<>> methods_;
    mutable std::mutex stats_mutex_;
    RpcGuardStats stats_;
    std::function<void(const RpcAudit&)> observer_;
    finops::Collector* finops_{nullptr};

    [[nodiscard]] std::vector<std::byte> dispatch_in(std::span<const std::byte> bytes, finops::TransactionScope& tx);
};

/// Serves `guard` on every peer stream of `connection` (reactor platforms only); the
/// connection's handlers keep the guard alive.
void attach(const std::shared_ptr<RpcGuard>& guard, wire::Connection& connection);

}  // namespace blackbox::policy
