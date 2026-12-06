#pragma once

// SWIM failure detection and membership gossip (Das, Gupta & Motivala, "SWIM: Scalable
// Weakly-consistent Infection-style Process Group Membership Protocol", 2002), with the
// suspicion mechanism, incarnation-number refutation and push-pull anti-entropy used by
// production systems, plus versioned node telemetry (CPU / RAM / VRAM) carried on the same
// gossip.
//
// Like RaftNode, SwimNode is decoupled: no I/O, no threads, no clock. The host calls tick()
// at a fixed rate, step() for each received message, and drains take_messages() (to send)
// and take_events() (membership changes) after every call.
//
// Failure detection, once per protocol period (protocol_period_ticks):
//   1. ping the next member in a shuffled round-robin order (every member is probed within
//      one pass, so detection time is bounded, not just expected);
//   2. no ack within ack_timeout_ticks: send ping-req to `indirect_checks` other members, who
//      ping the target on our behalf and relay its ack (routes around a lossy link);
//   3. still no ack when the period ends: mark the target *suspect* and gossip that.
// A suspect not refuted within the suspicion timeout (suspicion_multiplier × ⌈log10(n+1)⌉ ×
// protocol period) is declared *dead*. A dead member is kept as a tombstone for
// tombstone_ticks — so stale alive gossip cannot resurrect it — and then *evicted*. Death
// notices about unknown (e.g. already evicted) members are ignored, or anti-entropy between
// nodes that evicted at different moments would bounce the tombstone around forever.
// tombstone_ticks must comfortably exceed the gossip retransmit window.
//
// Refutation: a node that hears it is suspected (or declared dead) at incarnation i
// re-announces itself alive at incarnation i + 1. Precedence (the SWIM rules):
//   alive(i)   overrides alive/suspect(j)  if i > j, and dead/left(j) if i > j (rejoin)
//   suspect(i) overrides alive(j) if i >= j, suspect(j) if i > j
//   dead(i)    overrides alive/suspect(j)  if i >= j        (left(i) likewise)
//
// Dissemination: every message piggybacks up to max_updates_per_message pending updates,
// least-sent first; each is sent retransmit_multiplier × ⌈log2(n+1)⌉ times — infection-style
// spread in O(log n) periods. Every push_pull_periods periods a node also exchanges its full
// state with a random member (anti-entropy, and how joins and healed partitions converge).
// Seeds that are not currently alive members are retried every seed_retry_periods, so two
// halves of a healed partition find each other again even after evicting each other.

#include "blackbox/control/raft.hpp"  // NodeId, Member, ControlErrc

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <system_error>
#include <vector>

