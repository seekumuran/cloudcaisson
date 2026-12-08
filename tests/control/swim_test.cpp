#include "blackbox/control/swim.hpp"
#include "blackbox/control/telemetry.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace blackbox::control {
namespace {

// ----------------------------------------------------------------------------------------------
// A deterministic SWIM network: one tick of latency per hop, optional loss, partitions,
// crashes and restarts. Every node's events are recorded with the tick they happened.
// ----------------------------------------------------------------------------------------------

class SwimCluster {
public:
    struct Logged {
        std::uint64_t tick;
        SwimEvent event;
    };

    explicit SwimCluster(std::uint64_t seed, SwimConfig base = {}) : rng_(seed), base_(base) {}

    double drop{0.0};

    void add(NodeId id, std::vector<NodeId> seeds) {
        Node& node = nodes_[id];
        node.config = base_;
        node.config.id = id;
        node.config.address = "n" + std::to_string(id);
        node.config.seed = rng_();
        node.seeds = std::move(seeds);
        node.up = true;
        ASSERT_FALSE(SwimNode::create(node.config, node.swim));
        std::vector<Member> members;
        for (const NodeId s : node.seeds) {
            if (s != id) {
                members.push_back(Member{s, "n" + std::to_string(s)});
            }
        }
        node.swim->join(members);
        collect(id);
    }

    void crash(NodeId id) {
        nodes_[id].up = false;
        nodes_[id].swim.reset();
        crashed_.insert(id);
    }
    void restart(NodeId id) {
        crashed_.erase(id);
        add(id, nodes_[id].seeds);
    }

    void partition(const std::vector<std::set<NodeId>>& groups) {
        group_.clear();
        for (std::size_t g = 0; g < groups.size(); ++g) {
            for (const NodeId id : groups[g]) {
                group_[id] = g;
            }
        }
    }
    void heal() { group_.clear(); }

    void round() {
        ++now_;
        for (auto& [id, node] : nodes_) {
            if (node.up) {
                node.swim->tick();
                collect(id);
            }
        }
        std::vector<SwimMessage> batch = std::exchange(in_flight_, {});
        std::shuffle(batch.begin(), batch.end(), rng_);
        for (const SwimMessage& m : batch) {
            const auto it = nodes_.find(m.to);
            if (it == nodes_.end() || !it->second.up || chance(drop) || !connected(m.from, m.to)) {
                continue;
            }
            ASSERT_EQ(m.to_address, "n" + std::to_string(m.to)) << "hosts route by to_address";
            const std::error_code ec = it->second.swim->step(m);
            ASSERT_FALSE(ec) << ec.message();
            collect(m.to);
        }
    }

    void run(int rounds) {
        for (int i = 0; i < rounds && !::testing::Test::HasFatalFailure(); ++i) {
            round();
        }
    }

    /// Runs until `done()` or `max_rounds`; returns rounds taken, or -1.
    template <typename Done>
    int run_until(Done done, int max_rounds) {
        for (int i = 0; i < max_rounds; ++i) {
            if (done()) {
                return i;
            }
            round();
        }
        return done() ? max_rounds : -1;
    }

    /// Whether every up node sees exactly the up nodes as alive (and nothing else live).
    [[nodiscard]] bool converged() const {
        std::set<NodeId> up;
        for (const auto& [id, node] : nodes_) {
            if (node.up) {
                up.insert(id);
            }
        }
        for (const auto& [id, node] : nodes_) {
            if (!node.up) {
                continue;
            }
            std::set<NodeId> alive;
            for (const MemberInfo& m : node.swim->members()) {
                if (m.state == MemberState::alive) {
                    alive.insert(m.id);
                } else if (m.state == MemberState::suspect) {
                    return false;
                }
            }
            if (alive != up) {
                return false;
            }
        }
        return true;
    }

    [[nodiscard]] std::optional<MemberInfo> view(NodeId observer, NodeId subject) const {
        return nodes_.at(observer).swim->member(subject);
    }
    SwimNode& swim(NodeId id) { return *nodes_.at(id).swim; }
    [[nodiscard]] const std::vector<Logged>& log(NodeId id) const { return nodes_.at(id).log; }
    [[nodiscard]] std::uint64_t now() const { return now_; }
    [[nodiscard]] std::vector<NodeId> up_nodes() const {
        std::vector<NodeId> out;
        for (const auto& [id, node] : nodes_) {
            if (node.up) {
                out.push_back(id);
            }
        }
        return out;
    }

