#include "blackbox/control/raft.hpp"

#include "raft_log.hpp"

#include <algorithm>
#include <functional>
#include <map>
#include <random>
#include <set>
#include <string>
#include <utility>

namespace blackbox::control {

// ----------------------------------------------------------------------------------------------
// Errors and names
// ----------------------------------------------------------------------------------------------

namespace {

class ControlCategory final : public std::error_category {
public:
    [[nodiscard]] const char* name() const noexcept override { return "blackbox.control"; }
    [[nodiscard]] std::string message(int value) const override {
        switch (static_cast<ControlErrc>(value)) {
            case ControlErrc::invalid_argument: return "invalid argument";
            case ControlErrc::not_leader: return "this node is not the leader";
            case ControlErrc::invalid_state: return "inconsistent persisted Raft state";
            case ControlErrc::compacted: return "log index already compacted into the snapshot";
            case ControlErrc::unavailable: return "log index not available";
            case ControlErrc::membership_busy: return "a membership change cannot start now";
            case ControlErrc::proposal_dropped: return "the proposal was replaced by another leader's entry";
        }
        return "unknown control error";
    }
};

}  // namespace

const std::error_category& control_category() noexcept {
    static const ControlCategory category;
    return category;
}

std::error_code make_error_code(ControlErrc code) noexcept { return {static_cast<int>(code), control_category()}; }

std::vector<std::byte> encode_members(std::span<const Member> members) {
    std::vector<std::byte> out;
    const auto put = [&](std::uint64_t v, int bytes) {
        for (int i = 0; i < bytes; ++i) {
            out.push_back(static_cast<std::byte>((v >> (8 * i)) & 0xFFu));
        }
    };
    put(members.size(), 4);
    for (const Member& m : members) {
        put(m.id, 8);
        put(m.address.size(), 4);
        for (const char c : m.address) {
            out.push_back(static_cast<std::byte>(c));
        }
    }
    return out;
}

std::error_code decode_members(std::span<const std::byte> bytes, std::vector<Member>& out) {
    std::size_t at = 0;
    bool ok = true;
    const auto get = [&](int width) {
        std::uint64_t v = 0;
        if (bytes.size() - at < static_cast<std::size_t>(width)) {
            ok = false;
            return v;
        }
        for (int i = 0; i < width; ++i) {
            v |= static_cast<std::uint64_t>(bytes[at++]) << (8 * i);
        }
        return v;
    };
    std::vector<Member> members;
    std::set<NodeId> ids;
    const std::uint64_t count = get(4);
    if (!ok || count == 0 || count > bytes.size()) {
        return ControlErrc::invalid_argument;
    }
    for (std::uint64_t i = 0; i < count; ++i) {
        Member m;
        m.id = get(8);
        const std::uint64_t length = get(4);
        if (!ok || m.id == kNoNode || !ids.insert(m.id).second || length > bytes.size() - at) {
            return ControlErrc::invalid_argument;
        }
        m.address.assign(reinterpret_cast<const char*>(bytes.data() + at), static_cast<std::size_t>(length));
        at += static_cast<std::size_t>(length);
        members.push_back(std::move(m));
    }
    if (at != bytes.size()) {
        return ControlErrc::invalid_argument;
    }
    out = std::move(members);
    return {};
}

const char* to_string(MessageType type) noexcept {
    switch (type) {
        case MessageType::request_vote: return "RequestVote";
        case MessageType::request_vote_response: return "RequestVoteResponse";
        case MessageType::append_entries: return "AppendEntries";
        case MessageType::append_entries_response: return "AppendEntriesResponse";
        case MessageType::install_snapshot: return "InstallSnapshot";
        case MessageType::install_snapshot_response: return "InstallSnapshotResponse";
        case MessageType::pre_vote: return "PreVote";
        case MessageType::pre_vote_response: return "PreVoteResponse";
    }
    return "Unknown";
}

const char* to_string(Role role) noexcept {
    switch (role) {
        case Role::follower: return "follower";
        case Role::candidate: return "candidate";
        case Role::leader: return "leader";
        case Role::pre_candidate: return "pre-candidate";
    }
    return "unknown";
}

// ----------------------------------------------------------------------------------------------
// The state machine
// ----------------------------------------------------------------------------------------------

class RaftNode::Impl {
public:
    explicit Impl(const RaftConfig& config) : config_(config) {
        std::uint64_t seed = config.seed;
        if (seed == 0) {
            std::random_device device;
            seed = (static_cast<std::uint64_t>(device()) << 32) ^ device();
        }
        rng_.seed(seed ^ (config.id * 0x9E37'79B9'7F4A'7C15u));
        reset_election_timer();
    }

    // --- state ---------------------------------------------------------------------------------
    struct Progress {
        Index match{0};
        Index next{1};
        bool probing{true};     ///< Unknown match: one AppendEntries at a time.
        bool paused{false};     ///< A probe is in flight.
        int snapshot_wait{0};   ///< Ticks before an unanswered snapshot is resent.
        bool recent_active{false};
    };

    RaftConfig config_;
    std::mt19937_64 rng_;
    std::size_t majority_{1};
    detail::RaftLog log_;

    Term term_{0};
    NodeId vote_{kNoNode};
    NodeId leader_{kNoNode};
    Role role_{Role::follower};
    Index commit_{0};
    Index applied_{0};

    // Membership: the configuration in force (the latest config entry in the log, else the
    // snapshot's, else the bootstrap voters).
    std::vector<Member> members_;
    std::vector<NodeId> voters_;
    Index config_index_{0};

    int election_elapsed_{0};
    int heartbeat_elapsed_{0};
    int randomized_timeout_{0};
    std::set<NodeId> votes_;
    std::map<NodeId, Progress> progress_;

    // Ready bookkeeping
    HardState emitted_hard_state_;
    Index unstable_from_{1};
    std::optional<Snapshot> pending_snapshot_;
    std::vector<Message> outbox_;

    // --- helpers -------------------------------------------------------------------------------
    [[nodiscard]] HardState hard_state() const { return HardState{term_, vote_, commit_}; }

    void reset_election_timer() {
        election_elapsed_ = 0;
        const auto base = static_cast<std::uint64_t>(config_.election_ticks);
        randomized_timeout_ = static_cast<int>(base + rng_() % base);
    }

    [[nodiscard]] bool is_voter(NodeId id) const {
        return std::find(voters_.begin(), voters_.end(), id) != voters_.end();
    }

    void set_config(std::vector<Member> members, Index index) {
        members_ = std::move(members);
        config_index_ = index;
        voters_.clear();
        for (const Member& m : members_) {
            voters_.push_back(m.id);
        }
        majority_ = voters_.size() / 2 + 1;
        if (role_ == Role::leader) {
            // Track new voters from the end of the log; forget removed ones.
            for (const NodeId id : voters_) {
                if (!progress_.contains(id)) {
                    Progress p;
                    p.next = log_.last_index() + 1;
                    progress_[id] = p;
                }
            }
            std::erase_if(progress_,
                          [&](const auto& entry) { return entry.first != config_.id && !is_voter(entry.first); });
        }
    }

    /// The configuration in force at `index`: the last config entry at or before it, else the
    /// snapshot's, else the bootstrap voters. Sets `at` to the entry's index (0 otherwise).
    [[nodiscard]] std::vector<Member> config_at(Index index, Index& at) const {
        for (Index i = std::min(index, log_.last_index()); i >= log_.first_index() && i > 0; --i) {
            const LogEntry& e = log_.at(i);
            std::vector<Member> members;
            if (e.type == EntryType::config && !decode_members(e.data, members)) {
                at = i;
                return members;
            }
        }
        at = 0;
        if (!log_.snapshot().meta.members.empty()) {
            return log_.snapshot().meta.members;
        }
        std::vector<Member> bootstrap;
        for (const NodeId id : config_.voters) {
            bootstrap.push_back(Member{id, {}});
        }
        return bootstrap;
    }

    void recompute_config() {
        Index at = 0;
        std::vector<Member> members = config_at(log_.last_index(), at);
        set_config(std::move(members), at);
    }

    void send(Message message) {
        message.from = config_.id;
        message.term = term_;
        outbox_.push_back(std::move(message));
    }

    [[nodiscard]] bool log_up_to_date(Term last_term, Index last_index) const {
        return last_term > log_.last_term() || (last_term == log_.last_term() && last_index >= log_.last_index());
    }

    void append_local(LogEntry entry) {
        entry.index = log_.last_index() + 1;
        entry.term = term_;
        const bool config = entry.type == EntryType::config;
        log_.append(std::move(entry));
        if (config) {
            recompute_config();  // a configuration takes effect once it is in the log
        }
        if (role_ == Role::leader) {
            progress_[config_.id].match = log_.last_index();
            progress_[config_.id].next = log_.last_index() + 1;
            maybe_commit();
        }
    }

    // --- role transitions ----------------------------------------------------------------------
    void become_follower(Term term, NodeId leader) {
        if (term > term_) {
            term_ = term;
            vote_ = kNoNode;
        }
        role_ = Role::follower;
        leader_ = leader;
        votes_.clear();
        progress_.clear();
        reset_election_timer();
    }

    /// Pre-Vote round (thesis §9.6): ask whether the voters would grant term_ + 1, without
    /// touching term_ or vote_. A majority of grants starts the real election.
    void become_pre_candidate() {
        if (!is_voter(config_.id)) {
            reset_election_timer();
            return;
        }
        role_ = Role::pre_candidate;
        leader_ = kNoNode;
        votes_ = {config_.id};
        progress_.clear();
        reset_election_timer();
        if (votes_.size() >= majority_) {
            become_candidate();
            return;
        }
        for (const NodeId peer : voters_) {
            if (peer == config_.id) {
                continue;
            }
            Message m;
            m.type = MessageType::pre_vote;
            m.from = config_.id;
            m.to = peer;
            m.term = term_ + 1;  // the term it would campaign in; send() would stamp term_
            m.last_log_index = log_.last_index();
            m.last_log_term = log_.last_term();
            outbox_.push_back(std::move(m));
        }
    }

    void become_candidate() {
        if (!is_voter(config_.id)) {
            reset_election_timer();
            return;  // non-voters (joining or removed) never campaign
        }
        ++term_;
        vote_ = config_.id;
        role_ = Role::candidate;
        leader_ = kNoNode;
        votes_ = {config_.id};
        progress_.clear();
        reset_election_timer();
        if (votes_.size() >= majority_) {
            become_leader();
            return;
        }
        for (const NodeId peer : voters_) {
            if (peer == config_.id) {
                continue;
            }
            Message m;
            m.type = MessageType::request_vote;
            m.to = peer;
            m.last_log_index = log_.last_index();
            m.last_log_term = log_.last_term();
            send(std::move(m));
        }
    }

    void become_leader() {
        role_ = Role::leader;
        leader_ = config_.id;
        heartbeat_elapsed_ = 0;
        election_elapsed_ = 0;
        progress_.clear();
        for (const NodeId peer : voters_) {
            Progress p;
            p.next = log_.last_index() + 1;
            p.match = peer == config_.id ? log_.last_index() : 0;
            p.probing = peer != config_.id;
            progress_[peer] = p;
        }
        // A no-op in the new term lets earlier-term entries commit (Raft §5.4.2, §8).
        LogEntry noop;
        noop.type = EntryType::noop;
        append_local(std::move(noop));
        broadcast_append(/*heartbeat=*/true);
    }

    // --- leader: replication -------------------------------------------------------------------
    void send_snapshot(NodeId peer, Progress& p) {
        if (p.snapshot_wait > 0) {
            return;
        }
        Message m;
        m.type = MessageType::install_snapshot;
        m.to = peer;
        m.snapshot = log_.snapshot();
        send(std::move(m));
        p.snapshot_wait = config_.election_ticks;
        p.probing = true;
    }

    void send_append(NodeId peer, bool allow_empty) {
        Progress& p = progress_[peer];
        if (p.next <= log_.snapshot_index()) {
            send_snapshot(peer, p);  // the entries it needs were compacted away
            return;
        }
        if (p.probing && p.paused && !allow_empty) {
            return;
        }
        Message m;
        m.type = MessageType::append_entries;
        m.to = peer;
        m.prev_log_index = p.next - 1;
        m.prev_log_term = *log_.term_at(m.prev_log_index);
        m.entries = log_.slice(p.next, log_.last_index() + 1, config_.max_entries_per_message,
                               config_.max_bytes_per_message);
        m.leader_commit = commit_;
        if (m.entries.empty() && !allow_empty) {
            return;
        }
        if (p.probing) {
            p.paused = true;
        } else if (!m.entries.empty()) {
            p.next = m.entries.back().index + 1;  // optimistic pipelining
        }
        send(std::move(m));
    }

    void broadcast_append(bool heartbeat) {
        for (const NodeId peer : voters_) {
            if (peer != config_.id) {
                send_append(peer, heartbeat);
            }
        }
    }

    bool maybe_commit() {
        std::vector<Index> matches;
        for (const NodeId voter : voters_) {
            matches.push_back(voter == config_.id ? log_.last_index() : progress_[voter].match);
        }
        std::sort(matches.begin(), matches.end(), std::greater<>());
        const Index candidate = matches[majority_ - 1];
        // Only entries of the current term are committed by counting replicas (§5.4.2).
        if (candidate > commit_ && log_.term_at(candidate) == term_) {
            commit_ = candidate;
            return true;
        }
        return false;
    }

    /// A leader that removed itself steps down once the removal is committed.
    void maybe_retire() {
        if (role_ == Role::leader && !is_voter(config_.id) && commit_ >= config_index_) {
            become_follower(term_, kNoNode);
        }
    }

    void handle_append_response(const Message& m) {
        if (!progress_.contains(m.from)) {
            return;  // no longer a member
        }
        Progress& p = progress_[m.from];
        p.recent_active = true;
        p.paused = false;
        if (m.success) {
            if (m.match_index > p.match) {
                p.match = m.match_index;
            }
            p.probing = false;
            p.next = std::max(p.next, p.match + 1);
            const bool committed = maybe_commit();
            if (committed) {
                broadcast_append(/*heartbeat=*/true);  // tell followers the new commit index
            }
            if (p.next <= log_.last_index()) {
                send_append(m.from, false);
            }
            if (committed) {
                maybe_retire();
            }
            return;
        }
        if (m.rejected_index <= p.match) {
            return;  // stale rejection of something already acknowledged
        }
        Index next = m.conflict_index;
        if (m.conflict_term != 0) {
            if (const auto last = log_.last_index_of_term(m.conflict_term)) {
                next = *last + 1;
            }
        }
        next = std::clamp<Index>(next, p.match + 1, std::max<Index>(m.rejected_index, p.match + 1));
        p.next = std::max<Index>(next, 1);
        p.probing = true;
        send_append(m.from, true);
    }

    void handle_snapshot_response(const Message& m) {
        if (!progress_.contains(m.from)) {
            return;
        }
        Progress& p = progress_[m.from];
        p.recent_active = true;
        p.paused = false;
        p.snapshot_wait = 0;
        if (m.success && m.match_index > p.match) {
            p.match = m.match_index;
        }
        p.next = std::max(p.next, p.match + 1);
        p.probing = true;
        const bool committed = maybe_commit();
        send_append(m.from, true);
        if (committed) {
            maybe_retire();
        }
    }

    // --- follower: replication -----------------------------------------------------------------
    std::error_code handle_append(const Message& m) {
        leader_ = m.from;
        election_elapsed_ = 0;
        Message r;
        r.type = MessageType::append_entries_response;
        r.to = m.from;
        if (m.prev_log_index < commit_) {
            // Everything through our commit index matches any leader's log.
            r.success = true;
            r.match_index = commit_;
            send(std::move(r));
            return {};
        }
        const std::optional<Term> prev_term = log_.term_at(m.prev_log_index);
        if (prev_term != m.prev_log_term) {
            r.success = false;
            r.rejected_index = m.prev_log_index;
            if (!prev_term) {
                r.conflict_index = log_.last_index() + 1;
            } else {
                r.conflict_term = *prev_term;
                r.conflict_index = std::max(log_.first_index_of_term(m.prev_log_index), commit_ + 1);
            }
            send(std::move(r));
            return {};
        }
        bool config_changed = false;
        for (const LogEntry& entry : m.entries) {
            if (entry.index <= log_.last_index()) {
                if (log_.term_at(entry.index) == entry.term) {
                    continue;  // already have it
                }
                if (entry.index <= commit_) {
                    return ControlErrc::invalid_state;  // would rewrite a committed entry
                }
                config_changed = config_changed || config_index_ >= entry.index;
                log_.truncate_from(entry.index);
                unstable_from_ = std::min(unstable_from_, entry.index);
            }
            config_changed = config_changed || entry.type == EntryType::config;
            log_.append(entry);
        }
        if (config_changed) {
            recompute_config();  // took effect (or was truncated away) with the log
        }
        const Index last_new = m.prev_log_index + m.entries.size();
        commit_ = std::max(commit_, std::min(m.leader_commit, last_new));
        r.success = true;
        r.match_index = last_new;
        send(std::move(r));
        return {};
    }

    void handle_install_snapshot(const Message& m) {
        leader_ = m.from;
        election_elapsed_ = 0;
        const Snapshot& snapshot = *m.snapshot;
        Message r;
        r.type = MessageType::install_snapshot_response;
        r.to = m.from;
        r.success = true;
        if (snapshot.meta.last_index <= commit_) {
            r.match_index = commit_;  // nothing new in it
            send(std::move(r));
            return;
        }
        if (log_.term_at(snapshot.meta.last_index) == snapshot.meta.last_term) {
            // Raft Figure 13, step 6: the log already holds the snapshot's last entry, so by Log
            // Matching everything through it is the leader's — keep the entries that follow it
            // and just commit through the snapshot. Installing would discard entries this node
            // may already have acknowledged: a leader whose (reordered) snapshot arrives late
            // would then hold a match index above this log, ignore every later rejection as
            // stale and never replicate to us again — and the erased acknowledgements could
            // leave a committed entry without a majority. (Found by bb-chaos storm seed 9.)
            commit_ = snapshot.meta.last_index;
            r.match_index = snapshot.meta.last_index;
            send(std::move(r));
            return;
        }
        log_.install(snapshot);
        recompute_config();
        commit_ = snapshot.meta.last_index;
        unstable_from_ = log_.last_index() + 1;  // the log is now just the snapshot
        pending_snapshot_ = snapshot;
        r.match_index = snapshot.meta.last_index;
        send(std::move(r));
    }

    // --- elections -----------------------------------------------------------------------------
    void handle_request_vote(const Message& m) {
        const bool can_vote = vote_ == kNoNode || vote_ == m.from;
        const bool grant = role_ == Role::follower && can_vote && log_up_to_date(m.last_log_term, m.last_log_index);
        if (grant) {
            vote_ = m.from;
            reset_election_timer();
        }
        Message r;
        r.type = MessageType::request_vote_response;
        r.to = m.from;
        r.vote_granted = grant;
        send(std::move(r));
    }

    /// Answers a Pre-Vote without changing term, vote or timers: granting is only a promise
    /// that a real RequestVote for m.term could succeed.
    void handle_pre_vote(const Message& m) {
        const bool heard_from_leader =
            role_ == Role::leader || (leader_ != kNoNode && election_elapsed_ < config_.election_ticks);
        const bool grant = m.term > term_ && !heard_from_leader && log_up_to_date(m.last_log_term, m.last_log_index);
        Message r;
        r.type = MessageType::pre_vote_response;
        r.from = config_.id;
        r.to = m.from;
        r.term = grant ? m.term : term_;
        r.vote_granted = grant;
        outbox_.push_back(std::move(r));
    }

    void handle_pre_vote_response(const Message& m) {
        if (!m.vote_granted) {
            if (m.term > term_) {
                become_follower(m.term, kNoNode);  // the cluster has moved on to a newer term
            }
            return;
        }
        if (role_ != Role::pre_candidate || m.term != term_ + 1 || !is_voter(m.from)) {
            return;  // stale: from an earlier round, or this node already moved on
        }
        votes_.insert(m.from);
        if (votes_.size() >= majority_) {
            become_candidate();
        }
    }

    void handle_vote_response(const Message& m) {
        if (role_ != Role::candidate || !m.vote_granted || !is_voter(m.from)) {
            return;
        }
        votes_.insert(m.from);
        if (votes_.size() >= majority_) {
            become_leader();
        }
    }

    // --- message validation --------------------------------------------------------------------
    [[nodiscard]] bool well_formed(const Message& m) const {
        // Senders need not be in our configuration: a leader may know of a membership change
        // that has not reached us yet.
        if (m.to != config_.id || m.from == config_.id || m.from == kNoNode) {
            return false;
        }
        if (m.type == MessageType::append_entries) {
            Index expect = m.prev_log_index + 1;
            Term last = m.prev_log_term;
            for (const LogEntry& e : m.entries) {
                if (e.index != expect++ || e.term < last || e.term > m.term) {
                    return false;
                }
                last = e.term;
            }
        }
        if (m.type == MessageType::install_snapshot && !m.snapshot) {
            return false;
        }
        return true;
    }

    std::error_code step(const Message& m) {
        if (!well_formed(m)) {
            return ControlErrc::invalid_argument;
        }
        // Pre-Vote traffic carries a proposed term: it never moves this node's term by itself.
        if (m.type == MessageType::pre_vote) {
            handle_pre_vote(m);
            return {};
        }
        if (m.type == MessageType::pre_vote_response) {
            handle_pre_vote_response(m);
            return {};
        }
        if (m.term > term_) {
            const bool in_lease = config_.leader_stickiness && leader_ != kNoNode &&
                                  election_elapsed_ < config_.election_ticks;
            if (m.type == MessageType::request_vote && in_lease) {
                return {};  // a live leader exists: ignore the disruptive candidate (§4.2.3)
            }
            const bool from_leader =
                m.type == MessageType::append_entries || m.type == MessageType::install_snapshot;
            become_follower(m.term, from_leader ? m.from : kNoNode);
        } else if (m.term < term_) {
            // Tell stale leaders and candidates about the newer term; drop stale responses.
            if (m.type == MessageType::append_entries) {
                Message r;
                r.type = MessageType::append_entries_response;
                r.to = m.from;
                r.rejected_index = m.prev_log_index;
                send(std::move(r));
            } else if (m.type == MessageType::request_vote) {
                Message r;
                r.type = MessageType::request_vote_response;
                r.to = m.from;
                send(std::move(r));
            } else if (m.type == MessageType::install_snapshot) {
                Message r;
                r.type = MessageType::install_snapshot_response;
                r.to = m.from;
                send(std::move(r));
            }
            return {};
        }

        switch (m.type) {
            case MessageType::request_vote: handle_request_vote(m); return {};
            case MessageType::request_vote_response: handle_vote_response(m); return {};
            case MessageType::append_entries:
                if (role_ == Role::leader) {
                    return {};  // another leader in our term cannot exist; ignore
                }
                if (role_ == Role::candidate || role_ == Role::pre_candidate) {
                    become_follower(term_, m.from);
                }
                return handle_append(m);
            case MessageType::install_snapshot:
                if (role_ == Role::leader) {
                    return {};
                }
                if (role_ == Role::candidate || role_ == Role::pre_candidate) {
                    become_follower(term_, m.from);
                }
                handle_install_snapshot(m);
                return {};
            case MessageType::append_entries_response:
                if (role_ == Role::leader) {
                    handle_append_response(m);
                }
                return {};
            case MessageType::install_snapshot_response:
                if (role_ == Role::leader) {
                    handle_snapshot_response(m);
                }
                return {};
            case MessageType::pre_vote:
            case MessageType::pre_vote_response:
                return {};  // handled before the term checks above
        }
        return ControlErrc::invalid_argument;
    }

    // --- clock ---------------------------------------------------------------------------------
    void tick() {
        if (role_ == Role::leader) {
            for (auto& [peer, p] : progress_) {
                if (p.snapshot_wait > 0) {
                    --p.snapshot_wait;
                }
            }
            if (++heartbeat_elapsed_ >= config_.heartbeat_ticks) {
                heartbeat_elapsed_ = 0;
                for (auto& [peer, p] : progress_) {
                    p.paused = false;  // a heartbeat re-probes a silent follower
                }
                broadcast_append(/*heartbeat=*/true);
            }
            if (++election_elapsed_ >= config_.election_ticks) {
                election_elapsed_ = 0;
                if (config_.check_quorum) {
                    std::size_t active = is_voter(config_.id) ? 1 : 0;
                    for (auto& [peer, p] : progress_) {
                        if (peer != config_.id && p.recent_active && is_voter(peer)) {
                            ++active;
                        }
                        p.recent_active = false;
                    }
                    if (active < majority_) {
                        become_follower(term_, kNoNode);  // partitioned away: stop accepting writes
                    }
                }
            }
            return;
        }
        if (++election_elapsed_ >= randomized_timeout_) {
            if (config_.pre_vote) {
                become_pre_candidate();
            } else {
                become_candidate();
            }
        }
    }
};

// ----------------------------------------------------------------------------------------------
// RaftNode
// ----------------------------------------------------------------------------------------------

namespace {

std::error_code validate_config(const RaftConfig& config) {
    if (config.id == kNoNode || config.voters.empty() || config.election_ticks < 2 || config.heartbeat_ticks < 1 ||
        config.heartbeat_ticks >= config.election_ticks || config.max_entries_per_message == 0) {
        return ControlErrc::invalid_argument;
    }
    std::set<NodeId> unique(config.voters.begin(), config.voters.end());
    if (unique.size() != config.voters.size() || unique.contains(kNoNode)) {
        return ControlErrc::invalid_argument;
    }
    return {};
}

}  // namespace

RaftNode::RaftNode(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
RaftNode::~RaftNode() = default;

std::error_code RaftNode::create(const RaftConfig& config, std::unique_ptr<RaftNode>& out) {
    return restart(config, PersistentState{}, out);
}

std::error_code RaftNode::restart(const RaftConfig& config, const PersistentState& state,
                                  std::unique_ptr<RaftNode>& out) {
    if (std::error_code ec = validate_config(config)) {
        return ec;
    }
    Snapshot snapshot = state.snapshot.value_or(Snapshot{});
    Index expect = snapshot.meta.last_index + 1;
    Term last_term = snapshot.meta.last_term;
    for (const LogEntry& entry : state.entries) {
        if (entry.index != expect++ || entry.term < last_term || entry.term > state.hard_state.term) {
            return ControlErrc::invalid_state;
        }
        last_term = entry.term;
    }
    const Index last_index = expect - 1;
    // The vote may name any node: membership can change, so it is not checked against voters.
    if (state.hard_state.commit > last_index || snapshot.meta.last_term > state.hard_state.term) {
        return ControlErrc::invalid_state;
    }
    auto impl = std::make_unique<Impl>(config);
    impl->log_.reset(std::move(snapshot), state.entries);
    impl->term_ = state.hard_state.term;
    impl->vote_ = state.hard_state.voted_for;
    impl->commit_ = std::max(state.hard_state.commit, impl->log_.snapshot_index());
    impl->applied_ = impl->log_.snapshot_index();  // the host restores its snapshot itself
    impl->unstable_from_ = impl->log_.last_index() + 1;
    impl->recompute_config();
    impl->emitted_hard_state_ = impl->hard_state();
    out.reset(new RaftNode(std::move(impl)));
    return {};
}

void RaftNode::tick() { impl_->tick(); }

std::error_code RaftNode::step(const Message& message) { return impl_->step(message); }

void RaftNode::campaign() {
    if (impl_->role_ != Role::leader) {
        impl_->become_candidate();
    }
}

std::error_code RaftNode::propose(std::span<const std::byte> data, Index* index) {
    if (impl_->role_ != Role::leader) {
        return ControlErrc::not_leader;
    }
    LogEntry entry;
    entry.type = EntryType::normal;
    entry.data.assign(data.begin(), data.end());
    impl_->append_local(std::move(entry));
    if (index != nullptr) {
        *index = impl_->log_.last_index();
    }
    impl_->broadcast_append(/*heartbeat=*/false);
    return {};
}

std::error_code RaftNode::propose_membership(std::vector<Member> members, Index* index) {
    Impl& s = *impl_;
    if (s.role_ != Role::leader) {
        return ControlErrc::not_leader;
    }
    std::set<NodeId> next;
    for (const Member& m : members) {
        if (m.id == kNoNode || !next.insert(m.id).second) {
            return ControlErrc::invalid_argument;
        }
    }
    const std::set<NodeId> current(s.voters_.begin(), s.voters_.end());
    std::size_t differences = 0;
    for (const NodeId id : next) {
        if (!current.contains(id)) {
            ++differences;
        }
    }
    for (const NodeId id : current) {
        if (!next.contains(id)) {
            ++differences;
        }
    }
    if (next.empty() || differences != 1) {
        return ControlErrc::invalid_argument;  // exactly one voter added or removed
    }
    // One change at a time, and only after this leader committed an entry of its own term.
    if (s.config_index_ > s.commit_ || s.log_.term_at(s.commit_) != s.term_) {
        return ControlErrc::membership_busy;
    }
    LogEntry entry;
    entry.type = EntryType::config;
    entry.data = encode_members(members);
    s.append_local(std::move(entry));
    if (index != nullptr) {
        *index = s.log_.last_index();
    }
    s.broadcast_append(/*heartbeat=*/false);
    s.maybe_retire();
    return {};
}

bool RaftNode::has_ready() const {
    const Impl& s = *impl_;
    return s.hard_state() != s.emitted_hard_state_ || s.pending_snapshot_ || s.unstable_from_ <= s.log_.last_index() ||
           s.commit_ > s.applied_ || !s.outbox_.empty();
}

Ready RaftNode::take_ready() {
    Impl& s = *impl_;
    Ready ready;
    if (s.hard_state() != s.emitted_hard_state_) {
        ready.hard_state = s.hard_state();
        s.emitted_hard_state_ = *ready.hard_state;
    }
    if (s.pending_snapshot_) {
        ready.snapshot = std::move(*s.pending_snapshot_);
        s.pending_snapshot_.reset();
        s.applied_ = std::max(s.applied_, ready.snapshot->meta.last_index);
    }
    const Index first_unstable = std::max(s.unstable_from_, s.log_.first_index());
    if (first_unstable <= s.log_.last_index()) {
        ready.entries = s.log_.slice(first_unstable, s.log_.last_index() + 1, SIZE_MAX, SIZE_MAX);
    }
    s.unstable_from_ = s.log_.last_index() + 1;
    if (s.commit_ > s.applied_) {
        ready.committed_entries = s.log_.slice(s.applied_ + 1, s.commit_ + 1, SIZE_MAX, SIZE_MAX);
        s.applied_ = s.commit_;
    }
    ready.messages = std::move(s.outbox_);
    s.outbox_.clear();
    return ready;
}

std::error_code RaftNode::compact(Index index, std::vector<std::byte> snapshot_data, Snapshot* out) {
    Impl& s = *impl_;
    if (index <= s.log_.snapshot_index()) {
        return ControlErrc::compacted;
    }
    if (index > s.applied_ || index > s.log_.last_index()) {
        return ControlErrc::unavailable;
    }
    Index config_at = 0;
    std::vector<Member> members = s.config_at(index, config_at);
    s.log_.compact(index, std::move(snapshot_data), std::move(members));
    if (out != nullptr) {
        *out = s.log_.snapshot();
    }
    return {};
}

RaftStatus RaftNode::status() const {
    const Impl& s = *impl_;
    RaftStatus st;
    st.id = s.config_.id;
    st.role = s.role_;
    st.term = s.term_;
    st.leader = s.leader_;
    st.commit = s.commit_;
    st.applied = s.applied_;
    st.first_index = s.log_.first_index();
    st.last_index = s.log_.last_index();
    st.snapshot_index = s.log_.snapshot_index();
    st.election_timeout = s.randomized_timeout_;
    st.members = s.members_;
    st.config_index = s.config_index_;
    return st;
}

NodeId RaftNode::id() const noexcept { return impl_->config_.id; }
Role RaftNode::role() const noexcept { return impl_->role_; }
Term RaftNode::term() const noexcept { return impl_->term_; }
NodeId RaftNode::leader() const noexcept { return impl_->leader_; }

std::error_code RaftNode::entries(Index lo, Index hi, std::vector<LogEntry>& out) const {
    const Impl& s = *impl_;
    if (lo <= s.log_.snapshot_index()) {
        return ControlErrc::compacted;
    }
    if (hi < lo || hi > s.log_.last_index() + 1) {
        return ControlErrc::unavailable;
    }
    out = s.log_.slice(lo, hi, SIZE_MAX, SIZE_MAX);
    return {};
}

}  // namespace blackbox::control
