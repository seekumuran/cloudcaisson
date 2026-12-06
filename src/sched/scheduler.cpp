#include "blackbox/sched/scheduler.hpp"

#include <algorithm>
#include <array>
#include <functional>
#include <limits>
#include <set>

namespace blackbox::sched {

namespace {

using Dims = std::array<std::uint64_t, 5>;

Dims dims(const ResourceEnvelope& e) noexcept {
    return {e.cpu_millicores, e.memory_bytes, e.vram_bytes, e.gpu_devices, e.nvme_bytes};
}

constexpr std::array<const char*, 5> kDimNames = {"cpu", "memory", "vram", "gpus", "nvme"};

/// The first dimension in which `demand` does not fit into `free`.
std::optional<std::size_t> short_dimension(const ResourceEnvelope& used, const ResourceEnvelope& demand,
                                           const ResourceEnvelope& capacity) {
    const Dims u = dims(used);
    const Dims d = dims(demand);
    const Dims c = dims(capacity);
    for (std::size_t i = 0; i < u.size(); ++i) {
        if (d[i] > 0 && (u[i] > c[i] || d[i] > c[i] - u[i])) {
            return i;
        }
    }
    return std::nullopt;
}

ResourceEnvelope minus(const ResourceEnvelope& a, const ResourceEnvelope& b) noexcept {
    ResourceEnvelope r;
    r.cpu_millicores = a.cpu_millicores - std::min(a.cpu_millicores, b.cpu_millicores);
    r.memory_bytes = a.memory_bytes - std::min(a.memory_bytes, b.memory_bytes);
    r.vram_bytes = a.vram_bytes - std::min(a.vram_bytes, b.vram_bytes);
    r.gpu_devices = a.gpu_devices - std::min(a.gpu_devices, b.gpu_devices);
    r.nvme_bytes = a.nvme_bytes - std::min(a.nvme_bytes, b.nvme_bytes);
    return r;
}

bool selector_matches(const std::map<std::string, std::string>& selector,
                      const std::map<std::string, std::string>& labels) {
    return std::all_of(selector.begin(), selector.end(), [&](const auto& entry) {
        const auto it = labels.find(entry.first);
        return it != labels.end() && it->second == entry.second;
    });
}

}  // namespace

const char* to_string(Role role) noexcept { return role == Role::active ? "active" : "standby"; }

const char* to_string(ChangeKind kind) noexcept {
    switch (kind) {
        case ChangeKind::placed: return "placed";
        case ChangeKind::moved: return "moved";
        case ChangeKind::promoted: return "promoted";
        case ChangeKind::preempted: return "preempted";
        case ChangeKind::lost: return "lost";
        case ChangeKind::removed: return "removed";
    }
    return "unknown";
}

Workload workload_of(const contracts::ServiceContract& contract) {
    Workload w;
    w.service = contract.metadata.name;
    w.demand = contracts::envelope_of(contract);
    w.replicas = contract.placement.replicas;
    w.failover = contract.failover.strategy;
    if (contract.failover.strategy == contracts::FailoverStrategy::standby && contract.failover.standby &&
        contract.failover.standby->mode != contracts::StandbyMode::cold) {
        w.standbys = contract.failover.standby->replicas;  // hot/warm standbys hold capacity
    }
    w.architecture = contract.resources.cpu.architecture;
    if (contract.resources.vram) {
        w.gpu_vendor = contract.resources.vram->vendor;
    }
    w.placement = contract.placement;
    return w;
}

// ----------------------------------------------------------------------------------------------
// Bookkeeping
// ----------------------------------------------------------------------------------------------

void Scheduler::upsert_node(NodeSpec node) {
    order_valid_ = false;  // dominant shares depend on the largest node
    NodeState& state = nodes_[node.id];
    state.spec = std::move(node);
}

void Scheduler::set_health(NodeId node, NodeHealth health) {
    const auto it = nodes_.find(node);
    if (it != nodes_.end()) {
        it->second.health = health;
    }
}

std::optional<NodeHealth> Scheduler::health(NodeId node) const {
    const auto it = nodes_.find(node);
    return it == nodes_.end() ? std::nullopt : std::optional<NodeHealth>(it->second.health);
}

void Scheduler::set_workloads(std::vector<Workload> workloads) {
    // Usage is accounted with each workload's demand, so release everything under the old
    // demands and re-account under the new ones.
    for (auto& [id, node] : nodes_) {
        node.used = ResourceEnvelope{};
    }
    workloads_ = std::move(workloads);
    order_valid_ = false;
    workload_index_.clear();
    for (std::size_t i = 0; i < workloads_.size(); ++i) {
        workload_index_.emplace(workloads_[i].service, i);
    }
    for (const auto& [key, at] : assigned_) {
        if (const Workload* w = workload(key.service)) {
            nodes_[at].used += w->demand;
        }
    }
}

const Workload* Scheduler::workload(const std::string& service) const {
    const auto it = workload_index_.find(service);
    return it == workload_index_.end() ? nullptr : &workloads_[it->second];
}

ResourceEnvelope Scheduler::used(NodeId node) const {
    const auto it = nodes_.find(node);
    return it == nodes_.end() ? ResourceEnvelope{} : it->second.used;
}

std::vector<InstanceKey> Scheduler::instances_on(NodeId node) const {
    std::vector<InstanceKey> out;
    for (const auto& [key, at] : assigned_) {
        if (at == node) {
            out.push_back(key);
        }
    }
    return out;
}

bool Scheduler::hosts_active(NodeId node, const std::string& service) const {
    const auto n = nodes_.find(node);
    if (n == nodes_.end()) {
        return false;
    }
    const auto it = n->second.services.find(service);
    return it != n->second.services.end() && it->second.active > 0;
}

bool Scheduler::hosts_any(NodeId node, const std::string& service) const {
    const auto n = nodes_.find(node);
    return n != nodes_.end() && n->second.services.contains(service);
}

void Scheduler::assign(const InstanceKey& key, NodeId node) {
    assigned_[key] = node;
    NodeState& state = nodes_[node];
    ServiceCount& count = state.services[key.service];
    (key.role == Role::active ? count.active : count.standby) += 1;
    if (const Workload* w = workload(key.service)) {
        state.used += w->demand;
    }
}

void Scheduler::unassign(const InstanceKey& key) {
    const auto it = assigned_.find(key);
    if (it == assigned_.end()) {
        return;
    }
    NodeState& node = nodes_[it->second];
    const auto count = node.services.find(key.service);
    if (count != node.services.end()) {
        (key.role == Role::active ? count->second.active : count->second.standby) -= 1;
        if (count->second.active == 0 && count->second.standby == 0) {
            node.services.erase(count);
        }
    }
    if (const Workload* w = workload(key.service)) {
        node.used = minus(node.used, w->demand);
    }
    assigned_.erase(it);
}

// ----------------------------------------------------------------------------------------------
// Constraints and scoring
// ----------------------------------------------------------------------------------------------

std::optional<std::string> Scheduler::rejects(const NodeState& node, const Workload& w, Role role,
                                              bool ignore_capacity) const {
    const NodeId id = node.spec.id;
    if (node.health != NodeHealth::ready) {
        return std::string("node not ready");
    }
    if (!ignore_capacity) {
        if (const auto dim = short_dimension(node.used, w.demand, node.spec.capacity)) {
            return std::string("insufficient ") + kDimNames[*dim];
        }
    }
    if (!selector_matches(w.placement.node_selector, node.spec.labels)) {
        return std::string("nodeSelector does not match");
    }
    if (w.architecture != contracts::CpuArchitecture::any && w.architecture != node.spec.architecture) {
        return std::string("CPU architecture");
    }
    if (w.demand.vram_bytes > 0 && w.gpu_vendor != contracts::GpuVendor::any && w.gpu_vendor != node.spec.gpu_vendor) {
        return std::string("GPU vendor");
    }
    // Spreading: standbys never share a node with their service; actives only when spread.
    if (const auto same = node.services.find(w.service); same != node.services.end()) {
        if (role == Role::standby || same->second.standby > 0 || w.placement.spread_replicas) {
            return std::string("spreadReplicas");
        }
    }
    // Required anti-affinity, in both directions.
    for (const contracts::ServiceAffinity& rule : w.placement.anti_affinity) {
        if (rule.required && hosts_any(id, rule.service)) {
            return "anti-affinity with " + rule.service;
        }
    }
    for (const auto& [service, count] : node.services) {
        if (const Workload* other = workload(service)) {
            for (const contracts::ServiceAffinity& rule : other->placement.anti_affinity) {
                if (rule.required && rule.service == w.service) {
                    return "anti-affinity from " + other->service;
                }
            }
        }
    }
    // Required affinity: next to a running instance of every target (standbys may sit next to
    // any instance of it).
    for (const contracts::ServiceAffinity& rule : w.placement.affinity) {
        if (!rule.required) {
            continue;
        }
        const bool satisfied = role == Role::active ? hosts_active(id, rule.service) : hosts_any(id, rule.service);
        if (!satisfied) {
            return "affinity with " + rule.service;
        }
    }
    return std::nullopt;
}

double Scheduler::score(const NodeState& node, const Workload& w) const {
    const Dims after = dims(node.used + w.demand);
    const Dims capacity = dims(node.spec.capacity);
    double left = 0;
    for (std::size_t i = 0; i < after.size(); ++i) {
        if (capacity[i] > 0) {
            left += static_cast<double>(capacity[i] - std::min(after[i], capacity[i])) / static_cast<double>(capacity[i]);
        }
    }
    double s = options_.strategy == Strategy::bin_pack ? left : -left;
    for (const contracts::ServiceAffinity& rule : w.placement.affinity) {
        if (!rule.required && hosts_any(node.spec.id, rule.service)) {
            s -= 2.0 * rule.weight / 100.0;
        }
    }
    for (const contracts::ServiceAffinity& rule : w.placement.anti_affinity) {
        if (!rule.required && hosts_any(node.spec.id, rule.service)) {
            s += 2.0 * rule.weight / 100.0;
        }
    }
    return s;
}

std::vector<const Workload*> Scheduler::placement_order() const {
    if (order_valid_) {
        return order_cache_;
    }
    // Affinity depth: targets (required or preferred) are placed before the services that want
    // to be next to them, so the rule has something to act on.
    std::map<std::string, int> depth;
    std::set<std::string> visiting;
    std::function<int(const Workload&)> depth_of = [&](const Workload& w) -> int {
        if (const auto it = depth.find(w.service); it != depth.end()) {
            return it->second;
        }
        if (!visiting.insert(w.service).second) {
            return 0;  // a cycle: whoever comes first is placed freely
        }
        int d = 0;
        for (const contracts::ServiceAffinity& rule : w.placement.affinity) {
            if (const Workload* target = workload(rule.service)) {
                d = std::max(d, depth_of(*target) + 1);
            }
        }
        visiting.erase(w.service);
        depth[w.service] = d;
        return d;
    };
    // Dominant share against the largest node of each dimension.
    Dims largest{};
    for (const auto& [id, node] : nodes_) {
        const Dims c = dims(node.spec.capacity);
        for (std::size_t i = 0; i < c.size(); ++i) {
            largest[i] = std::max(largest[i], c[i]);
        }
    }
    const auto dominant = [&](const Workload& w) {
        const Dims d = dims(w.demand);
        double share = 0;
        for (std::size_t i = 0; i < d.size(); ++i) {
            if (d[i] > 0) {
                share = std::max(share, largest[i] == 0 ? std::numeric_limits<double>::infinity()
                                                        : static_cast<double>(d[i]) / static_cast<double>(largest[i]));
            }
        }
        return share;
    };
    // Sort keys are computed once per workload, not once per comparison.
    struct Key {
        int depth;
        std::uint32_t priority;
        double share;
        const Workload* w;
    };
    std::vector<Key> keys;
    keys.reserve(workloads_.size());
    for (const Workload& w : workloads_) {
        keys.push_back(Key{depth_of(w), w.placement.priority, dominant(w), &w});
    }
    std::sort(keys.begin(), keys.end(), [](const Key& a, const Key& b) {
        if (a.depth != b.depth) {
            return a.depth < b.depth;
        }
        if (a.priority != b.priority) {
            return a.priority > b.priority;
        }
        if (a.share != b.share) {
            return a.share > b.share;
        }
        return a.w->service < b.w->service;
    });
    std::vector<const Workload*> order;
    order.reserve(keys.size());
    for (const Key& k : keys) {
        order.push_back(k.w);
    }
    order_cache_ = order;
    order_valid_ = true;
    return order;
}

// ----------------------------------------------------------------------------------------------
// Placement
// ----------------------------------------------------------------------------------------------

bool Scheduler::preempt_for(const InstanceKey& key, const Workload& w, std::vector<Change>& changes,
                            std::vector<InstanceKey>& requeue) {
    struct Option {
        NodeId node{0};
        std::vector<InstanceKey> victims;
        std::uint64_t cost{std::numeric_limits<std::uint64_t>::max()};
    };
    std::optional<Option> best;
    for (const auto& [id, node] : nodes_) {
        if (rejects(node, w, key.role, /*ignore_capacity=*/true)) {
            continue;
        }
        // Strictly lower-priority instances, cheapest first; never one another instance on
        // the node depends on through required affinity.
        std::vector<std::pair<InstanceKey, const Workload*>> candidates;
        for (const auto& [victim, at] : assigned_) {
            const Workload* vw = workload(victim.service);
            if (at != id || vw == nullptr || vw->placement.priority >= w.placement.priority) {
                continue;
            }
            const bool needed = std::any_of(node.services.begin(), node.services.end(), [&](const auto& entry) {
                if (entry.first == victim.service) {
                    return false;
                }
                const Workload* dependent = workload(entry.first);
                return dependent != nullptr &&
                       std::any_of(dependent->placement.affinity.begin(), dependent->placement.affinity.end(),
                                   [&](const contracts::ServiceAffinity& r) {
                                       return r.required && r.service == victim.service;
                                   });
            });
            if (!needed) {
                candidates.emplace_back(victim, vw);
            }
        }
        std::sort(candidates.begin(), candidates.end(), [](const auto& a, const auto& b) {
            if (a.second->placement.priority != b.second->placement.priority) {
                return a.second->placement.priority < b.second->placement.priority;
            }
            return a.first < b.first;
        });
        ResourceEnvelope freed = node.used;
        Option option;
        option.node = id;
        option.cost = 0;
        bool fits = !short_dimension(freed, w.demand, node.spec.capacity);
        for (const auto& [victim, vw] : candidates) {
            if (fits) {
                break;
            }
            freed = minus(freed, vw->demand);
            option.victims.push_back(victim);
            option.cost += 1000u + vw->placement.priority;  // fewest victims, then lowest priority
            fits = !short_dimension(freed, w.demand, node.spec.capacity);
        }
        if (fits && !option.victims.empty() && (!best || option.cost < best->cost)) {
            best = std::move(option);
        }
    }
    if (!best) {
        return false;
    }
    for (const InstanceKey& victim : best->victims) {
        unassign(victim);
        changes.push_back(Change{ChangeKind::preempted, victim, best->node, std::nullopt});
        requeue.push_back(victim);
    }
    return true;
}

bool Scheduler::place(const InstanceKey& key, std::vector<Change>& changes, ChangeKind kind,
                      std::optional<NodeId> from, std::vector<InstanceKey>& requeue) {
    const Workload* w = workload(key.service);
    if (w == nullptr) {
        return false;
    }
    for (int attempt = 0; attempt < 2; ++attempt) {
        const NodeState* best = nullptr;
        double best_score = 0;
        for (const auto& [id, node] : nodes_) {
            if (rejects(node, *w, key.role, false)) {
                continue;
            }
            const double s = score(node, *w);
            if (best == nullptr || s < best_score) {  // ties keep the lower node id
                best = &node;
                best_score = s;
            }
        }
        if (best != nullptr) {
            const NodeId to = best->spec.id;
            assign(key, to);
            changes.push_back(Change{kind, key, from, to});
            return true;
        }
        if (attempt == 0 && !(options_.allow_preemption && preempt_for(key, *w, changes, requeue))) {
            return false;
        }
    }
    return false;
}

void Scheduler::place_missing(std::vector<Change>& changes, std::map<InstanceKey, NodeId>& displaced_from) {
    // Drop instances nobody wants any more.
    for (auto it = assigned_.begin(); it != assigned_.end();) {
        const Workload* w = workload(it->first.service);
        const std::uint32_t count = w == nullptr ? 0 : (it->first.role == Role::active ? w->replicas : w->standbys);
        if (it->first.index >= count) {
            changes.push_back(Change{ChangeKind::removed, it->first, it->second, std::nullopt});
            const InstanceKey key = it->first;
            ++it;
            unassign(key);
        } else {
            ++it;
        }
    }
    std::vector<InstanceKey> queue;
    for (const Workload* w : placement_order()) {
        for (std::uint32_t i = 0; i < w->replicas; ++i) {
            queue.push_back(InstanceKey{w->service, Role::active, i});
        }
        for (std::uint32_t i = 0; i < w->standbys; ++i) {
            queue.push_back(InstanceKey{w->service, Role::standby, i});
        }
    }
    unplaced_.clear();
    // Preempted instances are appended and retried; each preemption evicts strictly lower
    // priorities, so this terminates.
    for (std::size_t q = 0; q < queue.size(); ++q) {
        const InstanceKey key = queue[q];
        if (assigned_.contains(key)) {
            continue;
        }
        const auto displaced = displaced_from.find(key);
        const std::optional<NodeId> from =
            displaced == displaced_from.end() ? std::nullopt : std::optional<NodeId>(displaced->second);
        const Workload* w = workload(key.service);
        if (from && w != nullptr && w->failover == contracts::FailoverStrategy::none) {
            changes.push_back(Change{ChangeKind::lost, key, from, std::nullopt});
            unplaced_.push_back(Unplaced{key, "failover strategy 'none'"});
            continue;
        }
        std::vector<InstanceKey> requeue;
        const bool placed = place(key, changes, from ? ChangeKind::moved : ChangeKind::placed, from, requeue);
        queue.insert(queue.end(), requeue.begin(), requeue.end());  // evicted victims try again
        if (placed) {
            continue;
        }
        // Explain with the most common rejection across nodes.
        std::map<std::string, int> reasons;
        for (const auto& [id, node] : nodes_) {
            if (w != nullptr) {
                if (auto reason = rejects(node, *w, key.role, false)) {
                    ++reasons[*reason];
                }
            }
        }
        std::string reason = nodes_.empty() ? "no nodes" : "no feasible node";
        int most = 0;
        for (const auto& [text, count] : reasons) {
            if (count > most) {
                most = count;
                reason = text;
            }
        }
        if (from) {
            changes.push_back(Change{ChangeKind::lost, key, from, std::nullopt});
            displaced_from.erase(key);  // reported once, even if it is queued again
        }
        // A preempted instance can be queued twice (its own slot and the requeue): one entry.
        const auto existing = std::find_if(unplaced_.begin(), unplaced_.end(),
                                           [&](const Unplaced& u) { return u.instance == key; });
        if (existing != unplaced_.end()) {
            existing->reason = reason;
        } else {
            unplaced_.push_back(Unplaced{key, reason});
        }
    }
    // Anything placed by a later retry is no longer unplaced.
    std::erase_if(unplaced_, [&](const Unplaced& u) { return assigned_.contains(u.instance); });
}

std::vector<Change> Scheduler::schedule() {
    std::vector<Change> changes;
    std::map<InstanceKey, NodeId> none;
    place_missing(changes, none);
    return changes;
}

FailoverReport Scheduler::fail_node(NodeId node) {
    const auto start = std::chrono::steady_clock::now();
    FailoverReport report;
    report.node = node;
    set_health(node, NodeHealth::failed);
    std::map<InstanceKey, NodeId> displaced;
    for (const InstanceKey& key : instances_on(node)) {
        displaced[key] = node;
        unassign(key);
    }
    report.displaced = displaced.size();
    // Promote standbys in place of displaced actives.
    for (auto it = displaced.begin(); it != displaced.end();) {
        const InstanceKey& key = it->first;
        std::optional<InstanceKey> standby;
        if (key.role == Role::active) {
            for (const auto& [candidate, at] : assigned_) {
                if (candidate.service == key.service && candidate.role == Role::standby &&
                    nodes_[at].health == NodeHealth::ready) {
                    standby = candidate;
                    break;
                }
            }
        }
        if (!standby) {
            ++it;
            continue;
        }
        const NodeId to = assigned_.at(*standby);
        unassign(*standby);
        assign(key, to);
        report.changes.push_back(Change{ChangeKind::promoted, key, node, to});
        ++report.promoted;
        it = displaced.erase(it);  // the standby slot is refilled as a fresh placement
    }
    place_missing(report.changes, displaced);
    for (const Change& c : report.changes) {
        report.rescheduled += c.kind == ChangeKind::moved ? 1 : 0;
        report.lost += c.kind == ChangeKind::lost ? 1 : 0;
    }
    report.decision_time = std::chrono::steady_clock::now() - start;
    return report;
}

// ----------------------------------------------------------------------------------------------
// Self-check
// ----------------------------------------------------------------------------------------------

std::vector<std::string> Scheduler::violations() const {
    std::vector<std::string> out;
    std::map<NodeId, ResourceEnvelope> totals;
    for (const auto& [key, at] : assigned_) {
        const Workload* w = workload(key.service);
        const auto node_it = nodes_.find(at);
        const std::string who = key.service + "/" + to_string(key.role) + "#" + std::to_string(key.index);
        if (w == nullptr || node_it == nodes_.end()) {
            out.push_back(who + ": unknown workload or node");
            continue;
        }
        const NodeState& node = node_it->second;
        totals[at] += w->demand;
        if (node.health == NodeHealth::failed) {
            out.push_back(who + ": on failed node " + std::to_string(at));
        }
        if (!selector_matches(w->placement.node_selector, node.spec.labels)) {
            out.push_back(who + ": nodeSelector");
        }
        if (w->architecture != contracts::CpuArchitecture::any && w->architecture != node.spec.architecture) {
            out.push_back(who + ": architecture");
        }
        if (w->demand.vram_bytes > 0 && w->gpu_vendor != contracts::GpuVendor::any &&
            w->gpu_vendor != node.spec.gpu_vendor) {
            out.push_back(who + ": GPU vendor");
        }
        for (const auto& [other, other_at] : assigned_) {
            if (other_at != at || other == key) {
                continue;
            }
            if (other.service == key.service &&
                (key.role == Role::standby || other.role == Role::standby || w->placement.spread_replicas)) {
                out.push_back(who + ": shares node with " + other.service + "/" + to_string(other.role));
            }
            for (const contracts::ServiceAffinity& rule : w->placement.anti_affinity) {
                if (rule.required && rule.service == other.service) {
                    out.push_back(who + ": anti-affinity with " + other.service);
                }
            }
        }
        for (const contracts::ServiceAffinity& rule : w->placement.affinity) {
            if (rule.required &&
                !(key.role == Role::active ? hosts_active(at, rule.service) : hosts_any(at, rule.service))) {
                out.push_back(who + ": affinity with " + rule.service);
            }
        }
    }
    for (const auto& [id, node] : nodes_) {
        if (!totals.contains(id) && !(node.used == ResourceEnvelope{})) {
            out.push_back("node " + std::to_string(id) + " usage bookkeeping drifted");
        }
    }
    for (const auto& [id, total] : totals) {
        const NodeState& node = nodes_.at(id);
        if (!total.fits_within(node.spec.capacity)) {
            out.push_back("node " + std::to_string(id) + " over capacity: " + total.to_string() + " > " +
                          node.spec.capacity.to_string());
        }
        if (!(total == node.used)) {
            out.push_back("node " + std::to_string(id) + " usage bookkeeping drifted");
        }
    }
    return out;
}

}  // namespace blackbox::sched
