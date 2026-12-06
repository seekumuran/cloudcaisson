#include "blackbox/sched/orchestrator.hpp"

namespace blackbox::sched {

void Orchestrator::add_node(NodeSpec node) {
    const std::lock_guard lock(mutex_);
    scheduler_.upsert_node(std::move(node));
}

std::vector<Change> Orchestrator::deploy(std::vector<Workload> workloads) {
    const std::lock_guard lock(mutex_);
    scheduler_.set_workloads(std::move(workloads));
    return scheduler_.schedule();
}

void Orchestrator::node_failed(NodeId node) {
    std::function<void(const FailoverRecord&)> callback;
    FailoverRecord record;
    {
        const std::lock_guard lock(mutex_);
        const auto health = scheduler_.health(node);
        if (!health || *health == NodeHealth::failed) {
            return;
        }
        record.node = node;
        record.report = scheduler_.fail_node(node);
        record.committed_at = std::chrono::steady_clock::now();
        failovers_.push_back(record);
        callback = on_failover_;
    }
    if (callback) {
        callback(record);
    }
}

void Orchestrator::node_recovered(NodeId node) {
    const std::lock_guard lock(mutex_);
    const auto health = scheduler_.health(node);
    if (!health || *health == NodeHealth::ready) {
        return;
    }
    scheduler_.set_health(node, NodeHealth::ready);
    static_cast<void>(scheduler_.schedule());
}

std::function<void(const control::SwimEvent&)> Orchestrator::swim_handler() {
    return [this](const control::SwimEvent& event) {
        switch (event.kind) {
            case control::SwimEvent::Kind::failed:
            case control::SwimEvent::Kind::left: node_failed(event.id); break;
            case control::SwimEvent::Kind::joined:
            case control::SwimEvent::Kind::recovered: node_recovered(event.id); break;
            case control::SwimEvent::Kind::suspected:
            case control::SwimEvent::Kind::evicted:
            case control::SwimEvent::Kind::telemetry: break;
        }
    };
}

void Orchestrator::on_failover(std::function<void(const FailoverRecord&)> callback) {
    const std::lock_guard lock(mutex_);
    on_failover_ = std::move(callback);
}

std::map<InstanceKey, NodeId> Orchestrator::assignments() const {
    const std::lock_guard lock(mutex_);
    return scheduler_.assignments();
}

std::vector<Unplaced> Orchestrator::unplaced() const {
    const std::lock_guard lock(mutex_);
    return scheduler_.unplaced();
}

std::vector<FailoverRecord> Orchestrator::failovers() const {
    const std::lock_guard lock(mutex_);
    return failovers_;
}

std::vector<std::string> Orchestrator::violations() const {
    const std::lock_guard lock(mutex_);
    return scheduler_.violations();
}

std::optional<NodeHealth> Orchestrator::health(NodeId node) const {
    const std::lock_guard lock(mutex_);
    return scheduler_.health(node);
}

}  // namespace blackbox::sched
