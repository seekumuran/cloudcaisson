#pragma once

// A deterministic Raft cluster simulator for tests. It hosts real RaftNodes exactly as a
// production host would — each Ready is persisted to the node's Disk, then its messages are
// sent, then its snapshot and committed entries are applied — over a network that can drop,
// duplicate, reorder and partition messages, with crashes (losing everything not on Disk),
// restarts and host-driven log compaction.
//
// Safety is checked continuously (Raft paper, Figure 3):
//   * Election Safety     — at most one leader per term;
//   * State Machine Safety — every node's state after applying index i (a running hash of
//     every applied entry) is identical, whether it got there by entries or by a snapshot;
//   * Leader Completeness — a node becoming leader holds every entry committed so far.

#include "blackbox/control/raft.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <vector>

namespace blackbox::control::testing {

inline std::vector<std::byte> bytes_of(const std::string& text) {
    std::vector<std::byte> out;
    for (const char c : text) {
        out.push_back(static_cast<std::byte>(c));
    }
    return out;
}

/// The replicated state machine: a running FNV-1a hash over every applied entry.
struct StateMachine {
    Index applied{0};
    std::uint64_t hash{0xCBF2'9CE4'8422'2325u};
    std::vector<std::string> values;  // normal entries' payloads, in order

    void apply(const LogEntry& entry) {
        mix(entry.index);
        mix(static_cast<std::uint64_t>(entry.type));
        for (const std::byte b : entry.data) {
            mix(static_cast<std::uint64_t>(b));
        }
        applied = entry.index;
        if (entry.type == EntryType::normal) {
            values.emplace_back(reinterpret_cast<const char*>(entry.data.data()), entry.data.size());
        }
    }
    void mix(std::uint64_t value) {
        for (int i = 0; i < 8; ++i) {
            hash ^= (value >> (8 * i)) & 0xFFu;
            hash *= 0x0000'0100'0000'01B3u;
        }
    }
    [[nodiscard]] std::vector<std::byte> encode() const {
        std::vector<std::byte> out;
        const auto put = [&](std::uint64_t v) {
            for (int i = 0; i < 8; ++i) {
                out.push_back(static_cast<std::byte>((v >> (8 * i)) & 0xFFu));
            }
        };
        put(applied);
        put(hash);
        put(values.size());
        for (const std::string& v : values) {
            put(v.size());
            for (const char c : v) {
                out.push_back(static_cast<std::byte>(c));
            }
        }
        return out;
    }
    static StateMachine decode(const std::vector<std::byte>& in) {
        StateMachine sm;
        std::size_t at = 0;
        const auto get = [&] {
            std::uint64_t v = 0;
            for (int i = 0; i < 8; ++i) {
                v |= static_cast<std::uint64_t>(in[at++]) << (8 * i);
            }
            return v;
        };
        sm.applied = get();
        sm.hash = get();
        const std::uint64_t count = get();
        for (std::uint64_t i = 0; i < count; ++i) {
            const std::uint64_t size = get();
            sm.values.emplace_back(reinterpret_cast<const char*>(in.data() + at), static_cast<std::size_t>(size));
            at += static_cast<std::size_t>(size);
        }
        return sm;
    }
};

struct Disk {
    HardState hard_state;
    std::optional<Snapshot> snapshot;
    std::vector<LogEntry> entries;
};

struct NetworkOptions {
    double drop{0.0};
    double duplicate{0.0};
    bool reorder{false};
};

class Cluster {
public:
    Cluster(std::size_t size, std::uint64_t seed, RaftConfig base = {}) : rng_(seed), seed_(seed) {
        for (NodeId id = 1; id <= size; ++id) {
            voters_.push_back(id);
        }
        base_ = base;
        base_.voters = voters_;
        for (const NodeId id : voters_) {
            Node& node = nodes_[id];
            node.config = base_;
            node.config.id = id;
            node.config.seed = seed * 1000 + id;
            EXPECT_FALSE(RaftNode::create(node.config, node.raft));
        }
    }

    NetworkOptions network;
    std::uint64_t snapshots_sent{0};

    // --- topology ------------------------------------------------------------------------------
    /// Nodes in different groups cannot talk. Empty = fully connected.
    void partition(const std::vector<std::set<NodeId>>& groups) {
        group_of_.clear();
        int g = 0;
        for (const auto& group : groups) {
            for (const NodeId id : group) {
                group_of_[id] = g;
            }
            ++g;
        }
    }
    void heal() { group_of_.clear(); }
    [[nodiscard]] bool connected(NodeId a, NodeId b) const {
        if (group_of_.empty()) {
            return true;
        }
        const auto ga = group_of_.find(a);
        const auto gb = group_of_.find(b);
        return ga != group_of_.end() && gb != group_of_.end() && ga->second == gb->second;
    }