    /// The first tick at which `observer` logged `kind` about `subject` at or after `since`.
    [[nodiscard]] std::optional<std::uint64_t> first(NodeId observer, SwimEvent::Kind kind, NodeId subject,
                                                     std::uint64_t since = 0) const {
        for (const Logged& l : log(observer)) {
            if (l.tick >= since && l.event.kind == kind && l.event.id == subject) {
                return l.tick;
            }
        }
        return std::nullopt;
    }

    /// Failure events about nodes that were up at the time (false positives).
    [[nodiscard]] std::size_t false_failures() const { return false_failures_; }

    void inject(const SwimMessage& m) { in_flight_.push_back(m); }

private:
    struct Node {
        SwimConfig config;
        std::unique_ptr<SwimNode> swim;
        std::vector<NodeId> seeds;
        bool up{false};
        std::vector<Logged> log;
    };

    bool chance(double p) { return p > 0 && std::uniform_real_distribution<double>(0, 1)(rng_) < p; }
    [[nodiscard]] bool connected(NodeId a, NodeId b) const {
        if (group_.empty()) {
            return true;
        }
        const auto ga = group_.find(a);
        const auto gb = group_.find(b);
        return ga != group_.end() && gb != group_.end() && ga->second == gb->second;
    }

    void collect(NodeId id) {
        Node& node = nodes_[id];
        for (SwimMessage& m : node.swim->take_messages()) {
            in_flight_.push_back(std::move(m));
        }
        for (const SwimEvent& e : node.swim->take_events()) {
            node.log.push_back(Logged{now_, e});
            if (e.kind == SwimEvent::Kind::failed && !crashed_.contains(e.id) && group_.empty()) {
                ++false_failures_;
            }
        }
    }

