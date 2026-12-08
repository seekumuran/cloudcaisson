#pragma once

// The deterministic chaos simulation: a Raft-replicated, idempotent bank driven by a durable
// saga worker, run through a fault plan (plan.hpp) on one thread with simulated time.
//
// Processes (each with its own SimDisk, FailPointSet and power-loss model):
//   * raft nodes 1..N — the REAL bb-control RaftNode and RaftWal, hosted exactly as a
//     production host must (persist the Ready, then send, then apply), replicating a bank:
//       F|key|account|delta   apply a forward effect once per key (dedup), unless fenced;
//       R|key|account|delta   revoke key's forward effect once: if it was applied, apply the
//                             inverse; if not, fence the key so a late forward is refused.
//   * the worker — the REAL bb-saga SagaEngine on its own disk, running "transfer" sagas
//     (debit → credit → confirm; confirm rejects a planned fraction, which compensates
//     credit then debit). Steps are at-least-once: an action asks a reachable node whether
//     its key is already applied, and otherwise proposes the command to a reachable leader
//     (the request travels the simulated network: delayed, dropped, duplicated) and retries
//     with backoff. Forward steps give up after a bounded budget and are compensated; a late
//     forward that commits after its revoke is refused by the bank's fence.
//   * the network — per-message delay, drops, duplicates (so reordering), partitions,
//     one-way link cuts and isolation.
//
// After the fault phase everything is healed and restarted and the system must settle:
// every saga terminal, every node converged.
//
// Checked continuously and at the end (the trace lets python/chaos re-check independently):
//   election_safety        at most one leader per term;
//   state_machine_safety   every node's bank hash after applying index i is identical;
//   leader_completeness    a new leader holds every entry applied anywhere;
//   durability             nothing applied anywhere is missing from the final state;
//   convergence            all nodes end with identical state;
//   liveness               the settle phase reaches quiescence with every saga terminal;
//   exactly_once           no effect key appears twice in the bank's ledger;
//   saga_atomicity         completed sagas moved money once; compensated sagas net to zero;
//   conservation           the total balance never changes;
//   protocol_error         a RaftNode rejected a message or failed to restart.

#include "blackbox/chaos/plan.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace blackbox::chaos {

struct ChaosViolation {
    std::string code;
    std::string detail;
    std::uint64_t tick{0};
};

struct ChaosStats {
    std::uint64_t ticks{0};         ///< Total ticks run (fault phase + settle).
    std::uint64_t settle_ticks{0};  ///< Ticks the settle phase needed.
    bool settled{false};
    std::uint64_t messages_sent{0};
    std::uint64_t messages_delivered{0};
    std::uint64_t messages_dropped{0};
    std::uint64_t messages_duplicated{0};
    std::uint64_t messages_blocked{0};  ///< Lost to partitions, cut links or down receivers.
    std::uint64_t leaders_elected{0};   ///< Terms that had a leader.
    /// Live leaders that stopped leading (deposed by a higher term, or check-quorum); crashes
    /// are not counted.
    std::uint64_t leader_stepdowns{0};
    std::uint64_t max_concurrent_leaders{0};
    std::uint64_t split_brain_ticks{0};  ///< Ticks with more than one node believing it leads.
    std::uint64_t node_crashes{0};
    std::uint64_t worker_crashes{0};
    std::uint64_t restarts{0};
    std::uint64_t failpoints_fired{0};
    std::uint64_t disk_write_errors{0};
    std::uint64_t disk_sync_errors{0};
    std::uint64_t power_losses{0};
    std::uint64_t lost_bytes{0};
    std::uint64_t torn_tail_bytes{0};
    std::uint64_t snapshots_sent{0};
    std::uint64_t compactions{0};
    std::uint64_t proposals{0};
    std::uint64_t commit_index{0};
    std::uint64_t sagas_completed{0};
    std::uint64_t sagas_compensated{0};
    std::uint64_t saga_attempts{0};  ///< Step actions + compensations run (across restarts).
    /// Forward commands that committed after their step was abandoned and revoked, and were
    /// refused by the bank's fence (each would otherwise have moved money twice or leaked it).
    std::uint64_t late_forwards_fenced{0};
};

struct ChaosResult {
    std::vector<ChaosViolation> violations;  ///< The first 64 found, in order.
    std::uint64_t violation_count{0};
    ChaosStats stats;
    /// JSON lines: every event, then one "summary" line (which carries the digest).
    std::vector<std::string> trace;
    /// SHA-256 (hex) of the trace lines before the summary, joined by '\n'.
    std::string digest;

    [[nodiscard]] bool ok() const noexcept { return violation_count == 0; }
};

[[nodiscard]] ChaosResult run_chaos(const ChaosPlan& plan);

}  // namespace blackbox::chaos