    void crash(NodeId id) {
        Node& node = nodes_[id];
        node.raft.reset();
        node.sm = StateMachine{};
        was_leader_.erase(id);
    }
    void restart(NodeId id) {
        Node& node = nodes_[id];
        PersistentState state{node.disk.hard_state, node.disk.snapshot, node.disk.entries};
        ASSERT_FALSE(RaftNode::restart(node.config, state, node.raft)) << "restart " << id;
        node.sm = node.disk.snapshot ? StateMachine::decode(node.disk.snapshot->data) : StateMachine{};
    }
    [[nodiscard]] bool up(NodeId id) const { return nodes_.at(id).raft != nullptr; }

    // --- driving -------------------------------------------------------------------------------
    void tick_all() {
        for (const NodeId id : voters_) {
            if (up(id)) {
                nodes_[id].raft->tick();
                process(id);
            }
        }
    }

    /// Delivers what is in flight now (messages sent meanwhile wait for the next call).
    void deliver() {
        std::vector<Message> batch(in_flight_.begin(), in_flight_.end());
        in_flight_.clear();
        if (network.reorder) {
            std::shuffle(batch.begin(), batch.end(), rng_);
        }
        for (Message& m : batch) {
            if (chance(network.drop)) {
                continue;
            }
            if (chance(network.duplicate)) {
                in_flight_.push_back(m);
            }
            if (!up(m.to) || !connected(m.from, m.to)) {
                continue;
            }
            if (m.type == MessageType::install_snapshot) {
                ++snapshots_sent;
            }
            const std::error_code ec = nodes_[m.to].raft->step(m);
            EXPECT_FALSE(ec) << ec.message() << " stepping " << to_string(m.type) << " " << m.from << "->" << m.to;
            process(m.to);
        }
    }

    void round() {
        tick_all();
        deliver();
    }

    void run(int rounds) {
        for (int i = 0; i < rounds && !::testing::Test::HasFailure(); ++i) {
            round();
        }
    }

    /// The leader of the highest term among live nodes, if any.
    [[nodiscard]] std::optional<NodeId> leader() const {
        std::optional<NodeId> best;
        Term best_term = 0;
        for (const NodeId id : voters_) {
            const auto& raft = nodes_.at(id).raft;
            if (raft && raft->role() == Role::leader && raft->term() >= best_term) {
                best = id;
                best_term = raft->term();
            }
        }
        return best;
    }

    std::optional<NodeId> wait_for_leader(int max_rounds = 400) {
        for (int i = 0; i < max_rounds; ++i) {
            if (const auto l = leader(); l && stable_leader(*l)) {
                return l;
            }
            round();
        }
        return std::nullopt;
    }

    /// Proposes on the current leader; false if there is none.
    bool propose(const std::string& value) {
        const auto l = leader();
        if (!l) {
            return false;
        }
        if (nodes_[*l].raft->propose(bytes_of(value))) {
            return false;
        }
        process(*l);
        return true;
    }

    /// Compacts `id`'s log through its applied index if it has `min_gap` applied entries past
    /// its snapshot.
    void maybe_compact(NodeId id, Index min_gap) {
        Node& node = nodes_[id];
        if (!node.raft) {
            return;
        }
        const RaftStatus st = node.raft->status();
        if (node.sm.applied < st.snapshot_index + min_gap) {
            return;
        }
        Snapshot snapshot;
        ASSERT_FALSE(node.raft->compact(node.sm.applied, node.sm.encode(), &snapshot));
        node.disk.snapshot = snapshot;
        std::erase_if(node.disk.entries, [&](const LogEntry& e) { return e.index <= snapshot.meta.last_index; });
    }

    /// Starts a brand-new node that joins the cluster: its bootstrap voters are the founding
    /// members (not itself), so it stays passive until a config entry naming it arrives.
    void add_node(NodeId id) {
        Node& node = nodes_[id];
        node.config = base_;
        node.config.id = id;
        node.config.seed = seed_ * 1000 + id;
        EXPECT_FALSE(RaftNode::create(node.config, node.raft));
        if (std::find(voters_.begin(), voters_.end(), id) == voters_.end()) {
            voters_.push_back(id);
        }
    }

    /// The leader proposes adding (add = true) or removing `id`. Returns the error.
    std::error_code change_membership(NodeId id, bool add) {
        const auto l = leader();
        if (!l) {
            return ControlErrc::not_leader;
        }
        std::vector<Member> members = nodes_[*l].raft->status().members;
        if (add) {
            members.push_back(Member{id, {}});
        } else {
            std::erase_if(members, [&](const Member& m) { return m.id == id; });
        }
        const std::error_code ec = nodes_[*l].raft->propose_membership(members);
        process(*l);
        return ec;
    }

