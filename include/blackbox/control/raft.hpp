#pragma once

// bb-control: a decoupled Raft consensus state machine (Ongaro & Ousterhout, "In Search of an
// Understandable Consensus Algorithm", and the Raft thesis).
//
// "Decoupled" means the core does no I/O, owns no threads and reads no clock. The host drives
// it with three inputs:
//   * tick()           — one logical clock tick (elections and heartbeats are counted in ticks);
//   * step(message)    — a message from a peer;
//   * propose(data)    — a client command (leader only);
// and drains its outputs with take_ready(), handling each Ready strictly in this order:
//   1. persist, durably and in this order: `hard_state` (term, vote, commit); `snapshot`, which
//      replaces the entire persisted log; then `entries`, which replace any persisted entries
//      at the same or higher indexes;
//   2. send `messages` (only now: a vote or an acknowledgement must never outrun the disk);
//   3. apply `snapshot` (if any) and then `committed_entries`, in order, to the state machine.
// Because every Ready is persisted before its messages leave, a leader's own entries are
// durable before any follower can acknowledge them.
//
// Protocol features:
//   * randomized election timeouts in [election_ticks, 2 * election_ticks) per term;
//   * leader election with the up-to-date-log voting restriction (§5.4.1), one vote per term;
//   * AppendEntries replication with optimistic pipelining, the consistency check, conflict
//     truncation and fast backtracking by conflict term (thesis §5.3);
//   * commit advancement only through entries of the leader's current term (§5.4.2), helped by
//     a no-op entry appended on election;
//   * log compaction: compact() folds a prefix into a host-provided snapshot; followers whose
//     next entry was compacted away receive InstallSnapshot;
//   * check-quorum: a leader that has not heard from a majority for an election timeout steps
//     down; followers that heard from a live leader within the minimum election timeout ignore
//     disruptive RequestVotes (thesis §4.2.3);
//   * Pre-Vote (thesis §9.6, RaftConfig::pre_vote): a node whose election timeout fires first
//     becomes a pre-candidate and asks the voters whether they *would* vote for it in term + 1,
//     changing neither its own term or vote nor theirs. Voters grant only if that term is
//     newer than theirs, the candidate's log is up to date, and they have not heard from a
//     leader within the base election timeout. Only after a majority of grants does it start a
//     real election. A node that was partitioned away (and timed out over and over) therefore
//     cannot depose a healthy leader with an inflated term when it rejoins.
//
// Membership changes (thesis §4.1–4.3, single-server changes): propose_membership() appends a
// `config` entry listing the new members, which must differ from the current configuration by
// exactly one voter. A configuration takes effect on every node as soon as its entry is in
// that node's log (committed or not) and reverts if the entry is truncated. Because any two
// configurations one server apart share a majority, two leaders can never be elected by
// disjoint quorums. Safety rules enforced here:
//   * one change at a time: a new change waits until the previous config entry commits;
//   * a new leader must commit an entry of its own term before changing membership (the 2015
//     fix to single-server changes: otherwise an uncommitted change from an old term and a new
//     one could form disjoint majorities);
//   * a leader that removes itself keeps replicating, without counting itself, until the
//     change commits, then steps down;
//   * a node that is not a voter in its current configuration never campaigns.
// A brand-new node joins with `voters` naming the existing cluster (not itself): it stays a
// passive non-voter until the leader's config entry naming it reaches its log.

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <system_error>
#include <type_traits>
#include <vector>

