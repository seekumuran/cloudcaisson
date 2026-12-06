// End-to-end recovery time: SWIM failure detection over real CloudCaisson-RPC loopback connections
// drives the Orchestrator. A node is killed (its SwimServer stops: sockets close, nothing more
// is sent) and the clock runs until the orchestrator has committed a plan without it.

#include "blackbox/control/swim_server.hpp"
#include "blackbox/sched/orchestrator.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <map>
#include <memory>
#include <thread>

namespace blackbox::sched {
namespace {

using namespace std::chrono_literals;
constexpr std::uint64_t kGiB = 1ull << 30;

Workload work(std::string name, std::uint64_t millicores, std::uint64_t mem_gib, std::uint32_t replicas,
              contracts::FailoverStrategy failover = contracts::FailoverStrategy::restart, std::uint32_t standbys = 0) {
    Workload w;
    w.service = std::move(name);
    w.demand.cpu_millicores = millicores;
    w.demand.memory_bytes = mem_gib * kGiB;
    w.replicas = replicas;
    w.placement.replicas = replicas;
    w.failover = failover;
    w.standbys = standbys;
    return w;
}

TEST(FailoverRto, NodeFailureIsRescheduledInUnderOneSecond) {
    constexpr NodeId kNodes = 5;
    Orchestrator orchestrator;
    for (NodeId id = 1; id <= kNodes; ++id) {
        NodeSpec spec;
        spec.id = id;
        spec.capacity.cpu_millicores = 32'000;
        spec.capacity.memory_bytes = 128 * kGiB;
        orchestrator.add_node(spec);
    }
    orchestrator.deploy({
        work("postgres", 8000, 32, 1, contracts::FailoverStrategy::standby, 1),
        work("feature-store", 4000, 16, 2),
        work("gateway", 2000, 8, 3),
        work("cache", 2000, 16, 2),
        work("search", 6000, 24, 2, contracts::FailoverStrategy::standby, 1),
        work("workers", 3000, 8, 4),
    });
    ASSERT_TRUE(orchestrator.unplaced().empty());

    // Node 1 runs the orchestrator; its SWIM events feed it. Fast SWIM timing: 5 ms ticks
    // (Windows rounds timers up to ~15.6 ms), 4-tick periods, suspicion after 2 periods.
    std::map<NodeId, std::unique_ptr<control::SwimServer>> servers;
    for (NodeId id = 1; id <= kNodes; ++id) {
        control::SwimServerOptions options;
        options.swim.id = id;
        options.swim.protocol_period_ticks = 4;
        options.swim.ack_timeout_ticks = 1;
        options.swim.suspicion_multiplier = 2;
        options.swim.push_pull_periods = 5;
        options.swim.tombstone_ticks = 10'000;
        options.swim.seed = id * 31;
        options.tick = 5ms;
        options.telemetry_every_ticks = 0;
        if (id > 1) {
            options.seeds = {control::Member{1, servers.at(1)->address()}};
        }
        control::SwimEventHandler handler;
        if (id == 1) {
            handler = orchestrator.swim_handler();
        }
        std::unique_ptr<control::SwimServer> server;
        ASSERT_FALSE(control::SwimServer::start(options, nullptr, handler, server));
        servers[id] = std::move(server);
    }
    const auto all_alive = [&] {
        for (const auto& [id, server] : servers) {
            const auto members = server->members();
            if (std::count_if(members.begin(), members.end(), [](const control::MemberInfo& m) {
                    return m.state == control::MemberState::alive;
                }) != static_cast<long>(servers.size())) {
                return false;
            }
        }
        return true;
    };
    const auto deadline = std::chrono::steady_clock::now() + 15s;
    while (!all_alive() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(10ms);
    }
    ASSERT_TRUE(all_alive()) << "the SWIM cluster formed";
    std::this_thread::sleep_for(300ms);  // let the probe schedule settle

    int failures = 0;
    for (const NodeId victim : {NodeId{3}, NodeId{5}}) {
        // Make sure the victim actually hosts something.
        std::size_t hosted = 0;
        for (const auto& [key, at] : orchestrator.assignments()) {
            hosted += at == victim ? 1 : 0;
        }
        ASSERT_GT(hosted, 0u) << "node " << victim << " runs no workload";

        const auto killed_at = std::chrono::steady_clock::now();
        servers.at(victim)->stop();
        const auto give_up = killed_at + 10s;
        while (orchestrator.failovers().size() == static_cast<std::size_t>(failures) &&
               std::chrono::steady_clock::now() < give_up) {
            std::this_thread::sleep_for(1ms);
        }
        const auto records = orchestrator.failovers();
        ASSERT_EQ(records.size(), static_cast<std::size_t>(failures + 1)) << "node " << victim << " was not failed over";
        const FailoverRecord& record = records.back();
        ASSERT_EQ(record.node, victim) << "a live node was failed over";
        ++failures;

        const auto rto = std::chrono::duration_cast<std::chrono::milliseconds>(record.committed_at - killed_at);
        const auto decision = std::chrono::duration_cast<std::chrono::microseconds>(record.report.decision_time);
        RecordProperty("rto_ms_node_" + std::to_string(victim), static_cast<int>(rto.count()));
        RecordProperty("decision_us_node_" + std::to_string(victim), static_cast<int>(decision.count()));
        EXPECT_LT(rto, 1000ms) << "RTO for node " << victim;
        EXPECT_EQ(record.report.displaced, hosted);
        for (const auto& [key, at] : orchestrator.assignments()) {
            EXPECT_NE(at, victim) << key.service << " still on the dead node";
        }
        if (failures == 1) {
            EXPECT_EQ(record.report.lost, 0u) << "four survivors have room for everything";
            EXPECT_TRUE(orchestrator.unplaced().empty());
        } else {
            // Three survivors: 'workers' wants 4 replicas spread over distinct nodes, so exactly
            // one replica must stay unplaced — the hard constraint wins over availability.
            const auto unplaced = orchestrator.unplaced();
            ASSERT_EQ(unplaced.size(), 1u);
            EXPECT_EQ(unplaced[0].instance.service, "workers");
            EXPECT_EQ(unplaced[0].reason, "spreadReplicas");
        }
        const auto problems = orchestrator.violations();
        EXPECT_TRUE(problems.empty()) << problems.front();
    }
    EXPECT_EQ(orchestrator.health(1), NodeHealth::ready);
    EXPECT_EQ(orchestrator.health(2), NodeHealth::ready);
    EXPECT_EQ(orchestrator.health(4), NodeHealth::ready);
    for (auto& [id, server] : servers) {
        server->stop();
    }
}

}  // namespace
}  // namespace blackbox::sched