    [[nodiscard]] RaftNode& raft(NodeId id) { return *nodes_[id].raft; }
    /// Lets the host's Ready loop run after a direct call on raft(id) (campaign, propose).
    void pump(NodeId id) { process(id); }
    [[nodiscard]] const StateMachine& state(NodeId id) const { return nodes_.at(id).sm; }
    [[nodiscard]] const Disk& disk(NodeId id) const { return nodes_.at(id).disk; }
    [[nodiscard]] const std::vector<NodeId>& voters() const { return voters_; }
    [[nodiscard]] Index max_committed() const { return committed_.empty() ? 0 : committed_.rbegin()->first; }
    [[nodiscard]] std::size_t leaders_elected() const { return leader_of_term_.size(); }

private:
    struct Node {
        RaftConfig config;
        std::unique_ptr<RaftNode> raft;
        Disk disk;
        StateMachine sm;
    };
    struct Committed {
        std::uint64_t hash{0};
        std::optional<LogEntry> entry;  // set when first applied from an entry
    };

    bool chance(double p) { return p > 0 && std::uniform_real_distribution<double>(0, 1)(rng_) < p; }

    [[nodiscard]] bool stable_leader(NodeId id) const {
        const auto& raft = nodes_.at(id).raft;
        return raft && raft->role() == Role::leader && raft->status().commit >= raft->status().last_index;
    }

    void record_state(NodeId id, const StateMachine& sm) {
        if (sm.applied == 0) {
            return;
        }
        auto [it, inserted] = committed_.try_emplace(sm.applied, Committed{sm.hash, std::nullopt});
        EXPECT_EQ(it->second.hash, sm.hash) << "State Machine Safety violated at index " << sm.applied << " on node "
                                            << id;
    }

    void process(NodeId id) {
        Node& node = nodes_[id];
        while (node.raft && node.raft->has_ready()) {
            Ready ready = node.raft->take_ready();
            // 1. persist
            if (ready.hard_state) {
                EXPECT_GE(ready.hard_state->term, node.disk.hard_state.term) << "term went backwards";
                node.disk.hard_state = *ready.hard_state;
            }
            if (ready.snapshot) {
                node.disk.snapshot = *ready.snapshot;
                node.disk.entries.clear();
            }
            if (!ready.entries.empty()) {
                const Index first = ready.entries.front().index;
                std::erase_if(node.disk.entries, [&](const LogEntry& e) { return e.index >= first; });
                for (LogEntry& e : ready.entries) {
                    node.disk.entries.push_back(std::move(e));
                }
            }
            // 2. send
            for (Message& m : ready.messages) {
                in_flight_.push_back(std::move(m));
            }
            // 3. apply
            if (ready.snapshot) {
                node.sm = StateMachine::decode(ready.snapshot->data);
                EXPECT_EQ(node.sm.applied, ready.snapshot->meta.last_index);
                record_state(id, node.sm);
            }
            for (const LogEntry& entry : ready.committed_entries) {
                EXPECT_EQ(entry.index, node.sm.applied + 1) << "gap in applied entries on node " << id;
                node.sm.apply(entry);
                record_state(id, node.sm);
                Committed& c = committed_[entry.index];
                if (!c.entry) {
                    c.entry = entry;
                } else {
                    EXPECT_EQ(*c.entry, entry) << "two different entries committed at " << entry.index;
                }
            }
            check_leader(id);
        }
    }

    void check_leader(NodeId id) {
        RaftNode& raft = *nodes_[id].raft;
        if (raft.role() != Role::leader) {
            was_leader_.erase(id);
            return;
        }
        const auto [it, inserted] = leader_of_term_.try_emplace(raft.term(), id);
        EXPECT_EQ(it->second, id) << "Election Safety violated: two leaders in term " << raft.term();
        if (!was_leader_.insert(id).second) {
            return;  // not newly elected
        }
        // Leader Completeness: every committed entry is in the new leader's log.
        const RaftStatus st = raft.status();
        EXPECT_GE(st.last_index, max_committed()) << "leader " << id << " misses committed entries";
        for (const auto& [index, c] : committed_) {
            if (index <= st.snapshot_index || !c.entry || index > st.last_index) {
                continue;
            }
            std::vector<LogEntry> mine;
            ASSERT_FALSE(raft.entries(index, index + 1, mine));
            EXPECT_EQ(mine.front(), *c.entry) << "leader " << id << " has a different entry at " << index;
        }
    }

    std::mt19937_64 rng_;
    std::uint64_t seed_;
    RaftConfig base_;
    std::vector<NodeId> voters_;
    std::map<NodeId, Node> nodes_;
    std::deque<Message> in_flight_;
    std::map<NodeId, int> group_of_;
    std::map<Index, Committed> committed_;
    std::map<Term, NodeId> leader_of_term_;
    std::set<NodeId> was_leader_;
};

}  // namespace blackbox::control::testing
