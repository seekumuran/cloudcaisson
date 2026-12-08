// SwimServer over real CloudCaisson-RPC loopback connections, and the system telemetry sampler.

#include "blackbox/control/swim_server.hpp"
#include "blackbox/control/telemetry.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <map>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace blackbox::control {
namespace {

using namespace std::chrono_literals;

TEST(SystemTelemetry, ReportsThisMachine) {
    SystemTelemetrySampler sampler;
    Telemetry first;
    ASSERT_FALSE(sampler.sample(first));
    // Burn some CPU so the second (delta) sample has something to measure.
    const auto until = std::chrono::steady_clock::now() + 150ms;
    volatile std::uint64_t sink = 0;
    while (std::chrono::steady_clock::now() < until) {
        sink = sink + 1;
    }
    Telemetry t;
    ASSERT_FALSE(sampler.sample(t));
    EXPECT_LE(t.cpu_basis_points, 10'000u);
    EXPECT_GT(t.ram_total, 0u);
    EXPECT_GT(t.ram_used, 0u);
    EXPECT_LE(t.ram_used, t.ram_total);
    EXPECT_GT(t.sampled_at_ms, 0);
    if (t.vram_total > 0) {
        EXPECT_LE(t.vram_used, t.vram_total);
    }
    RecordProperty("cpu_basis_points", static_cast<int>(t.cpu_basis_points));
    RecordProperty("ram_total_mib", static_cast<int>(t.ram_total >> 20));
    RecordProperty("ram_used_mib", static_cast<int>(t.ram_used >> 20));
    RecordProperty("vram_total_mib", static_cast<int>(t.vram_total >> 20));
    RecordProperty("vram_used_mib", static_cast<int>(t.vram_used >> 20));
    RecordProperty("gpus", static_cast<int>(t.gpus));
    RecordProperty("vram_counter", sampler.vram_usage_available() ? 1 : 0);
}

class FixedSampler final : public TelemetrySampler {
public:
    explicit FixedSampler(std::uint32_t cpu) : cpu_(cpu) {}
    std::error_code sample(Telemetry& out) override {
        out.cpu_basis_points = cpu_;
        out.ram_total = 64ull << 30;
        out.ram_used = static_cast<std::uint64_t>(cpu_) << 20;
        out.vram_total = 24ull << 30;
        out.vram_used = 1ull << 30;
        out.gpus = 1;
        return {};
    }

private:
    std::uint32_t cpu_;
};

class SwimRpcCluster {
public:
    explicit SwimRpcCluster(std::size_t size) {
        for (NodeId id = 1; id <= size; ++id) {
            samplers_[id] = std::make_unique<FixedSampler>(static_cast<std::uint32_t>(id * 1000));
            SwimServerOptions options;
            options.swim.id = id;
            options.swim.protocol_period_ticks = 10;
            options.swim.ack_timeout_ticks = 3;
            options.swim.suspicion_multiplier = 3;
            options.swim.tombstone_ticks = 200;
            options.swim.push_pull_periods = 5;
            options.swim.seed = id;
            options.tick = 5ms;
            options.telemetry_every_ticks = 20;
            if (id > 1) {
                options.seeds = {Member{1, servers_.at(1)->address()}};
            }
            std::unique_ptr<SwimServer> server;
            EXPECT_FALSE(SwimServer::start(
                options, samplers_[id].get(),
                [this, id](const SwimEvent& e) {
                    const std::lock_guard lock(mutex_);
                    events_[id].push_back(e);
                },
                server));
            servers_[id] = std::move(server);
        }
    }

    ~SwimRpcCluster() {
        for (auto& [id, server] : servers_) {
            server->stop();
        }
    }

    template <typename Pred>
    bool wait(Pred pred, std::chrono::milliseconds timeout) {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (std::chrono::steady_clock::now() < deadline) {
            if (pred()) {
                return true;
            }
            std::this_thread::sleep_for(10ms);
        }
        return pred();
    }

    /// What `observer` currently believes about `subject`.
    std::optional<MemberInfo> view(NodeId observer, NodeId subject) {
        for (const MemberInfo& m : servers_.at(observer)->members()) {
            if (m.id == subject) {
                return m;
            }
        }
        return std::nullopt;
    }

    bool saw(NodeId observer, SwimEvent::Kind kind, NodeId subject) {
        const std::lock_guard lock(mutex_);
        for (const SwimEvent& e : events_[observer]) {
            if (e.kind == kind && e.id == subject) {
                return true;
            }
        }
        return false;
    }

    SwimServer& server(NodeId id) { return *servers_.at(id); }

private:
    std::map<NodeId, std::unique_ptr<FixedSampler>> samplers_;
    std::map<NodeId, std::unique_ptr<SwimServer>> servers_;
    std::mutex mutex_;
    std::map<NodeId, std::vector<SwimEvent>> events_;
};

TEST(SwimServer, GossipsTelemetryAndEvictsAKilledNodeOverRpc) {
    SwimRpcCluster cluster(4);
    // Everyone learns everyone (via the seed) and everyone's telemetry.
    ASSERT_TRUE(cluster.wait(
        [&] {
            for (NodeId a = 1; a <= 4; ++a) {
                for (NodeId b = 1; b <= 4; ++b) {
                    const auto v = cluster.view(a, b);
                    if (!v || v->state != MemberState::alive || v->telemetry.cpu_basis_points != b * 1000) {
                        return false;
                    }
                }
            }
            return true;
        },
        15s))
        << "membership and telemetry converged";
    EXPECT_EQ(cluster.view(2, 4)->telemetry.vram_total, 24ull << 30);
    EXPECT_GT(cluster.server(1).stats().messages_received, 0u);
    EXPECT_EQ(cluster.server(1).stats().malformed, 0u);

    // Kill node 3 abruptly: its connections just die.
    cluster.server(3).stop();
    ASSERT_TRUE(cluster.wait(
        [&] {
            for (const NodeId id : {NodeId{1}, NodeId{2}, NodeId{4}}) {
                if (!cluster.saw(id, SwimEvent::Kind::failed, 3)) {
                    return false;
                }
            }
            return true;
        },
        15s))
        << "every survivor declared node 3 dead";
    ASSERT_TRUE(cluster.wait(
        [&] {
            for (const NodeId id : {NodeId{1}, NodeId{2}, NodeId{4}}) {
                if (cluster.view(id, 3)) {
                    return false;
                }
            }
            return true;
        },
        15s))
        << "and evicted it";
    for (const NodeId id : {NodeId{1}, NodeId{2}, NodeId{4}}) {
        EXPECT_TRUE(cluster.saw(id, SwimEvent::Kind::suspected, 3) || cluster.saw(id, SwimEvent::Kind::failed, 3));
        EXPECT_TRUE(cluster.saw(id, SwimEvent::Kind::evicted, 3)) << id;
        for (const NodeId other : {NodeId{1}, NodeId{2}, NodeId{4}}) {
            EXPECT_FALSE(cluster.saw(id, SwimEvent::Kind::failed, other)) << id << " falsely failed " << other;
        }
    }
}

TEST(SwimServer, GracefulLeaveOverRpcIsNotAFailure) {
    SwimRpcCluster cluster(3);
    ASSERT_TRUE(cluster.wait(
        [&] {
            for (NodeId a = 1; a <= 3; ++a) {
                for (NodeId b = 1; b <= 3; ++b) {
                    const auto v = cluster.view(a, b);
                    if (!v || v->state != MemberState::alive) {
                        return false;
                    }
                }
            }
            return true;
        },
        15s));
    cluster.server(2).leave();
    ASSERT_TRUE(cluster.wait([&] { return cluster.saw(1, SwimEvent::Kind::left, 2) && cluster.saw(3, SwimEvent::Kind::left, 2); },
                             10s));
    cluster.server(2).stop();
    // Ticks are reactor timers, which Windows rounds up to its ~15.6 ms timer granularity, so
    // wait for the tombstone to expire rather than assuming a wall-clock duration.
    ASSERT_TRUE(cluster.wait(
        [&] { return cluster.saw(1, SwimEvent::Kind::evicted, 2) && cluster.saw(3, SwimEvent::Kind::evicted, 2); },
        20s));
    for (const NodeId id : {NodeId{1}, NodeId{3}}) {
        EXPECT_FALSE(cluster.saw(id, SwimEvent::Kind::failed, 2)) << id << " reported a graceful leave as a failure";
    }
}

}  // namespace
}  // namespace blackbox::control
