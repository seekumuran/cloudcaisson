#include "blackbox/control/raft.hpp"

#include "raft_sim.hpp"

#include <gtest/gtest.h>

#include <set>
#include <string>
#include <utility>

namespace blackbox::control {
namespace {

using testing::bytes_of;
using testing::Cluster;

RaftConfig config_for(NodeId id, std::vector<NodeId> voters = {1, 2, 3}, std::uint64_t seed = 7) {
    RaftConfig config;
    config.id = id;
    config.voters = std::move(voters);
    config.seed = seed;
    return config;
}

LogEntry entry(Index index, Term term, const std::string& data = "") {
    return LogEntry{term, index, EntryType::normal, bytes_of(data)};
}

std::unique_ptr<RaftNode> restarted(NodeId id, PersistentState state, std::vector<NodeId> voters = {1, 2, 3}) {
    std::unique_ptr<RaftNode> node;
    EXPECT_FALSE(RaftNode::restart(config_for(id, std::move(voters)), state, node));
    return node;
}

Message msg(MessageType type, NodeId from, NodeId to, Term term) {
    Message m;
    m.type = type;
    m.from = from;
    m.to = to;
    m.term = term;
    return m;
}

std::vector<Message> messages_of(RaftNode& node) { return node.take_ready().messages; }

// ----------------------------------------------------------------------------------------------
// Configuration and single-node behaviour
// ----------------------------------------------------------------------------------------------

TEST(Raft, RejectsBadConfigurationAndRestartState) {
    std::unique_ptr<RaftNode> node;
    for (RaftConfig bad : {config_for(0), config_for(1, {1, 1, 2}), config_for(1, {}), config_for(1, {0, 1})}) {
        EXPECT_EQ(RaftNode::create(bad, node), ControlErrc::invalid_argument);
    }
    RaftConfig ticks = config_for(1);
    ticks.heartbeat_ticks = ticks.election_ticks;
    EXPECT_EQ(RaftNode::create(ticks, node), ControlErrc::invalid_argument);

    const auto bad_state = [&](PersistentState state) { return RaftNode::restart(config_for(1), state, node); };
    EXPECT_EQ(bad_state({HardState{2, kNoNode, 0}, std::nullopt, {entry(2, 1)}}), ControlErrc::invalid_state);  // gap
    EXPECT_EQ(bad_state({HardState{1, kNoNode, 3}, std::nullopt, {entry(1, 1)}}), ControlErrc::invalid_state);  // commit
    EXPECT_EQ(bad_state({HardState{1, kNoNode, 0}, std::nullopt, {entry(1, 2)}}), ControlErrc::invalid_state);  // term
}

TEST(Raft, SingleNodeElectsItselfAndCommitsOnPropose) {
    std::unique_ptr<RaftNode> node;
    ASSERT_FALSE(RaftNode::create(config_for(1, {1}), node));
    EXPECT_EQ(node->propose(bytes_of("x")), ControlErrc::not_leader);
    int ticks = 0;
    while (node->role() != Role::leader && ticks < 100) {
        node->tick();
        ++ticks;
    }
    ASSERT_EQ(node->role(), Role::leader);
    EXPECT_GE(ticks, 10);
    EXPECT_LT(ticks, 20);
    Ready first = node->take_ready();
    ASSERT_TRUE(first.hard_state);
    EXPECT_EQ(first.hard_state->term, 1u);
    EXPECT_EQ(first.hard_state->voted_for, 1u);
    ASSERT_EQ(first.committed_entries.size(), 1u);
    EXPECT_EQ(first.committed_entries[0].type, EntryType::noop);

    Index index = 0;
    ASSERT_FALSE(node->propose(bytes_of("hello"), &index));
    EXPECT_EQ(index, 2u);
    Ready ready = node->take_ready();
    ASSERT_EQ(ready.entries.size(), 1u);
    ASSERT_EQ(ready.committed_entries.size(), 1u);
    EXPECT_EQ(ready.committed_entries[0].data, bytes_of("hello"));
    EXPECT_EQ(ready.hard_state->commit, 2u);
    EXPECT_FALSE(node->has_ready());
}

TEST(Raft, ElectionTimeoutsAreRandomizedWithinOneToTwoBaseTimeouts) {
    std::set<int> seen;
    for (std::uint64_t seed = 1; seed <= 40; ++seed) {
        std::unique_ptr<RaftNode> node;
        ASSERT_FALSE(RaftNode::create(config_for(1, {1, 2, 3}, seed), node));
        for (int round = 0; round < 5; ++round) {
            const int timeout = node->status().election_timeout;
            EXPECT_GE(timeout, 10);
            EXPECT_LT(timeout, 20);
            seen.insert(timeout);
            node->campaign();  // each new term draws a fresh timeout
        }
    }
    EXPECT_GE(seen.size(), 8u) << "timeouts must actually vary";
}

// ----------------------------------------------------------------------------------------------
// Elections
// ----------------------------------------------------------------------------------------------

TEST(Raft, VotesOncePerTermAndPersistsTheVoteBeforeAnswering) {
    auto node = restarted(1, {});
    Message request = msg(MessageType::request_vote, 2, 1, 1);
    ASSERT_FALSE(node->step(request));
    Ready ready = node->take_ready();
    ASSERT_TRUE(ready.hard_state);
    EXPECT_EQ(ready.hard_state->voted_for, 2u) << "the vote is in the same Ready, persisted before sending";
    ASSERT_EQ(ready.messages.size(), 1u);
    EXPECT_TRUE(ready.messages[0].vote_granted);

    ASSERT_FALSE(node->step(msg(MessageType::request_vote, 3, 1, 1)));
    auto replies = messages_of(*node);
    ASSERT_EQ(replies.size(), 1u);
    EXPECT_FALSE(replies[0].vote_granted) << "one vote per term";
    ASSERT_FALSE(node->step(request));
    replies = messages_of(*node);
    EXPECT_TRUE(replies[0].vote_granted) << "a retransmitted request from the same candidate is re-granted";
}

TEST(Raft, RefusesCandidatesWithLessUpToDateLogs) {
    // Node 1 holds [1:t1, 2:t2]. Candidates with a lower last term, or an equal term and a
    // shorter log, are refused (§5.4.1).
    auto node = restarted(1, {HardState{2, kNoNode, 0}, std::nullopt, {entry(1, 1), entry(2, 2)}});
    Message stale = msg(MessageType::request_vote, 2, 1, 3);
    stale.last_log_index = 5;
    stale.last_log_term = 1;
    ASSERT_FALSE(node->step(stale));
    EXPECT_FALSE(messages_of(*node)[0].vote_granted);
    Message shorter = msg(MessageType::request_vote, 3, 1, 4);
    shorter.last_log_index = 1;
    shorter.last_log_term = 2;
    ASSERT_FALSE(node->step(shorter));
    EXPECT_FALSE(messages_of(*node)[0].vote_granted);
    Message good = msg(MessageType::request_vote, 3, 1, 5);
    good.last_log_index = 2;
    good.last_log_term = 2;
    ASSERT_FALSE(node->step(good));
    EXPECT_TRUE(messages_of(*node)[0].vote_granted);
    EXPECT_EQ(node->term(), 5u);
}

TEST(Raft, ThreeNodesElectExactlyOneLeaderAndReplicate) {
    Cluster cluster(3, 11);
    const auto leader = cluster.wait_for_leader();
    ASSERT_TRUE(leader);
    int leaders = 0;
    for (const NodeId id : cluster.voters()) {
        leaders += cluster.raft(id).role() == Role::leader ? 1 : 0;
        EXPECT_EQ(cluster.raft(id).term(), cluster.raft(*leader).term());
        EXPECT_EQ(cluster.raft(id).leader(), *leader);
    }
    EXPECT_EQ(leaders, 1);
    for (int i = 0; i < 20; ++i) {
        ASSERT_TRUE(cluster.propose("v" + std::to_string(i)));
        cluster.deliver();
    }
    cluster.run(20);
    for (const NodeId id : cluster.voters()) {
        ASSERT_EQ(cluster.state(id).values.size(), 20u) << id;
        EXPECT_EQ(cluster.state(id).values.back(), "v19");
        EXPECT_EQ(cluster.state(id).hash, cluster.state(*leader).hash);
    }
}

// ----------------------------------------------------------------------------------------------
// Replication
// ----------------------------------------------------------------------------------------------

TEST(Raft, FollowerTruncatesConflictingSuffixAndHintsBacktracking) {
    // Follower 1 has a stale, uncommitted term-2 suffix.
    auto follower = restarted(1, {HardState{2, kNoNode, 1}, std::nullopt, {entry(1, 1), entry(2, 2), entry(3, 2)}});
    static_cast<void>(follower->take_ready());  // committed entry 1

    // A term-3 leader probes too far: the follower lacks index 4.
    Message probe = msg(MessageType::append_entries, 2, 1, 3);
    probe.prev_log_index = 4;
    probe.prev_log_term = 3;
    ASSERT_FALSE(follower->step(probe));
    auto reply = messages_of(*follower);
    ASSERT_EQ(reply.size(), 1u);
    EXPECT_FALSE(reply[0].success);
    EXPECT_EQ(reply[0].conflict_index, 4u);
    EXPECT_EQ(reply[0].conflict_term, 0u);

    // Term mismatch at 3: the hint names term 2 and its first index (2), skipping the term.
    probe.prev_log_index = 3;
    probe.prev_log_term = 3;
    ASSERT_FALSE(follower->step(probe));
    reply = messages_of(*follower);
    EXPECT_EQ(reply[0].conflict_term, 2u);
    EXPECT_EQ(reply[0].conflict_index, 2u);

    // The leader's real entries replace the suffix.
    Message fix = msg(MessageType::append_entries, 2, 1, 3);
    fix.prev_log_index = 1;
    fix.prev_log_term = 1;
    fix.entries = {LogEntry{3, 2, EntryType::noop, {}}, entry(3, 3, "new")};
    fix.leader_commit = 3;
    ASSERT_FALSE(follower->step(fix));
    Ready ready = follower->take_ready();
    ASSERT_EQ(ready.entries.size(), 2u) << "the replacement starts at the conflict";
    EXPECT_EQ(ready.entries[0].index, 2u);
    EXPECT_EQ(ready.entries[1].data, bytes_of("new"));
    ASSERT_EQ(ready.committed_entries.size(), 2u);
    ASSERT_EQ(ready.messages.size(), 1u);
    EXPECT_TRUE(ready.messages[0].success);
    EXPECT_EQ(ready.messages[0].match_index, 3u);

    // Malformed: non-contiguous entries, or a message claiming to come from ourselves. (Senders
    // outside our configuration are accepted: a leader may know of a membership change first.)
    Message bad = fix;
    bad.entries[1].index = 9;
    EXPECT_EQ(follower->step(bad), ControlErrc::invalid_argument);
    bad = fix;
    bad.from = 1;
    EXPECT_EQ(follower->step(bad), ControlErrc::invalid_argument);
}

TEST(Raft, LeaderCommitsOnlyCurrentTermEntriesByCounting) {
    // Raft Figure 8: entry 2 (term 2) reaches a majority, but a term-3 leader must not commit
    // it by counting replicas — only through an entry of its own term.
    auto leader = restarted(1, {HardState{2, kNoNode, 1}, std::nullopt, {entry(1, 1), entry(2, 2)}});
    static_cast<void>(leader->take_ready());
    leader->campaign();
    static_cast<void>(leader->take_ready());
    Message vote = msg(MessageType::request_vote_response, 2, 1, 3);
    vote.vote_granted = true;
    ASSERT_FALSE(leader->step(vote));
    ASSERT_EQ(leader->role(), Role::leader);
    ASSERT_EQ(leader->status().last_index, 3u) << "the no-op of term 3";
    static_cast<void>(leader->take_ready());

    Message ack = msg(MessageType::append_entries_response, 2, 1, 3);
    ack.success = true;
    ack.match_index = 2;
    ASSERT_FALSE(leader->step(ack));
    EXPECT_EQ(leader->status().commit, 1u) << "a majority holds index 2, but it is from term 2";
    ack.match_index = 3;
    ASSERT_FALSE(leader->step(ack));
    EXPECT_EQ(leader->status().commit, 3u) << "committing index 3 commits index 2 with it";
}

TEST(Raft, StaleLeaderStepsDownOnHigherTerm) {
    Cluster cluster(3, 5);
    const auto first = cluster.wait_for_leader();
    ASSERT_TRUE(first);
    // Cut the leader off; the others elect a new one in a higher term.
    std::set<NodeId> rest;
    for (const NodeId id : cluster.voters()) {
        if (id != *first) {
            rest.insert(id);
        }
    }
    cluster.partition({{*first}, rest});
    cluster.run(60);
    EXPECT_NE(cluster.raft(*first).role(), Role::leader) << "check-quorum steps the isolated leader down";
    EXPECT_EQ(cluster.raft(*first).propose(bytes_of("lost")), ControlErrc::not_leader);
    const auto second = cluster.leader();
    ASSERT_TRUE(second);
    EXPECT_NE(*second, *first);
    ASSERT_TRUE(cluster.propose("after"));
    cluster.heal();
    cluster.run(60);
    for (const NodeId id : cluster.voters()) {
        ASSERT_FALSE(cluster.state(id).values.empty());
        EXPECT_EQ(cluster.state(id).values.back(), "after") << id;
    }
}

// ----------------------------------------------------------------------------------------------
// Log compaction and snapshots
// ----------------------------------------------------------------------------------------------

TEST(Raft, CompactionAndInstallSnapshotCatchUpALaggingFollower) {
    Cluster cluster(3, 21);
    const auto leader = cluster.wait_for_leader();
    ASSERT_TRUE(leader);
    const NodeId lagging = *leader == 3 ? 2 : 3;
    std::set<NodeId> majority;
    for (const NodeId id : cluster.voters()) {
        if (id != lagging) {
            majority.insert(id);
        }
    }
    cluster.partition({majority, {lagging}});
    for (int i = 0; i < 100; ++i) {
        ASSERT_TRUE(cluster.propose("x" + std::to_string(i)));
        cluster.round();
    }
    cluster.run(10);
    for (const NodeId id : majority) {
        cluster.maybe_compact(id, 10);
        EXPECT_GT(cluster.raft(id).status().snapshot_index, 90u);
        std::vector<LogEntry> old;
        EXPECT_EQ(cluster.raft(id).entries(5, 6, old), ControlErrc::compacted);
    }
    cluster.heal();
    cluster.run(60);
    EXPECT_GT(cluster.snapshots_sent, 0u) << "the leader no longer had the entries the follower needed";
    EXPECT_GT(cluster.raft(lagging).status().snapshot_index, 90u);
    EXPECT_EQ(cluster.state(lagging).hash, cluster.state(*leader).hash);
    EXPECT_EQ(cluster.state(lagging).values.size(), 100u);

    // Compaction rules.
    RaftNode& l = cluster.raft(*leader);
    EXPECT_EQ(l.compact(1, {}), ControlErrc::compacted);
    EXPECT_EQ(l.compact(l.status().last_index + 5, {}), ControlErrc::unavailable);
}

TEST(Raft, WholeClusterRestartKeepsCommittedState) {
    Cluster cluster(5, 33);
    ASSERT_TRUE(cluster.wait_for_leader());
    for (int i = 0; i < 30; ++i) {
        ASSERT_TRUE(cluster.propose("p" + std::to_string(i)));
        cluster.round();
        if (i == 15) {
            for (const NodeId id : cluster.voters()) {
                cluster.maybe_compact(id, 5);
            }
        }
    }
    cluster.run(10);
    const std::uint64_t hash = cluster.state(1).hash;
    for (const NodeId id : cluster.voters()) {
        cluster.crash(id);
    }
    for (const NodeId id : cluster.voters()) {
        cluster.restart(id);
    }
    ASSERT_TRUE(cluster.wait_for_leader());
    ASSERT_TRUE(cluster.propose("post-restart"));
    cluster.run(30);
    for (const NodeId id : cluster.voters()) {
        EXPECT_EQ(cluster.state(id).values.size(), 31u) << id;
        EXPECT_EQ(cluster.state(id).values.back(), "post-restart");
    }
    EXPECT_NE(cluster.state(1).hash, hash);
}

// ----------------------------------------------------------------------------------------------
// Randomized chaos
// ----------------------------------------------------------------------------------------------

TEST(Raft, ChaosPreservesSafetyAndRecoversLiveness) {
    // Drops, duplicates, reordering, partitions, crashes/restarts and compaction, with safety
    // checked after every step by the simulator. Then the network heals and the cluster must
    // commit a fresh command everywhere.
    std::size_t total_leaders = 0;
    std::size_t total_committed = 0;
    for (std::uint64_t seed = 1; seed <= 12; ++seed) {
        std::mt19937_64 rng(seed);
        const std::size_t size = seed % 2 == 0 ? 5 : 3;
        Cluster cluster(size, seed);
        cluster.network = {0.15, 0.05, true};
        int proposed = 0;
        for (int step = 0; step < 1500 && !HasFailure(); ++step) {
            cluster.round();
            const auto dice = rng() % 100;
            if (dice < 25) {
                cluster.propose("s" + std::to_string(seed) + "-" + std::to_string(proposed++));
            } else if (dice < 27) {
                const NodeId id = 1 + rng() % size;
                if (cluster.up(id)) {
                    cluster.crash(id);
                } else {
                    cluster.restart(id);
                }
            } else if (dice < 29) {
                std::set<NodeId> a;
                std::set<NodeId> b;
                for (const NodeId id : cluster.voters()) {
                    (rng() % 2 == 0 ? a : b).insert(id);
                }
                cluster.partition({a, b});
            } else if (dice < 32) {
                cluster.heal();
            } else if (dice < 35) {
                cluster.maybe_compact(1 + rng() % size, 8);
            } else if (dice < 39) {
                // Simultaneous timeouts: competing candidates in the same term.
                for (const NodeId id : cluster.voters()) {
                    if (cluster.up(id) && rng() % 2 == 0) {
                        cluster.raft(id).campaign();
                        cluster.pump(id);
                    }
                }
            }
        }
        ASSERT_FALSE(HasFailure()) << "seed " << seed;

        // Heal everything and require progress.
        cluster.network = {};
        cluster.heal();
        for (const NodeId id : cluster.voters()) {
            if (!cluster.up(id)) {
                cluster.restart(id);
            }
        }
        ASSERT_TRUE(cluster.wait_for_leader(1000)) << "seed " << seed;
        ASSERT_TRUE(cluster.propose("final"));
        cluster.run(100);
        for (const NodeId id : cluster.voters()) {
            ASSERT_FALSE(cluster.state(id).values.empty()) << "seed " << seed << " node " << id;
            EXPECT_EQ(cluster.state(id).values.back(), "final") << "seed " << seed << " node " << id;
            EXPECT_EQ(cluster.state(id).hash, cluster.state(cluster.voters().front()).hash);
        }
        total_leaders += cluster.leaders_elected();
        total_committed += cluster.max_committed();
    }
    EXPECT_GT(total_leaders, 50u) << "the chaos really forced elections";
    // Forced elections (4% of steps) deliberately interrupt leaders, so this is a floor on
    // progress through the chaos, not a throughput figure.
    EXPECT_GT(total_committed, 500u) << "and the cluster still made progress";
}

}  // namespace
}  // namespace blackbox::control
