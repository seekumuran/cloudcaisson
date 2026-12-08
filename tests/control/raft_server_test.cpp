// RaftServer over real CloudCaisson-RPC loopback connections, with WALs on MemoryFileSystems.
// Partitions are injected with RaftServer::block_peer (both directions). A monitor thread
// samples every node's status continuously and fails the test if two nodes ever claim
// leadership of the same term — split brain.

#include "blackbox/control/raft_server.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace blackbox::control {
namespace {

using namespace std::chrono_literals;
using storage::lsm::MemoryFileSystem;

std::vector<std::byte> bytes_of(const std::string& text) {
    std::vector<std::byte> out;
    for (const char c : text) {
        out.push_back(static_cast<std::byte>(c));
    }
    return out;
}

/// An append-only list of strings.
class ListMachine final : public StateMachine {
public:
    void apply(const LogEntry& entry) override {
        const std::lock_guard lock(mutex_);
        values_.emplace_back(reinterpret_cast<const char*>(entry.data.data()), entry.data.size());
    }
    std::vector<std::byte> snapshot() override {
        const std::lock_guard lock(mutex_);
        std::vector<std::byte> out;
        for (const std::string& v : values_) {
            const auto b = bytes_of(v);
            out.push_back(static_cast<std::byte>(b.size()));
            out.insert(out.end(), b.begin(), b.end());
        }
        return out;
    }
    void restore(std::span<const std::byte> image) override {
        const std::lock_guard lock(mutex_);
        values_.clear();
        for (std::size_t at = 0; at < image.size();) {
            const auto length = static_cast<std::size_t>(image[at++]);
            values_.emplace_back(reinterpret_cast<const char*>(image.data() + at), length);
            at += length;
        }
    }
    std::vector<std::string> values() const {
        const std::lock_guard lock(mutex_);
        return values_;
    }

private:
    mutable std::mutex mutex_;
    std::vector<std::string> values_;
};

class RpcCluster {
public:
    explicit RpcCluster(std::size_t size, Index snapshot_threshold = 1024) : threshold_(snapshot_threshold) {
        for (NodeId id = 1; id <= size; ++id) {
            founders_.push_back(id);
        }
        for (const NodeId id : founders_) {
            nodes_[id].fs = std::make_unique<MemoryFileSystem>();
            start(id, founders_);
        }
        exchange_addresses();
        monitor_ = std::thread([this] { monitor(); });
    }

    ~RpcCluster() {
        done_ = true;
        monitor_.join();
        for (auto& [id, node] : nodes_) {
            if (node.server) {
                node.server->stop();
            }
        }
    }

    /// Starts (or restarts, on its existing WAL) node `id` with `voters` as its bootstrap.
    void start(NodeId id, const std::vector<NodeId>& voters) {
        Node* slot = nullptr;
        {
            const std::lock_guard lock(servers_mutex_);  // the monitor iterates nodes_
            slot = &nodes_[id];
        }
        Node& node = *slot;
        if (!node.fs) {
            node.fs = std::make_unique<MemoryFileSystem>();
        }
        node.machine = std::make_unique<ListMachine>();
        RaftServerOptions options;
        options.raft.id = id;
        options.raft.voters = voters;
        options.raft.seed = id * 7 + 1;
        options.raft.election_ticks = 10;
        options.tick = 5ms;
        options.snapshot_threshold = threshold_;
        for (const auto& [peer, other] : nodes_) {
            if (peer != id && other.server) {
                options.peers.push_back(Member{peer, other.server->address()});
            }
        }
        std::unique_ptr<RaftServer> server;
        ASSERT_FALSE(RaftServer::start(options, *node.fs, *node.machine, server)) << "start " << id;
        const std::lock_guard lock(servers_mutex_);
        node.server = std::move(server);
    }

    void stop(NodeId id) {
        std::unique_ptr<RaftServer> server;
        {
            const std::lock_guard lock(servers_mutex_);
            server = std::move(nodes_[id].server);
        }
        server->stop();
    }

    /// Tells every node every other node's current address.
    void exchange_addresses() {
        for (auto& [id, node] : nodes_) {
            for (auto& [peer, other] : nodes_) {
                if (peer != id && node.server && other.server) {
                    node.server->set_peer_address(peer, other.server->address());
                }
            }
        }
    }