    std::mt19937_64 rng_;
    SwimConfig base_;
    std::map<NodeId, Node> nodes_;
    std::vector<SwimMessage> in_flight_;
    std::map<NodeId, std::size_t> group_;
    std::set<NodeId> crashed_;
    std::uint64_t now_{0};
    std::size_t false_failures_{0};
};

SwimConfig fast_config() {
    SwimConfig c;
    c.protocol_period_ticks = 10;
    c.ack_timeout_ticks = 3;
    c.suspicion_multiplier = 3;
    c.tombstone_ticks = 200;
    c.push_pull_periods = 8;
    c.seed_retry_periods = 10;
    return c;
}

std::vector<NodeId> ids(NodeId from, NodeId to) {
    std::vector<NodeId> out;
    for (NodeId id = from; id <= to; ++id) {
        out.push_back(id);
    }
    return out;
}

// ----------------------------------------------------------------------------------------------

TEST(Swim, CodecRoundTripsAndRejectsDamage) {
    SwimMessage m;
    m.type = SwimMessageType::ping_req;
    m.from = 3;
    m.to = 9;
    m.from_address = "127.0.0.1:4000";
    m.to_address = "127.0.0.1:4009";
    m.seq = 77;
    m.target = 5;
    m.target_address = "127.0.0.1:4005";
    m.updates = {MemberUpdate{5, "a", MemberState::suspect, 3}, MemberUpdate{6, "", MemberState::left, 9}};
    m.telemetry = {TelemetryUpdate{5, Telemetry{4, 4321, 1u << 30, 2u << 30, 5, 10, 1, -7}}};
    const auto bytes = encode_swim_message(m);
    SwimMessage back;
    ASSERT_FALSE(decode_swim_message(bytes, back));
    EXPECT_EQ(back, m);
    for (std::size_t len = 0; len < bytes.size(); ++len) {
        EXPECT_TRUE(decode_swim_message(std::span(bytes).first(len), back)) << len;
    }
    auto bad_cpu = m;
    bad_cpu.telemetry[0].telemetry.cpu_basis_points = 10'001;
    EXPECT_TRUE(decode_swim_message(encode_swim_message(bad_cpu), back)) << "CPU above 100%";
    auto bad_state = bytes;
    bad_state[0] = std::byte{2};
    EXPECT_TRUE(decode_swim_message(bad_state, back)) << "unknown version";
    std::unique_ptr<SwimNode> node;
    SwimConfig bad = fast_config();
    EXPECT_EQ(SwimNode::create(bad, node), ControlErrc::invalid_argument) << "id 0";
    bad.id = 1;
    bad.ack_timeout_ticks = bad.protocol_period_ticks;
    EXPECT_EQ(SwimNode::create(bad, node), ControlErrc::invalid_argument);
}

TEST(Swim, JoinsThroughASeedAndDetectsACrashWithinTheBound) {
    SwimCluster cluster(1, fast_config());
    for (const NodeId id : ids(1, 10)) {
        cluster.add(id, {1});
    }
    ASSERT_GE(cluster.run_until([&] { return cluster.converged(); }, 2000), 0) << "membership converged";

    cluster.crash(7);
    const std::uint64_t crashed_at = cluster.now();
    const int period = 10;
    const int suspicion = cluster.swim(1).suspicion_timeout_ticks();
    // Round-robin probing reaches the dead node within one pass of n periods at worst; then
    // suspicion, then O(log n) periods of gossip.
    const int bound = period * (10 + 2) + suspicion + period * 8;
    const int taken = cluster.run_until(
        [&] {
            for (const NodeId id : cluster.up_nodes()) {
                const auto v = cluster.view(id, 7);
                if (v && v->state != MemberState::dead) {
                    return false;
                }
            }
            return true;
        },
        bound);
    ASSERT_GE(taken, 0) << "every survivor declared node 7 dead within " << bound << " ticks";

    std::uint64_t first_suspected = UINT64_MAX;
    std::uint64_t last_failed = 0;
    for (const NodeId id : cluster.up_nodes()) {
        if (const auto t = cluster.first(id, SwimEvent::Kind::suspected, 7, crashed_at)) {
            first_suspected = std::min(first_suspected, *t);
        }
        const auto f = cluster.first(id, SwimEvent::Kind::failed, 7, crashed_at);
        ASSERT_TRUE(f) << id;
        last_failed = std::max(last_failed, *f);
    }
    RecordProperty("first_suspicion_ticks", static_cast<int>(first_suspected - crashed_at));
    RecordProperty("all_declared_dead_ticks", static_cast<int>(last_failed - crashed_at));
    EXPECT_LE(first_suspected - crashed_at, static_cast<std::uint64_t>(period * 10 + period));

    // Tombstones are evicted after tombstone_ticks.
    cluster.run(220);
    for (const NodeId id : cluster.up_nodes()) {
        EXPECT_FALSE(cluster.view(id, 7)) << "node " << id << " still lists the dead node";
        EXPECT_TRUE(cluster.first(id, SwimEvent::Kind::evicted, 7)) << id;
    }
    EXPECT_EQ(cluster.false_failures(), 0u);
}

TEST(Swim, NoFalsePositivesUnderMessageLoss) {
    // 5% of all messages are lost. Indirect probes route around most losses; the rare
    // suspicion that slips through is refuted (incarnation bump) long before it expires.
    SwimCluster cluster(2, fast_config());
    for (const NodeId id : ids(1, 10)) {
        cluster.add(id, {1, 2});
    }
    ASSERT_GE(cluster.run_until([&] { return cluster.converged(); }, 2000), 0);
    cluster.drop = 0.05;
    cluster.run(3000);
    EXPECT_EQ(cluster.false_failures(), 0u) << "a live node was declared dead";
    std::uint64_t indirect = 0;
    std::uint64_t probes = 0;
    for (const NodeId id : cluster.up_nodes()) {
        indirect += cluster.swim(id).stats().indirect_probes;
        probes += cluster.swim(id).stats().probes;
    }
    EXPECT_GT(indirect, 0u) << "losses were routed around";
    RecordProperty("probes", static_cast<int>(probes));
    RecordProperty("indirect_probes", static_cast<int>(indirect));
    cluster.drop = 0;
    EXPECT_GE(cluster.run_until([&] { return cluster.converged(); }, 1000), 0);
}

TEST(Swim, SuspectedNodeRefutesWithAHigherIncarnation) {
    SwimCluster cluster(3, fast_config());
    for (const NodeId id : ids(1, 5)) {
        cluster.add(id, {1});
    }
    ASSERT_GE(cluster.run_until([&] { return cluster.converged(); }, 2000), 0);
    // A false rumour: node 2 tells node 1 that node 4 is suspect.
    SwimMessage rumour;
    rumour.type = SwimMessageType::ping;
    rumour.from = 2;
    rumour.to = 1;
    rumour.from_address = "n2";
    rumour.to_address = "n1";
    rumour.seq = 999;
    rumour.updates = {MemberUpdate{4, "n4", MemberState::suspect, cluster.swim(4).incarnation()}};
    cluster.inject(rumour);
    cluster.round();
    cluster.round();
    EXPECT_EQ(cluster.view(1, 4)->state, MemberState::suspect);
    ASSERT_GE(cluster.run_until([&] { return cluster.converged(); }, 500), 0);
    EXPECT_GE(cluster.swim(4).incarnation(), 1u);
    EXPECT_EQ(cluster.swim(4).stats().refutations, 1u);
    EXPECT_TRUE(cluster.first(1, SwimEvent::Kind::recovered, 4));
    for (const NodeId id : cluster.up_nodes()) {
        EXPECT_EQ(cluster.view(id, 4)->incarnation, cluster.swim(4).incarnation()) << id;
    }
    EXPECT_EQ(cluster.false_failures(), 0u);
}

TEST(Swim, TelemetrySpreadsAndOnlyNewerVersionsWin) {
    SwimCluster cluster(4, fast_config());
    for (const NodeId id : ids(1, 8)) {
        cluster.add(id, {1});
    }
    ASSERT_GE(cluster.run_until([&] { return cluster.converged(); }, 2000), 0);
    Telemetry t;
    t.cpu_basis_points = 4200;
    t.ram_used = 6ull << 30;
    t.ram_total = 16ull << 30;
    t.vram_used = 3ull << 30;
    t.vram_total = 24ull << 30;
    t.gpus = 1;
    cluster.swim(3).set_telemetry(t);
    const auto everyone_sees = [&](std::uint32_t cpu) {
        for (const NodeId id : cluster.up_nodes()) {
            const auto v = cluster.view(id, 3);
            if (!v || v->telemetry.cpu_basis_points != cpu) {
                return false;
            }
        }
        return true;
    };
    const int spread = cluster.run_until([&] { return everyone_sees(4200); }, 200);
    ASSERT_GE(spread, 0);
    RecordProperty("telemetry_spread_ticks", spread);
    EXPECT_EQ(cluster.view(8, 3)->telemetry.vram_total, 24ull << 30);
    EXPECT_EQ(cluster.view(8, 3)->telemetry.version, 1u);

    t.cpu_basis_points = 9100;
    cluster.swim(3).set_telemetry(t);
    ASSERT_GE(cluster.run_until([&] { return everyone_sees(9100); }, 200), 0);

    // A stale copy (version 1) arriving late changes nothing.
    SwimMessage stale;
    stale.type = SwimMessageType::ping;
    stale.from = 2;
    stale.to = 5;
    stale.from_address = "n2";
    stale.to_address = "n5";
    Telemetry old = t;
    old.version = 1;
    old.cpu_basis_points = 4200;
    stale.telemetry = {TelemetryUpdate{3, old}};
    cluster.inject(stale);
    cluster.run(3);
    EXPECT_EQ(cluster.view(5, 3)->telemetry.cpu_basis_points, 9100u);
    EXPECT_EQ(cluster.view(5, 3)->telemetry.version, 2u);
}

TEST(Swim, GracefulLeaveIsNeverAFailure) {
    SwimCluster cluster(5, fast_config());
    for (const NodeId id : ids(1, 6)) {
        cluster.add(id, {1});
    }
    ASSERT_GE(cluster.run_until([&] { return cluster.converged(); }, 2000), 0);
    cluster.swim(5).leave();
    cluster.run(30);
    cluster.crash(5);  // the process exits after announcing
    cluster.run(300);
    for (const NodeId id : cluster.up_nodes()) {
        EXPECT_TRUE(cluster.first(id, SwimEvent::Kind::left, 5)) << id;
        EXPECT_FALSE(cluster.first(id, SwimEvent::Kind::failed, 5)) << id << " reported a failure";
        EXPECT_TRUE(cluster.first(id, SwimEvent::Kind::evicted, 5)) << id;
    }
}

TEST(Swim, PartitionedHalvesEvictEachOtherThenRemergeThroughSeeds) {
    SwimCluster cluster(6, fast_config());
    for (const NodeId id : ids(1, 6)) {
        cluster.add(id, {1, 4});  // one seed on each side of the coming split
    }
    ASSERT_GE(cluster.run_until([&] { return cluster.converged(); }, 2000), 0);
    cluster.partition({{1, 2, 3}, {4, 5, 6}});
    cluster.run(500);
    for (const NodeId id : {NodeId{1}, NodeId{2}, NodeId{3}}) {
        for (const NodeId other : {NodeId{4}, NodeId{5}, NodeId{6}}) {
            const auto v = cluster.view(id, other);
            EXPECT_TRUE(!v || v->state == MemberState::dead) << id << " still trusts " << other;
        }
    }
    cluster.heal();
    const int merged = cluster.run_until([&] { return cluster.converged(); }, 1500);
    ASSERT_GE(merged, 0) << "both halves found each other again";
    RecordProperty("remerge_ticks", merged);
}

TEST(Swim, RestartedNodeIsReadmitted) {
    SwimCluster cluster(7, fast_config());
    for (const NodeId id : ids(1, 5)) {
        cluster.add(id, {1});
    }
    ASSERT_GE(cluster.run_until([&] { return cluster.converged(); }, 2000), 0);
    cluster.crash(4);
    ASSERT_GE(cluster.run_until([&] { return cluster.view(1, 4) && cluster.view(1, 4)->state == MemberState::dead; }, 600), 0);
    const std::uint64_t dead_incarnation = cluster.view(1, 4)->incarnation;
    // Back with incarnation 0, while the tombstone still says dead: it must refute to return.
    cluster.restart(4);
    ASSERT_GE(cluster.run_until([&] { return cluster.converged(); }, 1000), 0);
    EXPECT_GT(cluster.swim(4).incarnation(), dead_incarnation);
    EXPECT_TRUE(cluster.first(2, SwimEvent::Kind::joined, 4, 1));
}

TEST(Swim, SixtyFourNodesDetectAFailureInLogarithmicGossip) {
    SwimConfig config = fast_config();
    config.tombstone_ticks = 2000;
    SwimCluster cluster(8, config);
    for (const NodeId id : ids(1, 64)) {
        cluster.add(id, {1, 2, 3});
    }
    ASSERT_GE(cluster.run_until([&] { return cluster.converged(); }, 4000), 0);
    cluster.crash(40);
    const std::uint64_t crashed_at = cluster.now();
    const int taken = cluster.run_until(
        [&] {
            for (const NodeId id : cluster.up_nodes()) {
                const auto v = cluster.view(id, 40);
                if (v && v->state != MemberState::dead) {
                    return false;
                }
            }
            return true;
        },
        3000);
    ASSERT_GE(taken, 0);
    std::uint64_t first = UINT64_MAX;
    for (const NodeId id : cluster.up_nodes()) {
        if (const auto t = cluster.first(id, SwimEvent::Kind::suspected, 40, crashed_at)) {
            first = std::min(first, *t);
        }
    }
    const std::uint64_t first_to_all = static_cast<std::uint64_t>(taken) - (first - crashed_at);
    RecordProperty("first_suspicion_ticks", static_cast<int>(first - crashed_at));
    RecordProperty("all_dead_ticks", taken);
    // After the first suspicion, the verdict reaches all 63 survivors in the suspicion timeout
    // plus a few periods of gossip — not 63 sequential probes.
    EXPECT_LE(first_to_all, static_cast<std::uint64_t>(cluster.swim(1).suspicion_timeout_ticks() + 10 * 10));
    EXPECT_EQ(cluster.false_failures(), 0u);
}

}  // namespace
}  // namespace blackbox::control
