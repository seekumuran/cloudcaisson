#include "blackbox/chaos/plan.hpp"

#include "blackbox/contracts/document.hpp"

#include <algorithm>
#include <limits>
#include <string>
#include <utility>

namespace blackbox::chaos {
namespace {

using contracts::Node;
using contracts::NodeKind;

class Parser {
public:
    explicit Parser(std::string& error) : error_(error) {}

    bool fail(const std::string& path, const std::string& message) {
        if (error_.empty()) {
            error_ = path + ": " + message;
        }
        return false;
    }

    /// Rejects keys outside `allowed`.
    bool only(const Node& object, const std::string& path, std::initializer_list<std::string_view> allowed) {
        if (!object.is(NodeKind::mapping)) {
            return fail(path, "expected an object");
        }
        for (const contracts::Member& m : object.members()) {
            if (std::find(allowed.begin(), allowed.end(), m.key) == allowed.end()) {
                return fail(path + "." + m.key, "unknown key");
            }
        }
        return true;
    }

    template <typename T>
    bool unsigned_field(const Node& object, std::string_view key, const std::string& path, T& out,
                        std::uint64_t max = std::numeric_limits<T>::max()) {
        const Node* n = object.find(key);
        if (n == nullptr) {
            return true;
        }
        const std::string at = path + "." + std::string(key);
        if (!n->is(NodeKind::integer) || n->as_integer() < 0) {
            return fail(at, "expected a non-negative integer");
        }
        const auto v = static_cast<std::uint64_t>(n->as_integer());
        if (v > max) {
            return fail(at, "out of range (max " + std::to_string(max) + ")");
        }
        out = static_cast<T>(v);
        return true;
    }

    bool ppm(const Node& object, std::string_view key, const std::string& path, std::uint32_t& out) {
        return unsigned_field(object, key, path, out, 1'000'000);
    }

    bool bool_field(const Node& object, std::string_view key, const std::string& path, bool& out) {
        const Node* n = object.find(key);
        if (n == nullptr) {
            return true;
        }
        if (!n->is(NodeKind::boolean)) {
            return fail(path + "." + std::string(key), "expected a boolean");
        }
        out = n->as_bool();
        return true;
    }

    /// A process: a raft node id in [1, nodes] or "worker".
    bool endpoint(const Node& n, const std::string& path, std::uint32_t nodes, bool allow_worker, std::uint64_t& out) {
        if (n.is(NodeKind::string) && n.as_string() == "worker") {
            if (!allow_worker) {
                return fail(path, "the worker is not allowed here");
            }
            out = kWorker;
            return true;
        }
        if (!n.is(NodeKind::integer) || n.as_integer() < 1 || static_cast<std::uint64_t>(n.as_integer()) > nodes) {
            return fail(path, "expected a node id in [1, " + std::to_string(nodes) + "] or \"worker\"");
        }
        out = static_cast<std::uint64_t>(n.as_integer());
        return true;
    }