namespace blackbox::control {

using NodeId = std::uint64_t;
using Term = std::uint64_t;
using Index = std::uint64_t;

inline constexpr NodeId kNoNode = 0;

enum class ControlErrc {
    invalid_argument = 1,
    not_leader,        ///< propose() on a follower or candidate.
    invalid_state,     ///< Restart state is inconsistent (gaps, commit past the log, …).
    compacted,         ///< The requested index is already folded into the snapshot.
    unavailable,       ///< The requested index is not in the log, or not yet applied.
    membership_busy,   ///< A membership change is pending, or the leader has not committed in its term yet.
    proposal_dropped,  ///< A different entry was committed at the proposal's index (leadership changed).
};

[[nodiscard]] const std::error_category& control_category() noexcept;
[[nodiscard]] std::error_code make_error_code(ControlErrc code) noexcept;

enum class EntryType : std::uint8_t {
    normal,  ///< A client command.
    noop,    ///< Appended by a new leader to commit entries of earlier terms.
    config,  ///< A membership change: data is encode_members() of the new configuration.
};

/// A cluster member. Raft itself only uses the id; the address is carried for the host's
/// transport (so new members' addresses replicate with the change that adds them).
struct Member {
    NodeId id{kNoNode};
    std::string address;
    friend bool operator==(const Member&, const Member&) = default;
};

[[nodiscard]] std::vector<std::byte> encode_members(std::span<const Member> members);
/// invalid_argument unless the bytes hold at least one member with unique, non-zero ids.
std::error_code decode_members(std::span<const std::byte> bytes, std::vector<Member>& out);

struct LogEntry {
    Term term{0};
    Index index{0};
    EntryType type{EntryType::normal};
    std::vector<std::byte> data;
    friend bool operator==(const LogEntry&, const LogEntry&) = default;
};

struct SnapshotMeta {
    Index last_index{0};
    Term last_term{0};
    std::vector<Member> members;  ///< The configuration as of last_index.
    friend bool operator==(const SnapshotMeta&, const SnapshotMeta&) = default;
};

struct Snapshot {
    SnapshotMeta meta;
    std::vector<std::byte> data;  ///< The host's state machine image at meta.last_index.
    friend bool operator==(const Snapshot&, const Snapshot&) = default;
};

struct HardState {
    Term term{0};
    NodeId voted_for{kNoNode};
    Index commit{0};
    friend bool operator==(const HardState&, const HardState&) = default;
};

enum class MessageType : std::uint8_t {
    request_vote,
    request_vote_response,
    append_entries,
    append_entries_response,
    install_snapshot,
    install_snapshot_response,
    pre_vote,           ///< term = the term the sender would campaign in (its term + 1)
    pre_vote_response,  ///< term = that proposed term if granted, else the responder's term
};

[[nodiscard]] const char* to_string(MessageType type) noexcept;

/// One RPC. Fields not used by `type` stay at their defaults.
struct Message {
    MessageType type{MessageType::append_entries};
    NodeId from{kNoNode};
    NodeId to{kNoNode};
    Term term{0};
    // request_vote / pre_vote
    Index last_log_index{0};
    Term last_log_term{0};
    // request_vote_response / pre_vote_response
    bool vote_granted{false};
    // append_entries
    Index prev_log_index{0};
    Term prev_log_term{0};
    std::vector<LogEntry> entries;
    Index leader_commit{0};
    // append_entries_response / install_snapshot_response
    bool success{false};
    Index match_index{0};     ///< success: the follower's log matches the leader's through here.
    Index rejected_index{0};  ///< failure: the prev_log_index that failed the check.
    Index conflict_index{0};  ///< failure: where the leader should retry (fast backtracking).
    Term conflict_term{0};    ///< failure: the follower's term at rejected_index (0 if absent).
    // install_snapshot
    std::optional<Snapshot> snapshot;
    friend bool operator==(const Message&, const Message&) = default;
};

enum class Role : std::uint8_t {
    follower,
    candidate,
    leader,
    pre_candidate,  ///< Collecting Pre-Votes; term and vote unchanged (see the file comment).
};

[[nodiscard]] const char* to_string(Role role) noexcept;

struct RaftConfig {
    NodeId id{kNoNode};
    /// The bootstrap configuration: every initial voter. Includes this node when it founds the
    /// cluster; excludes it when it joins an existing one (see the file comment).
    std::vector<NodeId> voters;
    /// Base election timeout; each wait is drawn uniformly from [election_ticks, 2*election_ticks).
    int election_ticks{10};
    /// Ticks between leader heartbeats; must be below election_ticks.
    int heartbeat_ticks{1};
    std::size_t max_entries_per_message{64};
    std::size_t max_bytes_per_message{1u << 20};
    /// Seeds the election-timeout randomization (0: std::random_device).
    std::uint64_t seed{0};
    /// Followers that heard from the leader within election_ticks ignore RequestVote.
    bool leader_stickiness{true};
    /// Leaders step down after an election timeout without hearing from a majority.
    bool check_quorum{true};
    /// Run a Pre-Vote round before every timeout-triggered election (thesis §9.6).
    bool pre_vote{true};
};

/// What a node persisted, handed back to restart().
struct PersistentState {
    HardState hard_state;
    std::optional<Snapshot> snapshot;
    std::vector<LogEntry> entries;  ///< Contiguous, starting right after the snapshot (or at 1).
};

/// The outputs of a batch of inputs; see the file comment for the handling order.
struct Ready {
    std::optional<HardState> hard_state;
    std::optional<Snapshot> snapshot;
    std::vector<LogEntry> entries;
    std::vector<LogEntry> committed_entries;
    std::vector<Message> messages;

