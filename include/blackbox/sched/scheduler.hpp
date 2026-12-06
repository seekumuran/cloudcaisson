#pragma once

// bb-sched: places Service Contracts onto cluster nodes and re-places them when nodes fail.
//
// Model
//   * A node offers a ResourceEnvelope (CPU millicores, memory, VRAM, GPU devices, NVMe), carries
//     labels, a CPU architecture and a GPU vendor, and is ready, cordoned (keeps what it runs,
//     takes nothing new) or failed.
//   * A workload is one Service Contract: `replicas` active instances, each needing the
//     contract's envelope, plus — for failover strategy `standby` with mode hot or warm —
//     standby instances that reserve the same capacity on other nodes. (Cold standbys reserve
//     nothing: their failover is a reschedule.)
//
// Placement (schedule())
//   Workloads are placed in a deterministic order: priority (desc), then required-affinity
//   targets before the services that need them, then dominant share (desc), then name. Each
//   instance goes to the best node that passes every hard constraint:
//     capacity in every dimension · node is ready · nodeSelector labels · CPU architecture ·
//     GPU vendor (when VRAM is requested) · spreadReplicas (no two instances of a service on
//     one node; standbys never share a node with an active instance of their service) ·
//     required anti-affinity, in both directions · required affinity (the node already runs
//     an active instance of every required target).
//   "Best" is scored per strategy — bin_pack: least normalised capacity left over afterwards
//   (best fit, multi-dimensional); spread: most left over — adjusted by soft affinity
//   (bonus per weight) and soft anti-affinity (penalty), ties broken by node id.
//   When nothing fits and preemption is on, the scheduler evicts the cheapest set of strictly
//   lower-priority instances from one feasible node and re-queues them.
//
// Stability: existing placements are kept as long as they stay valid, so schedule() only
// places what is missing; nothing is shuffled to make a plan prettier.
//
// Failover (fail_node())
//   The node's instances are displaced. For each displaced active instance that has a standby
//   on a ready node, the standby is promoted in place (no data movement, O(1)); every other
//   displaced instance — and the promoted standby's replacement standby — is placed by the
//   same algorithm, touching nothing else. Strategy `none` workloads are not re-placed. The
//   report lists every change and the time the decision took.

#include "blackbox/contracts/contract.hpp"
#include "blackbox/contracts/resolution.hpp"

#include <chrono>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace blackbox::sched {

using NodeId = std::uint64_t;
using contracts::ResourceEnvelope;

enum class NodeHealth : std::uint8_t {
    ready,
    cordoned,  ///< Keeps its instances, receives no new ones.
    failed,
};

struct NodeSpec {
    NodeId id{0};
    std::string name;
    ResourceEnvelope capacity;
    std::map<std::string, std::string> labels;
    contracts::CpuArchitecture architecture{contracts::CpuArchitecture::x86_64};
    contracts::GpuVendor gpu_vendor{contracts::GpuVendor::any};
};

struct Workload {
    std::string service;
    ResourceEnvelope demand;  ///< Per instance.
    std::uint32_t replicas{1};
    std::uint32_t standbys{0};  ///< Capacity-reserving standby instances.
    contracts::FailoverStrategy failover{contracts::FailoverStrategy::restart};
    contracts::CpuArchitecture architecture{contracts::CpuArchitecture::any};
    contracts::GpuVendor gpu_vendor{contracts::GpuVendor::any};
    contracts::Placement placement;
};

/// The workload a validated contract describes.
[[nodiscard]] Workload workload_of(const contracts::ServiceContract& contract);

enum class Role : std::uint8_t { active, standby };

[[nodiscard]] const char* to_string(Role role) noexcept;

/// One instance: replica `index` of `service` (standbys have their own index space).
struct InstanceKey {
    std::string service;
    Role role{Role::active};
    std::uint32_t index{0};
    friend auto operator<=>(const InstanceKey&, const InstanceKey&) = default;
};

struct Assignment {
    InstanceKey instance;
    NodeId node{0};
    friend bool operator==(const Assignment&, const Assignment&) = default;
};

struct Unplaced {
    InstanceKey instance;
    std::string reason;
};