    bool endpoint_field(const Node& object, std::string_view key, const std::string& path, std::uint32_t nodes,
                        bool allow_worker, std::uint64_t& out) {
        const Node* n = object.find(key);
        if (n == nullptr) {
            return fail(path + "." + std::string(key), "required");
        }
        return endpoint(*n, path + "." + std::string(key), nodes, allow_worker, out);
    }

private:
    std::string& error_;
};

bool parse_kind(std::string_view text, FaultKind& out) {
    static constexpr FaultKind kAll[] = {FaultKind::partition,       FaultKind::heal,    FaultKind::link_down,
                                         FaultKind::link_up,         FaultKind::isolate, FaultKind::crash,
                                         FaultKind::restart,         FaultKind::failpoint,
                                         FaultKind::clear_failpoints, FaultKind::disk,   FaultKind::network,
                                         FaultKind::partition_leader, FaultKind::crash_leader};
    for (const FaultKind k : kAll) {
        if (text == to_string(k)) {
            out = k;
            return true;
        }
    }
    return false;
}

bool parse_bug(std::string_view text, Bug& out) {
    static constexpr Bug kAll[] = {Bug::lying_fsync, Bug::forget_vote, Bug::send_before_persist,
                                   Bug::non_idempotent_apply};
    for (const Bug b : kAll) {
        if (text == to_string(b)) {
            out = b;
            return true;
        }
    }
    return false;
}

bool parse_fault(Parser& p, const Node& f, const std::string& path, const ChaosPlan& plan, FaultEvent& e) {
    const Node* kind = f.find("kind");
    if (!f.is(NodeKind::mapping) || kind == nullptr || !kind->is(NodeKind::string) ||
        !parse_kind(kind->as_string(), e.kind)) {
        return p.fail(path + ".kind", "expected one of partition, heal, link_down, link_up, isolate, crash, restart, "
                                      "failpoint, clear_failpoints, disk, network, partition_leader, crash_leader");
    }
    if (f.find("at") == nullptr) {
        return p.fail(path + ".at", "required");
    }
    switch (e.kind) {
        case FaultKind::heal:
            if (!p.only(f, path, {"at", "kind"})) {
                return false;
            }
            break;
        case FaultKind::partition: {
            if (!p.only(f, path, {"at", "kind", "groups"})) {
                return false;
            }
            const Node* groups = f.find("groups");
            if (groups == nullptr || !groups->is(NodeKind::sequence) || groups->items().empty()) {
                return p.fail(path + ".groups", "expected a non-empty list of groups");
            }
            std::set<std::uint64_t> seen;
            for (std::size_t g = 0; g < groups->items().size(); ++g) {
                const Node& group = groups->items()[g];
                const std::string gpath = path + ".groups[" + std::to_string(g) + "]";
                if (!group.is(NodeKind::sequence)) {
                    return p.fail(gpath, "expected a list of endpoints");
                }
                std::vector<std::uint64_t> members;
                for (std::size_t i = 0; i < group.items().size(); ++i) {
                    std::uint64_t id = 0;
                    if (!p.endpoint(group.items()[i], gpath + "[" + std::to_string(i) + "]", plan.nodes, true, id)) {
                        return false;
                    }
                    if (!seen.insert(id).second) {
                        return p.fail(gpath, "endpoint listed in two groups");
                    }
                    members.push_back(id);
                }
                e.groups.push_back(std::move(members));
            }
            break;
        }
        case FaultKind::link_down:
        case FaultKind::link_up:
            if (!p.only(f, path, {"at", "kind", "from", "to"}) ||
                !p.endpoint_field(f, "from", path, plan.nodes, true, e.from) ||
                !p.endpoint_field(f, "to", path, plan.nodes, true, e.to)) {
                return false;
            }
            if (e.from == e.to) {
                return p.fail(path, "from and to must differ");
            }
            break;
        case FaultKind::partition_leader: {
            if (!p.only(f, path, {"at", "kind", "minority", "worker"}) ||
                !p.unsigned_field(f, "minority", path, e.minority, plan.nodes - 1)) {
                return false;
            }
            if (f.find("minority") != nullptr && e.minority == 0) {
                return p.fail(path + ".minority", "must be at least 1");
            }
            if (const Node* w = f.find("worker"); w != nullptr) {
                if (!w->is(NodeKind::string) || (w->as_string() != "minority" && w->as_string() != "majority")) {
                    return p.fail(path + ".worker", "expected minority or majority");
                }
                e.worker_with_leader = w->as_string() == "minority";
            }
            break;
        }
        case FaultKind::crash_leader:
            if (!p.only(f, path, {"at", "kind", "restart_after"}) ||
                !p.unsigned_field(f, "restart_after", path, e.restart_after)) {
                return false;
            }
            break;
        case FaultKind::crash:
            if (!p.only(f, path, {"at", "kind", "node", "restart_after"}) ||
                !p.endpoint_field(f, "node", path, plan.nodes, true, e.node) ||
                !p.unsigned_field(f, "restart_after", path, e.restart_after)) {
                return false;
            }
            break;
        case FaultKind::isolate:
        case FaultKind::restart:
        case FaultKind::clear_failpoints:
            if (!p.only(f, path, {"at", "kind", "node"}) || !p.endpoint_field(f, "node", path, plan.nodes, true, e.node)) {
                return false;
            }
            break;
        case FaultKind::failpoint: {
            if (!p.only(f, path, {"at", "kind", "node", "point", "action", "skip", "times", "probability_ppm"}) ||
                !p.endpoint_field(f, "node", path, plan.nodes, true, e.node)) {
                return false;
            }
            const Node* point = f.find("point");
            if (point == nullptr || !point->is(NodeKind::string)) {
                return p.fail(path + ".point", "expected a fail point name");
            }
            const auto& known = known_fail_points();
            if (std::find(known.begin(), known.end(), point->as_string()) == known.end()) {
                return p.fail(path + ".point", "unknown fail point \"" + point->as_string() + "\"");
            }
            e.point = point->as_string();
            e.spec = FailPointSpec{};
            if (const Node* action = f.find("action"); action != nullptr) {
                if (!action->is(NodeKind::string) || !parse_fail_action(action->as_string(), e.spec.action)) {
                    return p.fail(path + ".action", "expected off, error or crash");
                }
            }
            if (!p.unsigned_field(f, "skip", path, e.spec.skip) || !p.unsigned_field(f, "times", path, e.spec.times) ||
                !p.ppm(f, "probability_ppm", path, e.spec.probability_ppm)) {
                return false;
            }
            break;
        }
        case FaultKind::disk:
            if (!p.only(f, path, {"at", "kind", "node", "write_error_ppm", "sync_error_ppm", "torn_write_ppm"}) ||
                !p.endpoint_field(f, "node", path, plan.nodes, true, e.node) ||
                !p.ppm(f, "write_error_ppm", path, e.disk.write_error_ppm) ||
                !p.ppm(f, "sync_error_ppm", path, e.disk.sync_error_ppm) ||
                !p.ppm(f, "torn_write_ppm", path, e.disk.torn_write_ppm)) {
                return false;
            }
            break;
        case FaultKind::network:
            if (!p.only(f, path, {"at", "kind", "drop_ppm", "duplicate_ppm"}) ||
                !p.ppm(f, "drop_ppm", path, e.drop_ppm) || !p.ppm(f, "duplicate_ppm", path, e.duplicate_ppm)) {
                return false;
            }
            break;
    }
    return p.unsigned_field(f, "at", path, e.at);
}

}  // namespace

const char* to_string(FaultKind kind) noexcept {
    switch (kind) {
        case FaultKind::partition: return "partition";
        case FaultKind::heal: return "heal";
        case FaultKind::link_down: return "link_down";
        case FaultKind::link_up: return "link_up";
        case FaultKind::isolate: return "isolate";
        case FaultKind::crash: return "crash";
        case FaultKind::restart: return "restart";
        case FaultKind::failpoint: return "failpoint";
        case FaultKind::clear_failpoints: return "clear_failpoints";
        case FaultKind::disk: return "disk";
        case FaultKind::network: return "network";
        case FaultKind::partition_leader: return "partition_leader";
        case FaultKind::crash_leader: return "crash_leader";
    }
    return "?";
}

const char* to_string(Bug bug) noexcept {
    switch (bug) {
        case Bug::lying_fsync: return "lying_fsync";
        case Bug::forget_vote: return "forget_vote";
        case Bug::send_before_persist: return "send_before_persist";
        case Bug::non_idempotent_apply: return "non_idempotent_apply";
    }
    return "?";
}

const std::vector<std::string_view>& known_fail_points() {
    static const std::vector<std::string_view> points = {
        // storage device (SimDisk)
        "disk.write",
        "disk.sync",
        // bb-control RaftWal
        "raft.wal.before_write",
        "raft.wal.before_sync",
        "raft.wal.after_sync",
        "raft.wal.rewrite.before_rename",
        // the raft host loop (persist -> send -> apply)
        "raft.host.before_send",
        "raft.host.before_apply",
        // bb-saga SagaLog / SagaEngine
        "saga.log.before_write",
        "saga.log.before_sync",
        "saga.log.after_sync",
        "saga.log.checkpoint.before_rename",
        "saga.action.before",
        "saga.action.after",
        "saga.compensation.before",
        "saga.compensation.after",
    };
    return points;
}

std::error_code parse_plan(std::string_view json, ChaosPlan& out, std::string& error) {
    error.clear();
    const contracts::DocumentResult doc = contracts::parse_json(json);
    if (!doc.root) {
        error = doc.diagnostics.empty() ? "invalid JSON" : doc.diagnostics.front().message;
        return ChaosErrc::invalid_plan;
    }
    Parser p(error);
    const Node& root = *doc.root;
    ChaosPlan plan;
    const bool ok = [&] {
        if (!p.only(root, "plan",
                    {"seed", "nodes", "ticks", "settle_ticks", "election_ticks", "heartbeat_ticks", "pre_vote",
                     "compact_every", "restart_delay", "network", "disk", "sagas", "faults", "bugs"})) {
            return false;
        }
        std::uint32_t election = 10;
        std::uint32_t heartbeat = 2;
        if (!p.unsigned_field(root, "seed", "plan", plan.seed) || !p.unsigned_field(root, "nodes", "plan", plan.nodes, 9) ||
            !p.unsigned_field(root, "ticks", "plan", plan.ticks, 1'000'000) ||
            !p.unsigned_field(root, "settle_ticks", "plan", plan.settle_ticks, 1'000'000) ||
            !p.unsigned_field(root, "election_ticks", "plan", election, 1000) ||
            !p.unsigned_field(root, "heartbeat_ticks", "plan", heartbeat, 1000) ||
            !p.unsigned_field(root, "compact_every", "plan", plan.compact_every, 1'000'000) ||
            !p.unsigned_field(root, "restart_delay", "plan", plan.restart_delay, 100'000) ||
            !p.bool_field(root, "pre_vote", "plan", plan.pre_vote)) {
            return false;
        }
        plan.election_ticks = static_cast<int>(election);
        plan.heartbeat_ticks = static_cast<int>(heartbeat);
        if (plan.nodes < 1) {
            return p.fail("plan.nodes", "at least one node");
        }
        if (plan.heartbeat_ticks < 1 || plan.heartbeat_ticks >= plan.election_ticks) {
            return p.fail("plan.heartbeat_ticks", "must be in [1, election_ticks)");
        }
        if (const Node* n = root.find("network"); n != nullptr) {
            if (!p.only(*n, "plan.network", {"drop_ppm", "duplicate_ppm", "min_delay", "max_delay"}) ||
                !p.ppm(*n, "drop_ppm", "plan.network", plan.network.drop_ppm) ||
                !p.ppm(*n, "duplicate_ppm", "plan.network", plan.network.duplicate_ppm) ||
                !p.unsigned_field(*n, "min_delay", "plan.network", plan.network.min_delay, 1000) ||
                !p.unsigned_field(*n, "max_delay", "plan.network", plan.network.max_delay, 1000)) {
                return false;
            }
            if (plan.network.min_delay < 1 || plan.network.max_delay < plan.network.min_delay) {
                return p.fail("plan.network", "need 1 <= min_delay <= max_delay");
            }
        }
        if (const Node* n = root.find("disk"); n != nullptr) {
            if (!p.only(*n, "plan.disk", {"write_error_ppm", "sync_error_ppm", "torn_write_ppm", "torn_power_loss"}) ||
                !p.ppm(*n, "write_error_ppm", "plan.disk", plan.disk.faults.write_error_ppm) ||
                !p.ppm(*n, "sync_error_ppm", "plan.disk", plan.disk.faults.sync_error_ppm) ||
                !p.ppm(*n, "torn_write_ppm", "plan.disk", plan.disk.faults.torn_write_ppm) ||
                !p.bool_field(*n, "torn_power_loss", "plan.disk", plan.disk.torn_power_loss)) {
                return false;
            }
        }
        if (const Node* n = root.find("sagas"); n != nullptr) {
            if (!p.only(*n, "plan.sagas",
                        {"count", "accounts", "initial_balance", "fail_ppm", "first_start", "start_every"}) ||
                !p.unsigned_field(*n, "count", "plan.sagas", plan.sagas.count, 10'000) ||
                !p.unsigned_field(*n, "accounts", "plan.sagas", plan.sagas.accounts, 1000) ||
                !p.unsigned_field(*n, "initial_balance", "plan.sagas", plan.sagas.initial_balance, 1'000'000'000) ||
                !p.ppm(*n, "fail_ppm", "plan.sagas", plan.sagas.fail_ppm) ||
                !p.unsigned_field(*n, "first_start", "plan.sagas", plan.sagas.first_start) ||
                !p.unsigned_field(*n, "start_every", "plan.sagas", plan.sagas.start_every)) {
                return false;
            }
            if (plan.sagas.count > 0 && plan.sagas.accounts < 2) {
                return p.fail("plan.sagas.accounts", "transfers need at least two accounts");
            }
        }
        if (const Node* n = root.find("faults"); n != nullptr) {
            if (!n->is(NodeKind::sequence)) {
                return p.fail("plan.faults", "expected a list");
            }
            for (std::size_t i = 0; i < n->items().size(); ++i) {
                FaultEvent e;
                if (!parse_fault(p, n->items()[i], "plan.faults[" + std::to_string(i) + "]", plan, e)) {
                    return false;
                }
                plan.faults.push_back(std::move(e));
            }
        }
        if (const Node* n = root.find("bugs"); n != nullptr) {
            if (!n->is(NodeKind::sequence)) {
                return p.fail("plan.bugs", "expected a list");
            }
            for (const Node& b : n->items()) {
                Bug bug{};
                if (!b.is(NodeKind::string) || !parse_bug(b.as_string(), bug)) {
                    return p.fail("plan.bugs",
                                  "expected lying_fsync, forget_vote, send_before_persist or non_idempotent_apply");
                }
                plan.bugs.insert(bug);
            }
        }
        return true;
    }();
    if (!ok) {
        return ChaosErrc::invalid_plan;
    }
    // Faults fire in time order; equal times keep their order in the plan.
    std::stable_sort(plan.faults.begin(), plan.faults.end(),
                     [](const FaultEvent& a, const FaultEvent& b) { return a.at < b.at; });
    out = std::move(plan);
    return {};
}

}  // namespace blackbox::chaos
