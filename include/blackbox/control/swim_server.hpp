#pragma once

// SwimServer: a SwimNode hosted on CloudCaisson-RPC (bb-wire), with periodic telemetry sampling.
//
// One bb-wire Reactor thread owns the SwimNode, the telemetry sampler and every connection;
// ticks are reactor timers. Each SWIM message is one stream message on a per-peer outbound
// connection (swim.hpp's codec); peers are found through the addresses the protocol itself
// carries (every message names its sender's address, and every gossiped member its own), so
// only seeds need configuring. Messages that cannot be delivered are dropped — to SWIM, an
// unreachable node looks exactly like a dead one, which is the point.
//
// Every telemetry_every_ticks ticks the sampler is read and the result gossiped.
// Membership events are delivered to the handler on the reactor thread.

#include "blackbox/control/swim.hpp"
#include "blackbox/control/telemetry.hpp"

#include <chrono>
#include <functional>
#include <memory>
#include <string>
#include <system_error>
#include <vector>

namespace blackbox::control {

struct SwimServerOptions {
    /// `id` and timing; `address` is filled in with the bound listen address.
    SwimConfig swim;
    std::string listen{"127.0.0.1:0"};
    std::vector<Member> seeds;
    std::chrono::milliseconds tick{10};
    int telemetry_every_ticks{50};
    std::chrono::milliseconds reconnect_backoff{100};
};

struct SwimServerStats {
    SwimStats swim;
    std::uint64_t messages_sent{0};
    std::uint64_t messages_received{0};
    std::uint64_t messages_dropped{0};
    std::uint64_t malformed{0};
    std::uint64_t telemetry_samples{0};
};

using SwimEventHandler = std::function<void(const SwimEvent&)>;

class SwimServer {
public:
    /// `sampler` may be null (no telemetry); if not, it must outlive the server.
    static std::error_code start(const SwimServerOptions& options, TelemetrySampler* sampler,
                                 SwimEventHandler on_event, std::unique_ptr<SwimServer>& out);
    ~SwimServer();
    SwimServer(const SwimServer&) = delete;
    SwimServer& operator=(const SwimServer&) = delete;

    /// Stops abruptly (to the cluster this looks like a crash). Idempotent.
    void stop();
    /// Announces a graceful departure; keep the server running a few periods afterwards.
    void leave();
    /// Adds seeds and contacts them now.
    void join(std::vector<Member> seeds);

    [[nodiscard]] std::string address() const;
    [[nodiscard]] NodeId id() const;
    /// The membership table as of the last processed event (thread-safe copy).
    [[nodiscard]] std::vector<MemberInfo> members() const;
    [[nodiscard]] SwimServerStats stats() const;

    class Impl;

private:
    explicit SwimServer(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

}  // namespace blackbox::control
