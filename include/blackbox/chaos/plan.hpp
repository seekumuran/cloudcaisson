#pragma once

// A fault plan: everything a chaos simulation does, as data. The same plan (and so the same
// seed) always produces the same trace, byte for byte; python/chaos generates, sweeps and
// shrinks plans and checks the traces independently.
//
// JSON form (probabilities are integer parts per million, times are simulation ticks):
//
//   {
//     "seed": 7, "nodes": 5, "ticks": 2000, "settle_ticks": 4000,
//     "election_ticks": 10, "heartbeat_ticks": 2, "compact_every": 32, "restart_delay": 25,
//     "network": {"drop_ppm": 20000, "duplicate_ppm": 5000, "min_delay": 1, "max_delay": 3},
//     "disk":    {"write_error_ppm": 0, "sync_error_ppm": 500, "torn_write_ppm": 500000,
//                 "torn_power_loss": true},
//     "sagas":   {"count": 12, "accounts": 4, "initial_balance": 1000, "fail_ppm": 250000,
//                 "first_start": 40, "start_every": 30},
//     "faults": [
//       {"at": 300, "kind": "partition", "groups": [[1, 2], [3, 4, 5, "worker"]]},
//       {"at": 500, "kind": "heal"},
//       {"at": 320, "kind": "link_down", "from": 1, "to": 3},
//       {"at": 340, "kind": "link_up", "from": 1, "to": 3},
//       {"at": 350, "kind": "isolate", "node": 2},
//       {"at": 380, "kind": "partition_leader", "minority": 2, "worker": "minority"},
//       {"at": 390, "kind": "crash_leader", "restart_after": 40},
//       {"at": 400, "kind": "crash", "node": 3},
//       {"at": 450, "kind": "restart", "node": 3},
//       {"at": 410, "kind": "crash", "node": "worker"},
//       {"at": 420, "kind": "restart", "node": "worker"},
//       {"at": 600, "kind": "failpoint", "node": "worker", "point": "saga.action.after",
//        "action": "crash", "skip": 0, "times": 1, "probability_ppm": 1000000},
//       {"at": 700, "kind": "disk", "node": 2, "write_error_ppm": 0, "sync_error_ppm": 100000},
//       {"at": 650, "kind": "network", "drop_ppm": 300000, "duplicate_ppm": 0},
//       {"at": 800, "kind": "clear_failpoints", "node": 3}
//     ],
//     "bugs": ["forget_vote"]
//   }
//
// link_down/link_up cut or restore one direction only; isolate cuts a node from everyone
// until the next heal. partition_leader splits the cluster at the moment it fires: the node
// that currently leads (highest term; the lowest live id if none leads) plus the lowest-id
// other nodes form a side of `minority` nodes (default (nodes - 1) / 2), the rest the other
// side, and the worker joins the side named by "worker" (default "majority") -- the classic
// split brain, where a deposed leader keeps leading a minority. crash_leader crashes that
// node. crash / crash_leader with "restart_after" restart the node that many ticks later. Every field is optional except "at" and "kind" of a fault; unknown keys are rejected so a
// typo cannot silently disable a fault. "bugs" deliberately break the HOST (never the Raft or
// saga code) to prove the checkers catch real safety violations:
//   lying_fsync          raft nodes' disks acknowledge fsync without persisting;
//   forget_vote          a restarted raft node forgets whom it voted for in its current term;
//   send_before_persist  a raft node sends a Ready's messages before persisting it;
//   non_idempotent_apply the replicated bank applies a duplicate command a second time.

#include "blackbox/chaos/fail_point.hpp"
#include "blackbox/chaos/sim_disk.hpp"

#include <cstdint>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace blackbox::chaos {

/// Endpoint id of the saga worker process in plans and traces ("worker" in JSON).
inline constexpr std::uint64_t kWorker = 1'000'000;

struct NetworkPlan {
    std::uint32_t drop_ppm{0};
    std::uint32_t duplicate_ppm{0};
    std::uint64_t min_delay{1};  ///< Ticks a message is in flight, drawn from [min, max].
    std::uint64_t max_delay{1};
    friend bool operator==(const NetworkPlan&, const NetworkPlan&) = default;
};

struct DiskPlan {
    SimDiskFaults faults;
    bool torn_power_loss{true};  ///< PowerLoss::torn on crashes (else clean).
    friend bool operator==(const DiskPlan&, const DiskPlan&) = default;
};

struct SagaPlan {
    std::uint32_t count{0};
    std::uint32_t accounts{4};
    std::int64_t initial_balance{1000};
    std::uint32_t fail_ppm{250'000};  ///< Sagas whose last step is rejected (→ compensation).
    std::uint64_t first_start{40};
    std::uint64_t start_every{25};
    friend bool operator==(const SagaPlan&, const SagaPlan&) = default;
};

enum class FaultKind : std::uint8_t {
    partition,
    heal,
    link_down,
    link_up,
    isolate,
    crash,
    restart,
    failpoint,
    clear_failpoints,
    disk,
    network,
    partition_leader,
    crash_leader,
};

[[nodiscard]] const char* to_string(FaultKind kind) noexcept;

struct FaultEvent {
    std::uint64_t at{0};
    FaultKind kind{FaultKind::heal};
    std::vector<std::vector<std::uint64_t>> groups;  ///< partition
    std::uint64_t node{0};                           ///< isolate/crash/restart/failpoint/disk/clear
    std::uint64_t from{0};                           ///< link_down/link_up
    std::uint64_t to{0};
    std::uint32_t minority{0};       ///< partition_leader: size of the leader's side (0: default)
    bool worker_with_leader{false};  ///< partition_leader: the worker joins the leader's side
    std::uint64_t restart_after{0};  ///< crash / crash_leader: auto-restart delay (0: stay down)
    std::string point;  ///< failpoint
    FailPointSpec spec;
    SimDiskFaults disk;          ///< disk (lying_fsync is not settable per event)
    std::uint32_t drop_ppm{0};   ///< network
    std::uint32_t duplicate_ppm{0};
};

enum class Bug : std::uint8_t {
    lying_fsync,
    forget_vote,
    send_before_persist,
    non_idempotent_apply,
};

[[nodiscard]] const char* to_string(Bug bug) noexcept;

struct ChaosPlan {
    std::uint64_t seed{1};
    std::uint32_t nodes{5};
    std::uint64_t ticks{2000};         ///< Fault phase length.
    std::uint64_t settle_ticks{4000};  ///< Max length of the fault-free settle phase.
    int election_ticks{10};
    int heartbeat_ticks{2};
    bool pre_vote{true};  ///< RaftConfig::pre_vote on every node ("pre_vote" in JSON).
    std::uint64_t compact_every{0};  ///< Compact a node's log every this many applied entries (0: never).
    std::uint64_t restart_delay{25};  ///< A fail-stopped process restarts this many ticks later.
    NetworkPlan network;
    DiskPlan disk;
    SagaPlan sagas;
    std::vector<FaultEvent> faults;
    std::set<Bug> bugs;

    [[nodiscard]] bool has(Bug bug) const { return bugs.contains(bug); }
};

/// Parses and validates a JSON plan. On failure returns invalid_plan and sets `error`.
std::error_code parse_plan(std::string_view json, ChaosPlan& out, std::string& error);

/// Every fail point compiled into the code a simulation drives (for plan validation).
[[nodiscard]] const std::vector<std::string_view>& known_fail_points();

}  // namespace blackbox::chaos