    /// Nodes in different groups cannot exchange messages.
    void partition(const std::vector<std::set<NodeId>>& groups) {
        for (std::size_t a = 0; a < groups.size(); ++a) {
            for (std::size_t b = 0; b < groups.size(); ++b) {
                if (a == b) {
                    continue;
                }
                for (const NodeId x : groups[a]) {
                    for (const NodeId y : groups[b]) {
                        server(x).block_peer(y, true);
                    }
                }
            }
        }
    }

    void heal() {
        for (auto& [id, node] : nodes_) {
            for (auto& [peer, other] : nodes_) {
                if (node.server) {
                    node.server->block_peer(peer, false);
                }
            }
        }
    }

    /// A leader among `among` (default: all) that has committed in its term, i.e. is serving.
    std::optional<NodeId> wait_for_leader(std::chrono::milliseconds timeout, const std::set<NodeId>& among = {},
                                          std::optional<NodeId> other_than = std::nullopt) {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (std::chrono::steady_clock::now() < deadline) {
            for (auto& [id, node] : nodes_) {
                if (!node.server || (!among.empty() && !among.contains(id)) || other_than == id) {
                    continue;
                }
                const RaftStatus st = node.server->status();
                if (st.role == Role::leader && st.commit >= st.last_index) {
                    return id;
                }
            }
            std::this_thread::sleep_for(5ms);
        }
        return std::nullopt;
    }

    /// Waits until every node in `ids` has applied `value` as its last value.
    bool wait_applied(const std::vector<NodeId>& ids, const std::string& value, std::chrono::milliseconds timeout) {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (std::chrono::steady_clock::now() < deadline) {
            const bool all = std::all_of(ids.begin(), ids.end(), [&](NodeId id) {
                const auto values = machine(id).values();
                return std::find(values.begin(), values.end(), value) != values.end();
            });
            if (all) {
                return true;
            }
            std::this_thread::sleep_for(5ms);
        }
        return false;
    }

    std::error_code propose(NodeId id, const std::string& value, std::chrono::milliseconds timeout = 3s) {
        return server(id).propose(bytes_of(value), timeout);
    }

    RaftServer& server(NodeId id) { return *nodes_.at(id).server; }
    ListMachine& machine(NodeId id) { return *nodes_.at(id).machine; }
    std::vector<Member> members(const std::vector<NodeId>& ids) {
        std::vector<Member> out;
        for (const NodeId id : ids) {
            out.push_back(Member{id, server(id).address()});
        }
        return out;
    }
    [[nodiscard]] std::string violation() const {
        const std::lock_guard lock(violation_mutex_);
        return violation_;
    }
    [[nodiscard]] std::size_t terms_observed() const {
        const std::lock_guard lock(violation_mutex_);
        return leader_of_term_.size();
    }

private:
    struct Node {
        std::unique_ptr<MemoryFileSystem> fs;
        std::unique_ptr<ListMachine> machine;
        std::unique_ptr<RaftServer> server;
    };

    void monitor() {
        while (!done_) {
            std::vector<std::pair<NodeId, RaftStatus>> statuses;
            {
                const std::lock_guard lock(servers_mutex_);
                for (auto& [id, node] : nodes_) {
                    if (node.server) {
                        statuses.emplace_back(id, node.server->status());
                    }
                }
            }
            const std::lock_guard lock(violation_mutex_);
            for (const auto& [id, st] : statuses) {
                if (st.role != Role::leader) {
                    continue;
                }
                const auto [it, inserted] = leader_of_term_.try_emplace(st.term, id);
                if (it->second != id && violation_.empty()) {
                    violation_ = "split brain: nodes " + std::to_string(it->second) + " and " + std::to_string(id) +
                                 " both led term " + std::to_string(st.term);
                }
            }
            std::this_thread::sleep_for(1ms);
        }
    }