    [[nodiscard]] bool empty() const noexcept {
        return !hard_state && !snapshot && entries.empty() && committed_entries.empty() && messages.empty();
    }
};

struct RaftStatus {
    NodeId id{kNoNode};
    Role role{Role::follower};
    Term term{0};
    NodeId leader{kNoNode};
    Index commit{0};
    Index applied{0};  ///< Last index handed out for applying (committed_entries or snapshot).
    Index first_index{1};
    Index last_index{0};
    Index snapshot_index{0};
    int election_timeout{0};  ///< The current randomized timeout, in ticks.
    std::vector<Member> members;  ///< The current configuration (addresses empty for bootstrap members).
    Index config_index{0};        ///< Log index of the config entry in force (0: bootstrap or snapshot).
};

class RaftNode {
public:
    /// A brand-new member with an empty log.
    static std::error_code create(const RaftConfig& config, std::unique_ptr<RaftNode>& out);
    /// A member restarting from what it persisted.
    static std::error_code restart(const RaftConfig& config, const PersistentState& state,
                                   std::unique_ptr<RaftNode>& out);
    ~RaftNode();
    RaftNode(const RaftNode&) = delete;
    RaftNode& operator=(const RaftNode&) = delete;

    void tick();
    /// Handles a message addressed to this node. invalid_argument for a malformed message
    /// (wrong recipient, unknown sender, entries with broken indexes); otherwise stale and
    /// duplicate messages are absorbed silently.
    std::error_code step(const Message& message);
    /// Appends a client command (leader only). `index` receives its log index.
    std::error_code propose(std::span<const std::byte> data, Index* index = nullptr);
    /// Proposes a new configuration (leader only); see the file comment for the rules.
    std::error_code propose_membership(std::vector<Member> members, Index* index = nullptr);
    /// Starts a real election now, skipping Pre-Vote (an explicit request, e.g. a leadership
    /// hand-over); no-op for non-voters. Timeout-triggered elections run Pre-Vote first.
    void campaign();

    [[nodiscard]] bool has_ready() const;
    /// Hands over every pending output; the host must process it before the next call.
    [[nodiscard]] Ready take_ready();

    /// Folds the log through `index` (which must already be applied) into `snapshot_data`.
    /// Returns the snapshot for the host to persist in place of its entries ≤ index.
    std::error_code compact(Index index, std::vector<std::byte> snapshot_data, Snapshot* out = nullptr);

    [[nodiscard]] RaftStatus status() const;
    [[nodiscard]] NodeId id() const noexcept;
    [[nodiscard]] Role role() const noexcept;
    [[nodiscard]] Term term() const noexcept;
    [[nodiscard]] NodeId leader() const noexcept;
    /// Entries in [lo, hi) still in the log (compacted for lo ≤ snapshot index).
    std::error_code entries(Index lo, Index hi, std::vector<LogEntry>& out) const;

private:
    class Impl;
    explicit RaftNode(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

}  // namespace blackbox::control

template <>
struct std::is_error_code_enum<blackbox::control::ControlErrc> : std::true_type {};