enum class ChangeKind : std::uint8_t {
    placed,     ///< A new instance.
    moved,      ///< A displaced instance re-placed on another node.
    promoted,   ///< A standby became the active instance.
    preempted,  ///< Evicted for a higher-priority instance (then re-queued).
    lost,       ///< Displaced and could not be re-placed.
    removed,    ///< No longer wanted (workload removed or scaled down).
};

[[nodiscard]] const char* to_string(ChangeKind kind) noexcept;

struct Change {
    ChangeKind kind{ChangeKind::placed};
    InstanceKey instance;
    std::optional<NodeId> from;
    std::optional<NodeId> to;
};

enum class Strategy : std::uint8_t {
    bin_pack,  ///< Fill nodes tightly (fewest nodes used).
    spread,    ///< Balance load across nodes.
};

struct SchedulerOptions {
    Strategy strategy{Strategy::bin_pack};
    bool allow_preemption{true};
};

struct FailoverReport {
    NodeId node{0};
    std::size_t displaced{0};
    std::size_t promoted{0};
    std::size_t rescheduled{0};
    std::size_t lost{0};
    std::vector<Change> changes;
    std::chrono::nanoseconds decision_time{0};
};

class Scheduler {
public:
    explicit Scheduler(SchedulerOptions options = {}) : options_(options) {}

    /// Adds a node or replaces its spec (capacity changes take effect for new placements).
    void upsert_node(NodeSpec node);
    void set_health(NodeId node, NodeHealth health);
    [[nodiscard]] std::optional<NodeHealth> health(NodeId node) const;

    /// Replaces the desired workloads. Instances of removed workloads (and replicas beyond a
    /// lowered count) are removed on the next schedule().
    void set_workloads(std::vector<Workload> workloads);

    /// Places every missing instance; returns what changed.
    std::vector<Change> schedule();
    /// Marks the node failed and re-places its instances (see the file comment).
    FailoverReport fail_node(NodeId node);

    [[nodiscard]] const std::map<InstanceKey, NodeId>& assignments() const noexcept { return assigned_; }
    [[nodiscard]] const std::vector<Unplaced>& unplaced() const noexcept { return unplaced_; }
    [[nodiscard]] ResourceEnvelope used(NodeId node) const;
    [[nodiscard]] std::vector<InstanceKey> instances_on(NodeId node) const;

    /// Every hard-constraint violation in the current assignment (empty when the plan is
    /// sound). Used by tests and as a self-check.
    [[nodiscard]] std::vector<std::string> violations() const;

private:
    struct ServiceCount {
        std::uint32_t active{0};
        std::uint32_t standby{0};
    };
    struct NodeState {
        NodeSpec spec;
        NodeHealth health{NodeHealth::ready};
        ResourceEnvelope used;
        std::map<std::string, ServiceCount> services;  // instances on this node, by service
    };

    [[nodiscard]] const Workload* workload(const std::string& service) const;
    [[nodiscard]] std::vector<const Workload*> placement_order() const;
    [[nodiscard]] bool hosts_active(NodeId node, const std::string& service) const;
    [[nodiscard]] bool hosts_any(NodeId node, const std::string& service) const;
    [[nodiscard]] std::optional<std::string> rejects(const NodeState& node, const Workload& w, Role role,
                                                     bool ignore_capacity) const;
    [[nodiscard]] double score(const NodeState& node, const Workload& w) const;
    void assign(const InstanceKey& key, NodeId node);
    void unassign(const InstanceKey& key);
    bool place(const InstanceKey& key, std::vector<Change>& changes, ChangeKind kind, std::optional<NodeId> from,
               std::vector<InstanceKey>& requeue);
    bool preempt_for(const InstanceKey& key, const Workload& w, std::vector<Change>& changes,
                     std::vector<InstanceKey>& requeue);
    void place_missing(std::vector<Change>& changes, std::map<InstanceKey, NodeId>& displaced_from);

    SchedulerOptions options_;
    std::map<NodeId, NodeState> nodes_;
    std::vector<Workload> workloads_;
    std::map<std::string, std::size_t> workload_index_;
    mutable std::vector<const Workload*> order_cache_;  // placement order; cleared on any change
    mutable bool order_valid_{false};
    std::map<InstanceKey, NodeId> assigned_;
    std::vector<Unplaced> unplaced_;
};

}  // namespace blackbox::sched
