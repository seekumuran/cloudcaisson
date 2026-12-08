#include "blackbox/control/raft.hpp"

#include "raft_sim.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <random>
#include <set>
#include <string>

namespace blackbox::control {
namespace {

using testing::Cluster;

std::vector<Member> members_of(std::initializer_list<NodeId> ids) {
    std::vector<Member> out;
    for (const NodeId id : ids) {
        out.push_back(Member{id, "node-" + std::to_string(id)});
    }
    return out;
}

TEST(RaftMembership, MembersCodecRoundTripsAndValidates) {
    const auto members = members_of({3, 1, 2});
    std::vector<Member> back;
    ASSERT_FALSE(decode_members(encode_members(members), back));
    EXPECT_EQ(back, members);
    auto bytes = encode_members(members);
    for (std::size_t len = 0; len < bytes.size(); ++len) {
        EXPECT_TRUE(decode_members(std::span(bytes).first(len), back)) << len;
    }
    EXPECT_TRUE(decode_members(encode_members(std::vector<Member>{}), back)) << "empty";
    EXPECT_TRUE(decode_members(encode_members(members_of({1, 1})), back)) << "duplicate";
    EXPECT_TRUE(decode_members(encode_members(members_of({0})), back)) << "zero id";
}

TEST(RaftMembership, ChangesAreOneVoterAtATimeAndOneInFlight) {
    Cluster cluster(3, 61);
    const auto leader = cluster.wait_for_leader();
    ASSERT_TRUE(leader);
    RaftNode& l = cluster.raft(*leader);
    const NodeId follower = *leader == 1 ? 2 : 1;
    EXPECT_EQ(cluster.raft(follower).propose_membership(members_of({1, 2, 3, 4})), ControlErrc::not_leader);
    EXPECT_EQ(l.propose_membership(members_of({1, 2, 3})), ControlErrc::invalid_argument) << "no change";
    EXPECT_EQ(l.propose_membership(members_of({1, 2, 3, 4, 5})), ControlErrc::invalid_argument) << "two adds";
    EXPECT_EQ(l.propose_membership(members_of({1, 4})), ControlErrc::invalid_argument) << "remove + add";
    EXPECT_EQ(l.propose_membership(members_of({1, 2, 3, 3})), ControlErrc::invalid_argument) << "duplicate";

    Index index = 0;
    ASSERT_FALSE(l.propose_membership(members_of({1, 2, 3, 4}), &index));
    EXPECT_EQ(l.status().config_index, index) << "in force as soon as it is appended";
    EXPECT_EQ(l.status().members.size(), 4u);
    EXPECT_EQ(l.propose_membership(members_of({1, 2, 3, 4, 5})), ControlErrc::membership_busy)
        << "the previous change has not committed yet";
}

TEST(RaftMembership, NewLeaderMustCommitInItsTermBeforeChanging) {
    std::unique_ptr<RaftNode> node;
    RaftConfig config;
    config.id = 1;
    config.voters = {1, 2, 3};
    config.seed = 3;
    PersistentState state;
    state.hard_state = HardState{1, kNoNode, 0};
    state.entries = {LogEntry{1, 1, EntryType::normal, {}}};
    ASSERT_FALSE(RaftNode::restart(config, state, node));
    node->campaign();
    Message vote;
    vote.type = MessageType::request_vote_response;
    vote.from = 2;
    vote.to = 1;
    vote.term = 2;
    vote.vote_granted = true;
    ASSERT_FALSE(node->step(vote));
    ASSERT_EQ(node->role(), Role::leader);
    EXPECT_EQ(node->propose_membership(members_of({1, 2, 3, 4})), ControlErrc::membership_busy)
        << "the term-2 no-op is not committed yet";
    Message ack;
    ack.type = MessageType::append_entries_response;
    ack.from = 2;
    ack.to = 1;
    ack.term = 2;
    ack.success = true;
    ack.match_index = 2;
    ASSERT_FALSE(node->step(ack));
    EXPECT_EQ(node->status().commit, 2u);
    EXPECT_FALSE(node->propose_membership(members_of({1, 2, 3, 4})));
}

TEST(RaftMembership, JoiningNodeStaysPassiveUntilAdded) {
    std::unique_ptr<RaftNode> joiner;
    RaftConfig config;
    config.id = 4;
    config.voters = {1, 2, 3};  // the existing cluster, not itself
    ASSERT_FALSE(RaftNode::create(config, joiner));
    for (int i = 0; i < 500; ++i) {
        joiner->tick();
    }
    EXPECT_EQ(joiner->role(), Role::follower);
    EXPECT_EQ(joiner->term(), 0u) << "a non-voter never campaigns";
    EXPECT_TRUE(joiner->take_ready().messages.empty());
}

TEST(RaftMembership, AddedNodesCatchUpEvenFromSnapshots) {
    Cluster cluster(3, 71);
    ASSERT_TRUE(cluster.wait_for_leader());
    for (int i = 0; i < 40; ++i) {
        ASSERT_TRUE(cluster.propose("before-" + std::to_string(i)));
        cluster.round();
    }
    cluster.run(5);
    for (const NodeId id : {NodeId{1}, NodeId{2}, NodeId{3}}) {
        cluster.maybe_compact(id, 10);
    }
    for (const NodeId id : {NodeId{4}, NodeId{5}}) {
        cluster.add_node(id);
        ASSERT_FALSE(cluster.change_membership(id, true));
        cluster.run(30);
        ASSERT_EQ(cluster.raft(id).status().members.size(), id) << "node " << id << " learned it is a member";
    }
    EXPECT_GT(cluster.snapshots_sent, 0u) << "the joiners needed compacted entries";
    ASSERT_TRUE(cluster.propose("after"));
    cluster.run(30);
    for (NodeId id = 1; id <= 5; ++id) {
        EXPECT_EQ(cluster.state(id).values.size(), 41u) << id;
        EXPECT_EQ(cluster.state(id).values.back(), "after") << id;
    }
    // A 5-node cluster now tolerates two failures.
    const NodeId leader = *cluster.leader();
    std::vector<NodeId> victims;
    for (NodeId id = 1; id <= 5; ++id) {
        if (id != leader && victims.size() < 2) {
            victims.push_back(id);
        }
    }
    for (const NodeId id : victims) {
        cluster.crash(id);
    }
    ASSERT_TRUE(cluster.propose("two-down"));
    cluster.run(20);
    EXPECT_EQ(cluster.state(leader).values.back(), "two-down");
}

TEST(RaftMembership, RemovedLeaderStepsDownAfterCommitAndNeverCampaignsAgain) {
    Cluster cluster(3, 81);
    const auto leader = cluster.wait_for_leader();
    ASSERT_TRUE(leader);
    ASSERT_TRUE(cluster.propose("x"));
    cluster.run(5);
    ASSERT_FALSE(cluster.change_membership(*leader, false));
    cluster.run(60);
    EXPECT_NE(cluster.raft(*leader).role(), Role::leader);
    const auto next = cluster.leader();
    ASSERT_TRUE(next);
    EXPECT_NE(*next, *leader);
    EXPECT_EQ(cluster.raft(*next).status().members.size(), 2u);
    const Term term = cluster.raft(*leader).term();
    cluster.run(200);
    EXPECT_EQ(cluster.raft(*leader).role(), Role::follower);
    EXPECT_EQ(cluster.raft(*leader).term(), term) << "the removed node does not disrupt with elections";
    ASSERT_TRUE(cluster.propose("without-old-leader"));
    cluster.run(20);
    EXPECT_EQ(cluster.state(*next).values.back(), "without-old-leader");
}

TEST(RaftMembership, ChaosWithMembershipChangesKeepsOneLeaderPerTerm) {
    // Random adds/removes (ids 1..6, never below 2 members) under drops, duplicates,
    // reordering, partitions and crashes. The simulator checks Election Safety, State
    // Machine Safety and Leader Completeness throughout: single-server changes must never let
    // two configurations elect leaders with disjoint majorities.
    std::size_t changes = 0;
    for (std::uint64_t seed = 1; seed <= 10; ++seed) {
        std::mt19937_64 rng(seed * 7919);
        Cluster cluster(3, seed + 100);
        cluster.network = {0.10, 0.05, true};
        for (NodeId id = 4; id <= 6; ++id) {
            cluster.add_node(id);
        }
        int proposed = 0;
        for (int step = 0; step < 1500 && !HasFailure(); ++step) {
            cluster.round();
            const auto dice = rng() % 100;
            if (dice < 20) {
                cluster.propose("m" + std::to_string(proposed++));
            } else if (dice < 26) {
                if (const auto l = cluster.leader()) {
                    const auto members = cluster.raft(*l).status().members;
                    const NodeId id = 1 + rng() % 6;
                    const bool member =
                        std::any_of(members.begin(), members.end(), [&](const Member& m) { return m.id == id; });
                    if (!member || members.size() > 2) {
                        if (!(cluster.change_membership(id, !member))) {
                            ++changes;
                        }
                    }
                }
            } else if (dice < 28) {
                const NodeId id = 1 + rng() % 6;
                if (cluster.up(id)) {
                    cluster.crash(id);
                } else {
                    cluster.restart(id);
                }
            } else if (dice < 30) {
                std::set<NodeId> a;
                std::set<NodeId> b;
                for (NodeId id = 1; id <= 6; ++id) {
                    (rng() % 2 == 0 ? a : b).insert(id);
                }
                cluster.partition({a, b});
            } else if (dice < 34) {
                cluster.heal();
            } else if (dice < 36) {
                cluster.maybe_compact(1 + rng() % 6, 8);
            }
        }
        ASSERT_FALSE(HasFailure()) << "seed " << seed;
        cluster.network = {};
        cluster.heal();
        for (NodeId id = 1; id <= 6; ++id) {
            if (!cluster.up(id)) {
                cluster.restart(id);
            }
        }
        const auto leader = cluster.wait_for_leader(1500);
        ASSERT_TRUE(leader) << "seed " << seed;
        ASSERT_TRUE(cluster.propose("final"));
        cluster.run(100);
        for (const Member& m : cluster.raft(*leader).status().members) {
            ASSERT_FALSE(cluster.state(m.id).values.empty()) << "seed " << seed << " member " << m.id;
            EXPECT_EQ(cluster.state(m.id).values.back(), "final") << "seed " << seed << " member " << m.id;
        }
    }
    EXPECT_GT(changes, 50u) << "membership really changed under chaos";
}

}  // namespace
}  // namespace blackbox::control