namespace blackbox::control {

/// A node's resource telemetry. Fixed-point / byte counts so the wire format is exact.
struct Telemetry {
    std::uint64_t version{0};          ///< Set by the owner; newer versions win.
    std::uint32_t cpu_basis_points{0};  ///< CPU utilisation, 0..10000 (= 0.00..100.00 %).
    std::uint64_t ram_used{0};
    std::uint64_t ram_total{0};
    std::uint64_t vram_used{0};
    std::uint64_t vram_total{0};
    std::uint32_t gpus{0};
    std::int64_t sampled_at_ms{0};  ///< The owner's wall clock; informational only.
    friend bool operator==(const Telemetry&, const Telemetry&) = default;
};

enum class MemberState : std::uint8_t {
    alive,
    suspect,
    dead,
    left,  ///< Left gracefully: never reported as a failure.
};

[[nodiscard]] const char* to_string(MemberState state) noexcept;

/// One membership fact, as gossiped.
struct MemberUpdate {
    NodeId id{kNoNode};
    std::string address;
    MemberState state{MemberState::alive};
    std::uint64_t incarnation{0};
    friend bool operator==(const MemberUpdate&, const MemberUpdate&) = default;
};

struct TelemetryUpdate {
    NodeId id{kNoNode};
    Telemetry telemetry;
    friend bool operator==(const TelemetryUpdate&, const TelemetryUpdate&) = default;
};

enum class SwimMessageType : std::uint8_t {
    ping,
    ack,
    ping_req,         ///< Please ping `target` and relay its ack to me.
    push_pull,        ///< Full state; the receiver merges it and answers with its own.
    push_pull_reply,
};

[[nodiscard]] const char* to_string(SwimMessageType type) noexcept;

struct SwimMessage {
    SwimMessageType type{SwimMessageType::ping};
    NodeId from{kNoNode};
    NodeId to{kNoNode};
    std::string from_address;    ///< So the host can answer senders it does not know yet.
    std::string to_address;      ///< Where the host should deliver this (set on outbound messages).
    std::uint64_t seq{0};
    NodeId target{kNoNode};      ///< ping_req: whom to probe; ack: who answered.
    std::string target_address;  ///< ping_req: where to find it.
    std::vector<MemberUpdate> updates;
    std::vector<TelemetryUpdate> telemetry;
    friend bool operator==(const SwimMessage&, const SwimMessage&) = default;
};

[[nodiscard]] std::vector<std::byte> encode_swim_message(const SwimMessage& message);
/// invalid_argument for anything malformed.
std::error_code decode_swim_message(std::span<const std::byte> bytes, SwimMessage& out);

struct SwimEvent {
    enum class Kind : std::uint8_t {
        joined,     ///< A new (or rejoined) alive member.
        suspected,
        recovered,  ///< A suspect refuted the suspicion.
        failed,     ///< Declared dead.
        left,       ///< Left gracefully.
        evicted,    ///< Tombstone expired; the member is gone from the table.
        telemetry,  ///< Newer telemetry arrived.
    };
    Kind kind{Kind::joined};
    NodeId id{kNoNode};
    std::uint64_t incarnation{0};
    friend bool operator==(const SwimEvent&, const SwimEvent&) = default;
};

[[nodiscard]] const char* to_string(SwimEvent::Kind kind) noexcept;

struct MemberInfo {
    NodeId id{kNoNode};
    std::string address;
    MemberState state{MemberState::alive};
    std::uint64_t incarnation{0};
    Telemetry telemetry;
    std::uint64_t state_since_tick{0};  ///< Local tick of the last state change.
};

struct SwimConfig {
    NodeId id{kNoNode};
    std::string address;
    int protocol_period_ticks{10};
    int ack_timeout_ticks{3};             ///< < protocol_period_ticks.
    std::size_t indirect_checks{3};
    int suspicion_multiplier{4};
    int tombstone_ticks{300};
    int retransmit_multiplier{4};
    std::size_t max_updates_per_message{16};
    int push_pull_periods{10};
    int seed_retry_periods{20};
    std::uint64_t seed{0};  ///< RNG seed (0: std::random_device).
};

struct SwimStats {
    std::uint64_t probes{0};
    std::uint64_t indirect_probes{0};
    std::uint64_t suspicions{0};      ///< Suspicions this node raised itself.
    std::uint64_t refutations{0};     ///< Times this node refuted suspicion of itself.
    std::uint64_t push_pulls{0};
    std::uint64_t messages_sent{0};
};

class SwimNode {
public:
    static std::error_code create(const SwimConfig& config, std::unique_ptr<SwimNode>& out);
    ~SwimNode();
    SwimNode(const SwimNode&) = delete;
    SwimNode& operator=(const SwimNode&) = delete;

    /// Contacts `seeds` (push-pull) now, and keeps retrying those not in the membership.
    void join(std::span<const Member> seeds);
    /// Announces a graceful departure (left at incarnation + 1). Keep ticking briefly so the
    /// announcement spreads.
    void leave();

    void tick();
    /// invalid_argument for a message not addressed to this node or from itself.
    std::error_code step(const SwimMessage& message);
    /// Updates this node's telemetry (the version is assigned here) for gossip.
    void set_telemetry(Telemetry telemetry);

    [[nodiscard]] std::vector<SwimMessage> take_messages();
    [[nodiscard]] std::vector<SwimEvent> take_events();

    /// Every known member, this node included, tombstones included.
    [[nodiscard]] std::vector<MemberInfo> members() const;
    [[nodiscard]] std::optional<MemberInfo> member(NodeId id) const;
    /// Members currently alive or suspect (this node included).
    [[nodiscard]] std::size_t live_count() const;
    [[nodiscard]] std::uint64_t incarnation() const noexcept;
    [[nodiscard]] std::uint64_t now() const noexcept;
    [[nodiscard]] SwimStats stats() const noexcept;
    /// The current suspicion timeout in ticks (it scales with cluster size).
    [[nodiscard]] int suspicion_timeout_ticks() const;

private:
    class Impl;
    explicit SwimNode(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

}  // namespace blackbox::control