    Index threshold_;
    std::vector<NodeId> founders_;
    std::map<NodeId, Node> nodes_;
    std::mutex servers_mutex_;
    std::thread monitor_;
    std::atomic<bool> done_{false};
    mutable std::mutex violation_mutex_;
    std::map<Term, NodeId> leader_of_term_;
    std::string violation_;
};

TEST(RaftServer, ReplicatesOverBlackboxRpc) {
    RpcCluster cluster(3);
    const auto leader = cluster.wait_for_leader(10s);
    ASSERT_TRUE(leader);
    for (int i = 0; i < 30; ++i) {
        ASSERT_FALSE(cluster.propose(*leader, "v" + std::to_string(i))) << i;
    }
    ASSERT_TRUE(cluster.wait_applied({1, 2, 3}, "v29", 10s));
    for (const NodeId id : {NodeId{1}, NodeId{2}, NodeId{3}}) {
        EXPECT_EQ(cluster.machine(id).values().size(), 30u) << id;
        const RaftServerStats stats = cluster.server(id).stats();
        EXPECT_GT(stats.messages_sent, 0u);
        EXPECT_GT(stats.wal.syncs, 0u);
        EXPECT_EQ(stats.malformed, 0u);
    }
    const NodeId follower = *leader == 1 ? 2 : 1;
    EXPECT_EQ(cluster.propose(follower, "nope", 1s), ControlErrc::not_leader);
    EXPECT_EQ(cluster.violation(), "");
}

TEST(RaftServer, MinorityLeaderCannotCommitAndMajorityTakesOver) {
    // Five nodes split 2 | 3 with the leader on the minority side. The old leader may keep its
    // title for up to one election timeout (check-quorum then demotes it), but it can never
    // commit: the write it accepts must never be applied anywhere, while the majority elects a
    // new leader and commits. After healing, all nodes converge on the majority's history.
    RpcCluster cluster(5);
    const auto old_leader = cluster.wait_for_leader(10s);
    ASSERT_TRUE(old_leader);
    ASSERT_FALSE(cluster.propose(*old_leader, "before-split"));
    const NodeId buddy = *old_leader == 1 ? 2 : 1;
    std::set<NodeId> minority = {*old_leader, buddy};
    std::set<NodeId> majority;
    for (NodeId id = 1; id <= 5; ++id) {
        if (!minority.contains(id)) {
            majority.insert(id);
        }
    }
    cluster.partition({minority, majority});

    const std::error_code lost = cluster.propose(*old_leader, "minority-write", 800ms);
    EXPECT_TRUE(lost) << "a minority leader must not commit";

    const auto new_leader = cluster.wait_for_leader(10s, majority);
    ASSERT_TRUE(new_leader);
    ASSERT_FALSE(cluster.propose(*new_leader, "majority-write"));
    EXPECT_GT(cluster.server(*new_leader).status().term, 1u);

    // Check-quorum: the isolated leader stops claiming leadership on its own.
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (cluster.server(*old_leader).status().role == Role::leader && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(5ms);
    }
    EXPECT_NE(cluster.server(*old_leader).status().role, Role::leader);
    EXPECT_EQ(cluster.propose(*old_leader, "still-isolated", 500ms), ControlErrc::not_leader);

    cluster.heal();
    ASSERT_TRUE(cluster.wait_for_leader(10s));
    ASSERT_TRUE(cluster.wait_applied({1, 2, 3, 4, 5}, "majority-write", 10s));
    std::this_thread::sleep_for(200ms);
    const auto reference = cluster.machine(*new_leader).values();
    for (NodeId id = 1; id <= 5; ++id) {
        const auto values = cluster.machine(id).values();
        EXPECT_EQ(std::count(values.begin(), values.end(), "minority-write"), 0) << "node " << id;
        EXPECT_EQ(std::vector<std::string>(values.begin(), values.begin() + static_cast<std::ptrdiff_t>(
                                                                              std::min(values.size(), reference.size()))),
                  std::vector<std::string>(reference.begin(),
                                           reference.begin() + static_cast<std::ptrdiff_t>(
                                                                   std::min(values.size(), reference.size()))))
            << "node " << id << " diverged";
    }
    EXPECT_EQ(cluster.violation(), "");
}

TEST(RaftServer, NoPartitionShapeProducesTwoLeadersInOneTerm) {
    // Repeatedly re-partition a 5-node cluster into random shapes (including 2|2|1 with no
    // majority anywhere) while writes are attempted everywhere. Only a side holding a majority
    // may commit, and the monitor must never see two leaders in one term.
    RpcCluster cluster(5);
    ASSERT_TRUE(cluster.wait_for_leader(10s));
    std::mt19937_64 rng(2024);
    int committed = 0;
    int refused = 0;
    for (int round = 0; round < 10; ++round) {
        std::vector<std::set<NodeId>> groups(1 + rng() % 3);
        for (NodeId id = 1; id <= 5; ++id) {
            groups[rng() % groups.size()].insert(id);
        }
        cluster.heal();
        cluster.partition(groups);
        std::this_thread::sleep_for(300ms);
        for (NodeId id = 1; id <= 5; ++id) {
            const std::error_code ec = cluster.propose(id, "r" + std::to_string(round) + "-n" + std::to_string(id), 300ms);
            if (!ec) {
                ++committed;
                const auto group = std::find_if(groups.begin(), groups.end(), [&](const auto& g) { return g.contains(id); });
                EXPECT_GE(group->size(), 3u) << "node " << id << " committed without a majority in round " << round;
            } else {
                ++refused;
            }
        }
        ASSERT_EQ(cluster.violation(), "") << "round " << round;
    }
    cluster.heal();
    ASSERT_TRUE(cluster.wait_for_leader(10s));
    EXPECT_GT(committed, 0);
    EXPECT_GT(refused, 0);
    EXPECT_GT(cluster.terms_observed(), 2u) << "leadership really moved";
    EXPECT_EQ(cluster.violation(), "");
}

TEST(RaftServer, WholeClusterRestartsFromItsWals) {
    RpcCluster cluster(3, /*snapshot_threshold=*/16);
    const auto leader = cluster.wait_for_leader(10s);
    ASSERT_TRUE(leader);
    for (int i = 0; i < 40; ++i) {
        ASSERT_FALSE(cluster.propose(*leader, "w" + std::to_string(i)));
    }
    ASSERT_TRUE(cluster.wait_applied({1, 2, 3}, "w39", 10s));
    EXPECT_GT(cluster.server(*leader).stats().snapshots_taken, 0u);
    for (const NodeId id : {NodeId{1}, NodeId{2}, NodeId{3}}) {
        cluster.stop(id);
    }
    for (const NodeId id : {NodeId{1}, NodeId{2}, NodeId{3}}) {
        cluster.start(id, {1, 2, 3});  // new ports, same WALs
    }
    cluster.exchange_addresses();
    for (const NodeId id : {NodeId{1}, NodeId{2}, NodeId{3}}) {
        const auto values = cluster.machine(id).values();
        ASSERT_FALSE(values.empty()) << "node " << id << " restored nothing";
    }
    const auto again = cluster.wait_for_leader(10s);
    ASSERT_TRUE(again);
    ASSERT_FALSE(cluster.propose(*again, "after-restart"));
    ASSERT_TRUE(cluster.wait_applied({1, 2, 3}, "after-restart", 10s));
    for (const NodeId id : {NodeId{1}, NodeId{2}, NodeId{3}}) {
        const auto values = cluster.machine(id).values();
        ASSERT_EQ(values.size(), 41u) << id;
        EXPECT_EQ(values.front(), "w0");
        EXPECT_EQ(values[39], "w39");
    }
    EXPECT_EQ(cluster.violation(), "");
}

TEST(RaftServer, MembershipChangesOverRpc) {
    RpcCluster cluster(3);
    const auto leader = cluster.wait_for_leader(10s);
    ASSERT_TRUE(leader);
    ASSERT_FALSE(cluster.propose(*leader, "three"));

    // A fourth node joins: it starts passive (bootstrap = the founders, not itself) and
    // becomes a voter once the leader's config entry reaches it.
    cluster.start(4, {1, 2, 3});
    cluster.exchange_addresses();
    EXPECT_EQ(cluster.server(4).status().term, 0u);
    ASSERT_FALSE(cluster.server(*leader).change_membership(cluster.members({1, 2, 3, 4}), 5s));
    ASSERT_TRUE(cluster.wait_applied({4}, "three", 10s)) << "the joiner caught up";
    ASSERT_FALSE(cluster.propose(*leader, "four"));
    ASSERT_TRUE(cluster.wait_applied({1, 2, 3, 4}, "four", 10s));
    EXPECT_EQ(cluster.server(4).status().members.size(), 4u);

    // Remove the leader itself: it steps down after the change commits, the rest elect a new
    // leader, and the removed node receives nothing afterwards.
    std::vector<NodeId> rest;
    for (NodeId id = 1; id <= 4; ++id) {
        if (id != *leader) {
            rest.push_back(id);
        }
    }
    ASSERT_FALSE(cluster.server(*leader).change_membership(cluster.members(rest), 5s));
    const auto next = cluster.wait_for_leader(10s, std::set<NodeId>(rest.begin(), rest.end()));
    ASSERT_TRUE(next);
    ASSERT_FALSE(cluster.propose(*next, "without-" + std::to_string(*leader)));
    ASSERT_TRUE(cluster.wait_applied(rest, "without-" + std::to_string(*leader), 10s));
    EXPECT_NE(cluster.server(*leader).status().role, Role::leader);
    const auto removed_values = cluster.machine(*leader).values();
    EXPECT_EQ(std::count(removed_values.begin(), removed_values.end(), "without-" + std::to_string(*leader)), 0);
    EXPECT_EQ(cluster.violation(), "");
}

}  // namespace
}  // namespace blackbox::control
