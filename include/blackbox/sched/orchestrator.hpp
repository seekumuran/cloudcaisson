#pragma once

// Orchestrator: a thread-safe Scheduler driven by cluster membership.
//
// It owns the node inventory and the desired workloads, places them on deploy(), and reacts to
// SWIM failure detection (swim_handler()): a node declared failed (or gracefully left) is failed
// over immediately — standbys promoted, displaced instances re-placed — and a node that rejoins
// is marked ready and receives whatever could not be placed before.
//
// Recovery time objective. End to end, a failover costs
//     detection (SWIM: probe → suspicion → dead)  +  decision (Scheduler::fail_node)
// and every record keeps the decision time and the wall-clock time it was committed, so callers
// can measure the RTO from the moment a node died. The decision itself is microseconds to
// milliseconds; detection dominates and is set by the SWIM timing (protocol period, suspicion
// multiplier).

#include "blackbox/control/swim.hpp"
#include "blackbox/sched/scheduler.hpp"

#include <chrono>
#include <functional>
#include <mutex>
#include <vector>

namespace blackbox::sched {

struct FailoverRecord {
    NodeId node{0};
    std::chrono::steady_clock::time_point committed_at;
    FailoverReport report;
};

class Orchestrator {
public:
    explicit Orchestrator(SchedulerOptions options = {}) : scheduler_(options) {}

    void add_node(NodeSpec node);
    /// Sets the desired workloads and places them; returns the changes.
    std::vector<Change> deploy(std::vector<Workload> workloads);

    /// Fails the node over (ignored if unknown or already failed). Thread-safe.
    void node_failed(NodeId node);
    /// Marks the node ready again and places anything left unplaced. Thread-safe.
    void node_recovered(NodeId node);

    /// Maps SWIM events: failed / left → node_failed; joined / recovered → node_recovered.
    [[nodiscard]] std::function<void(const control::SwimEvent&)> swim_handler();
    /// Runs on every failover, on the thread that reported the failure, after it committed.
    void on_failover(std::function<void(const FailoverRecord&)> callback);

    [[nodiscard]] std::map<InstanceKey, NodeId> assignments() const;
    [[nodiscard]] std::vector<Unplaced> unplaced() const;
    [[nodiscard]] std::vector<FailoverRecord> failovers() const;
    [[nodiscard]] std::vector<std::string> violations() const;
    [[nodiscard]] std::optional<NodeHealth> health(NodeId node) const;

private:
    mutable std::mutex mutex_;
    Scheduler scheduler_;
    std::vector<FailoverRecord> failovers_;
    std::function<void(const FailoverRecord&)> on_failover_;
};

}  // namespace blackbox::sched
