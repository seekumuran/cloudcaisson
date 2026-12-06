#include "blackbox/contracts/contract.hpp"
#include "blackbox/sched/orchestrator.hpp"
#include "blackbox/sched/scheduler.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <random>
#include <set>
#include <string>

namespace blackbox::sched {
namespace {

using contracts::CpuArchitecture;
using contracts::FailoverStrategy;
using contracts::GpuVendor;
using contracts::ServiceAffinity;

constexpr std::uint64_t kGiB = 1ull << 30;

NodeSpec node(NodeId id, std::uint64_t cores, std::uint64_t mem_gib, std::uint64_t vram_gib = 0, std::uint64_t gpus = 0,
              GpuVendor vendor = GpuVendor::any, std::map<std::string, std::string> labels = {},
              CpuArchitecture arch = CpuArchitecture::x86_64) {
    NodeSpec n;
    n.id = id;
    n.name = "node-" + std::to_string(id);
    n.capacity.cpu_millicores = cores * 1000;
    n.capacity.memory_bytes = mem_gib * kGiB;
    n.capacity.vram_bytes = vram_gib * kGiB;
    n.capacity.gpu_devices = gpus;
    n.capacity.nvme_bytes = 1024 * kGiB;
    n.labels = std::move(labels);
    n.architecture = arch;
    n.gpu_vendor = vendor;
    return n;
}

Workload work(std::string name, std::uint64_t millicores, std::uint64_t mem_gib, std::uint32_t replicas = 1) {
    Workload w;
    w.service = std::move(name);
    w.demand.cpu_millicores = millicores;
    w.demand.memory_bytes = mem_gib * kGiB;
    w.replicas = replicas;
    w.placement.replicas = replicas;
    return w;
}

ServiceAffinity rule(std::string service, bool required = true, std::uint32_t weight = 100) {
    return ServiceAffinity{std::move(service), required, weight, {}};
}

std::set<NodeId> nodes_of(const Scheduler& s, const std::string& service, Role role = Role::active) {
    std::set<NodeId> out;
    for (const auto& [key, at] : s.assignments()) {
        if (key.service == service && key.role == role) {
            out.insert(at);
        }
    }
    return out;
}

std::size_t nodes_used(const Scheduler& s) {
    std::set<NodeId> used;
    for (const auto& [key, at] : s.assignments()) {
        used.insert(at);
    }
    return used.size();
}

// ----------------------------------------------------------------------------------------------
// Contract schema: spec.placement
// ----------------------------------------------------------------------------------------------

constexpr const char* kBase = R"(apiVersion: blackbox/v1
kind: ServiceContract
metadata:
  name: gateway
spec:
  resources:
    cpu: {cores: 2}
    memory: {size: 4GiB}
  network:
    hostname: gw.internal
)";

contracts::ContractResult parse_with(const std::string& placement) {
    return contracts::parse_contract(std::string(kBase) + "  placement:\n" + placement);
}

bool has_error(const contracts::ContractResult& r, const std::string& path_fragment) {
    return std::any_of(r.diagnostics.begin(), r.diagnostics.end(), [&](const contracts::Diagnostic& d) {
        return d.severity == contracts::Severity::error && d.path.find(path_fragment) != std::string::npos;
    });
}

TEST(PlacementSchema, ParsesEveryField) {
    const auto r = parse_with(R"(    replicas: 3
    priority: 700
    spreadReplicas: true
    nodeSelector: {zone: east, gpu: "true"}
    affinity:
      - feature-store
      - {service: cache, required: false, weight: 40}
    antiAffinity:
      - postgres
)");
    ASSERT_TRUE(r.ok()) << (r.diagnostics.empty() ? "" : r.diagnostics[0].message);
    const contracts::Placement& p = r.contract->placement;
    EXPECT_EQ(p.replicas, 3u);
    EXPECT_EQ(p.priority, 700u);
    EXPECT_TRUE(p.spread_replicas);
    EXPECT_EQ(p.node_selector.at("zone"), "east");
    ASSERT_EQ(p.affinity.size(), 2u);
    EXPECT_TRUE(p.affinity[0].required);
    EXPECT_FALSE(p.affinity[1].required);
    EXPECT_EQ(p.affinity[1].weight, 40u);
    ASSERT_EQ(p.anti_affinity.size(), 1u);
    EXPECT_EQ(p.anti_affinity[0].service, "postgres");

    const Workload w = workload_of(*r.contract);
    EXPECT_EQ(w.replicas, 3u);
    EXPECT_EQ(w.demand.cpu_millicores, 2000u);
}

TEST(PlacementSchema, RejectsContradictionsAndBadValues) {
    EXPECT_TRUE(has_error(parse_with("    affinity: [gateway]\n"), "spec.placement.affinity[0]")) << "self";
    EXPECT_TRUE(has_error(parse_with("    antiAffinity: [db, db]\n"), "antiAffinity[1]")) << "duplicate";
    EXPECT_TRUE(has_error(parse_with("    affinity: [db]\n    antiAffinity: [db]\n"), "antiAffinity")) << "both";
    EXPECT_TRUE(has_error(parse_with("    replicas: 0\n"), "replicas"));
    EXPECT_TRUE(has_error(parse_with("    replicas: 65\n"), "replicas"));
    EXPECT_TRUE(has_error(parse_with("    priority: 1001\n"), "priority"));
    EXPECT_TRUE(has_error(parse_with("    nodeSelector: {\"bad key!\": x}\n"), "nodeSelector"));
    EXPECT_TRUE(has_error(parse_with("    placementTypo: 1\n"), "placement"));
    const auto weighted = parse_with("    affinity: [{service: db, weight: 10}]\n");
    ASSERT_TRUE(weighted.ok());
    EXPECT_TRUE(std::any_of(weighted.diagnostics.begin(), weighted.diagnostics.end(), [](const auto& d) {
        return d.code == contracts::DiagnosticCode::ineffective_setting;
    })) << "weight on a required rule is ineffective";
    // Contracts without a placement section keep the defaults.
    const auto plain = contracts::parse_contract(kBase);
    ASSERT_TRUE(plain.ok());
    EXPECT_EQ(plain.contract->placement.replicas, 1u);
}

// ----------------------------------------------------------------------------------------------
// Packing and constraints
// ----------------------------------------------------------------------------------------------

TEST(Scheduler, BinPackingFillsFewNodesAndSpreadBalances) {
    const auto setup = [](Strategy strategy) {
        Scheduler s({strategy, true});
        for (NodeId id = 1; id <= 4; ++id) {
            s.upsert_node(node(id, 16, 64));
        }
        std::vector<Workload> ws;
        for (std::uint64_t i = 0; i < 6; ++i) {
            ws.push_back(work("svc" + std::to_string(i), 4000 + 1000 * (i % 3), 8 + 4 * (i % 2)));
        }
        s.set_workloads(ws);
        s.schedule();
        return s;
    };
    const Scheduler packed = setup(Strategy::bin_pack);
    const Scheduler spread = setup(Strategy::spread);
    EXPECT_TRUE(packed.unplaced().empty());
    EXPECT_TRUE(packed.violations().empty());
    EXPECT_TRUE(spread.violations().empty());
    // 6 services need 30 cores in total: two 16-core nodes is the minimum.
    EXPECT_EQ(nodes_used(packed), 2u);
    EXPECT_EQ(nodes_used(spread), 4u);
}

TEST(Scheduler, RespectsEveryDimensionAndExplainsWhatDoesNotFit) {
    Scheduler s;
    s.upsert_node(node(1, 64, 512));                                // no GPU
    s.upsert_node(node(2, 8, 32, 48, 2, GpuVendor::nvidia));        // small CPU/RAM, big GPU
    Workload llm = work("llm", 6000, 24);
    llm.demand.vram_bytes = 40 * kGiB;
    llm.demand.gpu_devices = 2;
    Workload batch = work("batch", 32000, 256);
    Workload huge = work("huge", 4000, 8);
    huge.demand.vram_bytes = 80 * kGiB;
    huge.demand.gpu_devices = 1;
    s.set_workloads({llm, batch, huge});
    s.schedule();
    EXPECT_EQ(nodes_of(s, "llm"), std::set<NodeId>{2});
    EXPECT_EQ(nodes_of(s, "batch"), std::set<NodeId>{1});
    ASSERT_EQ(s.unplaced().size(), 1u);
    EXPECT_EQ(s.unplaced()[0].instance.service, "huge");
    EXPECT_NE(s.unplaced()[0].reason.find("insufficient"), std::string::npos) << s.unplaced()[0].reason;
    EXPECT_TRUE(s.violations().empty());
}

TEST(Scheduler, HardConstraintsSelectorsArchitectureVendorSpreadAndAntiAffinity) {
    Scheduler s;
    s.upsert_node(node(1, 32, 128, 80, 1, GpuVendor::nvidia, {{"zone", "east"}}));
    s.upsert_node(node(2, 32, 128, 80, 1, GpuVendor::amd, {{"zone", "east"}}));
    s.upsert_node(node(3, 32, 128, 0, 0, GpuVendor::any, {{"zone", "west"}}, CpuArchitecture::aarch64));
    Workload cuda = work("cuda", 2000, 4);
    cuda.demand.vram_bytes = 10 * kGiB;
    cuda.demand.gpu_devices = 1;
    cuda.gpu_vendor = GpuVendor::nvidia;
    Workload arm = work("arm", 2000, 4);
    arm.architecture = CpuArchitecture::aarch64;
    Workload east = work("east", 1000, 2, 3);
    east.placement.node_selector = {{"zone", "east"}};  // only two east nodes for three spread replicas
    Workload db = work("db", 2000, 8);
    Workload noisy = work("noisy", 2000, 8);
    noisy.placement.anti_affinity = {rule("db")};
    s.set_workloads({cuda, arm, east, db, noisy});
    s.schedule();
    EXPECT_EQ(nodes_of(s, "cuda"), std::set<NodeId>{1});
    EXPECT_EQ(nodes_of(s, "arm"), std::set<NodeId>{3});
    EXPECT_EQ(nodes_of(s, "east"), (std::set<NodeId>{1, 2}));
    EXPECT_NE(nodes_of(s, "noisy"), nodes_of(s, "db"));
    ASSERT_EQ(s.unplaced().size(), 1u);
    EXPECT_EQ(s.unplaced()[0].instance.service, "east");
    EXPECT_EQ(s.unplaced()[0].reason, "spreadReplicas");
    EXPECT_TRUE(s.violations().empty());
}

TEST(Scheduler, RequiredAffinityCoLocatesAndSoftRulesSteer) {
    Scheduler s({Strategy::spread, true});
    for (NodeId id = 1; id <= 4; ++id) {
        s.upsert_node(node(id, 32, 128));
    }
    Workload store = work("feature-store", 4000, 16, 2);
    Workload gateway = work("gateway", 2000, 8, 2);
    gateway.placement.affinity = {rule("feature-store")};  // must run next to a store replica
    Workload cache = work("cache", 1000, 4);
    cache.placement.affinity = {rule("gateway", false, 100)};  // prefers a gateway node
    Workload logs = work("logs", 1000, 4);
    logs.placement.anti_affinity = {rule("feature-store", false, 100)};  // prefers to avoid stores
    // Listed dependents-first on purpose: the scheduler orders targets before dependents.
    s.set_workloads({gateway, cache, logs, store});
    s.schedule();
    EXPECT_TRUE(s.unplaced().empty());
    EXPECT_EQ(nodes_of(s, "gateway"), nodes_of(s, "feature-store"));
    EXPECT_TRUE(nodes_of(s, "gateway").contains(*nodes_of(s, "cache").begin()));
    EXPECT_FALSE(nodes_of(s, "feature-store").contains(*nodes_of(s, "logs").begin()));
    EXPECT_TRUE(s.violations().empty());
}

TEST(Scheduler, HigherPriorityPreemptsLowerPriority) {
    Scheduler s;
    s.upsert_node(node(1, 8, 32));
    s.upsert_node(node(2, 8, 32));
    Workload filler = work("filler", 6000, 8, 2);
    filler.placement.priority = 10;
    s.set_workloads({filler});
    s.schedule();
    ASSERT_EQ(s.assignments().size(), 2u);
    Workload critical = work("critical", 6000, 8);
    critical.placement.priority = 900;
    s.set_workloads({filler, critical});
    const auto changes = s.schedule();
    EXPECT_EQ(nodes_of(s, "critical").size(), 1u);
    EXPECT_TRUE(std::any_of(changes.begin(), changes.end(), [](const Change& c) { return c.kind == ChangeKind::preempted; }));
    ASSERT_EQ(s.unplaced().size(), 1u);
    EXPECT_EQ(s.unplaced()[0].instance.service, "filler");
    // Equal priority never preempts.
    Workload peer = work("peer", 6000, 8);
    peer.placement.priority = 10;
    s.set_workloads({filler, critical, peer});
    s.schedule();
    EXPECT_TRUE(nodes_of(s, "peer").empty());
    EXPECT_TRUE(s.violations().empty());
}

TEST(Scheduler, ScheduleIsStable) {
    Scheduler s;
    for (NodeId id = 1; id <= 3; ++id) {
        s.upsert_node(node(id, 16, 64));
    }
    s.set_workloads({work("a", 4000, 8, 2), work("b", 2000, 4, 3), work("c", 8000, 16)});
    s.schedule();
    const auto before = s.assignments();
    EXPECT_TRUE(s.schedule().empty()) << "nothing to do twice";
    s.upsert_node(node(4, 64, 256));  // a much better node appears
    EXPECT_TRUE(s.schedule().empty()) << "existing placements are not reshuffled";
    EXPECT_EQ(s.assignments(), before);
    s.set_workloads({work("a", 4000, 8, 1), work("b", 2000, 4, 3), work("c", 8000, 16)});  // scale down
    const auto changes = s.schedule();
    ASSERT_EQ(changes.size(), 1u);
    EXPECT_EQ(changes[0].kind, ChangeKind::removed);
    EXPECT_TRUE(s.violations().empty());
}

// ----------------------------------------------------------------------------------------------
// Failover
// ----------------------------------------------------------------------------------------------

TEST(Scheduler, FailoverPromotesStandbysMovesOthersAndTouchesNothingElse) {
    Scheduler s;
    for (NodeId id = 1; id <= 4; ++id) {
        s.upsert_node(node(id, 16, 64));
    }
    Workload db = work("db", 4000, 16);
    db.failover = FailoverStrategy::standby;
    db.standbys = 1;
    Workload api = work("api", 2000, 4, 2);
    Workload batch = work("batch", 2000, 4);
    batch.failover = FailoverStrategy::none;
    Workload web = work("web", 1000, 2, 3);
    s.set_workloads({db, api, batch, web});
    s.schedule();
    ASSERT_TRUE(s.unplaced().empty());
    const NodeId victim = *nodes_of(s, "db").begin();
    const NodeId standby_node = *nodes_of(s, "db", Role::standby).begin();
    ASSERT_NE(victim, standby_node);
    const auto before = s.assignments();

    const FailoverReport report = s.fail_node(victim);
    EXPECT_EQ(s.health(victim), NodeHealth::failed);
    EXPECT_EQ(nodes_of(s, "db"), std::set<NodeId>{standby_node}) << "the standby was promoted in place";
    EXPECT_EQ(report.promoted, 1u);
    EXPECT_EQ(nodes_of(s, "db", Role::standby).size(), 1u) << "a new standby was placed";
    EXPECT_FALSE(nodes_of(s, "db", Role::standby).contains(standby_node));
    for (const auto& [key, at] : s.assignments()) {
        EXPECT_NE(at, victim) << key.service;
    }
    // Instances that were not on the failed node did not move (apart from the promoted standby).
    for (const auto& [key, at] : before) {
        if (at != victim && !(key.service == "db" && key.role == Role::standby)) {
            ASSERT_TRUE(s.assignments().contains(key));
            EXPECT_EQ(s.assignments().at(key), at) << key.service << " moved needlessly";
        }
    }
    const bool batch_was_there = before.at(InstanceKey{"batch", Role::active, 0}) == victim;
    EXPECT_EQ(nodes_of(s, "batch").empty(), batch_was_there) << "strategy 'none' is not re-placed";
    EXPECT_EQ(report.lost, batch_was_there ? 1u : 0u);
    EXPECT_LT(report.decision_time, std::chrono::milliseconds(50));
    RecordProperty("decision_time_us",
                   static_cast<int>(std::chrono::duration_cast<std::chrono::microseconds>(report.decision_time).count()));
    EXPECT_TRUE(s.violations().empty());
}

TEST(Scheduler, SingleNodeClusterLosesEverythingThenRecovers) {
    Orchestrator o;
    o.add_node(node(1, 16, 64));
    o.deploy({work("a", 4000, 8), work("b", 2000, 4, 1)});
    EXPECT_EQ(o.assignments().size(), 2u);
    o.node_failed(1);
    EXPECT_TRUE(o.assignments().empty());
    EXPECT_EQ(o.unplaced().size(), 2u);
    ASSERT_EQ(o.failovers().size(), 1u);
    EXPECT_EQ(o.failovers()[0].report.lost, 2u);
    o.node_failed(1);  // a duplicate report is ignored
    EXPECT_EQ(o.failovers().size(), 1u);
    o.node_recovered(1);
    EXPECT_EQ(o.assignments().size(), 2u);
    EXPECT_TRUE(o.unplaced().empty());
}

TEST(Scheduler, RandomizedOperationsKeepThePlanSound) {
    // Random clusters, workloads and constraints; random failures, recoveries, redeploys.
    // After every step: no hard constraint is violated, no instance sits on a failed node,
    // every wanted instance is either placed or explained, and a failover moves only what was
    // on the failed node (plus standby promotions and preemption victims).
    std::size_t placed_total = 0;
    for (std::uint64_t seed = 1; seed <= 30; ++seed) {
        std::mt19937_64 rng(seed);
        Scheduler s({rng() % 2 == 0 ? Strategy::bin_pack : Strategy::spread, rng() % 3 != 0});
        const NodeId node_count = 3 + rng() % 8;
        for (NodeId id = 1; id <= node_count; ++id) {
            const bool gpu = rng() % 3 == 0;
            s.upsert_node(node(id, 8 + rng() % 56, 32 + rng() % 224, gpu ? 24 + rng() % 56 : 0, gpu ? 1 + rng() % 4 : 0,
                               gpu ? GpuVendor::nvidia : GpuVendor::any, {{"zone", rng() % 2 == 0 ? "a" : "b"}}));
        }
        std::vector<Workload> ws;
        const std::uint64_t count = 4 + rng() % 16;
        for (std::uint64_t i = 0; i < count; ++i) {
            Workload w = work("w" + std::to_string(i), 500 + rng() % 12000, 1 + rng() % 48,
                              1 + static_cast<std::uint32_t>(rng() % 3));
            if (rng() % 5 == 0) {
                w.demand.vram_bytes = (4 + rng() % 30) * kGiB;
                w.demand.gpu_devices = 1;
                w.gpu_vendor = GpuVendor::nvidia;
            }
            w.placement.priority = static_cast<std::uint32_t>(rng() % 4) * 100;
            w.placement.spread_replicas = rng() % 4 != 0;
            if (rng() % 4 == 0) {
                w.placement.node_selector = {{"zone", rng() % 2 == 0 ? "a" : "b"}};
            }
            if (i > 0 && rng() % 4 == 0) {
                w.placement.anti_affinity = {rule("w" + std::to_string(rng() % i), rng() % 2 == 0, 60)};
            }
            if (i > 0 && rng() % 6 == 0) {
                w.placement.affinity = {rule("w" + std::to_string(rng() % i), rng() % 2 == 0, 60)};
            }
            const auto failover = rng() % 4;
            w.failover = failover == 0 ? FailoverStrategy::none
                         : failover == 1 ? FailoverStrategy::standby
                                         : FailoverStrategy::restart;
            w.standbys = w.failover == FailoverStrategy::standby ? 1 : 0;
            ws.push_back(w);
        }
        s.set_workloads(ws);
        s.schedule();
        for (int step = 0; step < 40; ++step) {
            const NodeId id = 1 + rng() % node_count;
            if (rng() % 3 != 0 && s.health(id) == NodeHealth::ready) {
                const auto before = s.assignments();
                const FailoverReport report = s.fail_node(id);
                std::set<InstanceKey> preempted;
                for (const Change& c : report.changes) {
                    if (c.kind == ChangeKind::preempted) {
                        preempted.insert(c.instance);
                    }
                }
                for (const auto& [key, at] : before) {
                    if (at == id || preempted.contains(key) || key.role == Role::standby) {
                        continue;
                    }
                    ASSERT_TRUE(s.assignments().contains(key)) << "seed " << seed << ": " << key.service;
                    ASSERT_EQ(s.assignments().at(key), at) << "seed " << seed << ": " << key.service << " moved";
                }
            } else {
                s.set_health(id, NodeHealth::ready);
                s.schedule();
            }
            const auto problems = s.violations();
            ASSERT_TRUE(problems.empty()) << "seed " << seed << " step " << step << ": " << problems.front();
            std::size_t wanted = 0;
            for (const Workload& w : ws) {
                wanted += w.replicas + w.standbys;
            }
            ASSERT_EQ(s.assignments().size() + s.unplaced().size(), wanted) << "seed " << seed;
        }
        placed_total += s.assignments().size();
    }
    EXPECT_GT(placed_total, 100u);
}

TEST(Scheduler, DecisionsStayFastAtScale) {
    Scheduler s;
    for (NodeId id = 1; id <= 200; ++id) {
        s.upsert_node(node(id, 64, 256, id % 4 == 0 ? 80 : 0, id % 4 == 0 ? 4 : 0, GpuVendor::nvidia,
                           {{"zone", id % 2 == 0 ? "a" : "b"}}));
    }
    std::vector<Workload> ws;
    for (std::uint32_t i = 0; i < 600; ++i) {
        Workload w = work("svc" + std::to_string(i), 1000 + (i % 7) * 500u, 2 + i % 9u, 1 + i % 3);
        if (i % 10 == 0) {
            w.demand.vram_bytes = 16 * kGiB;
            w.demand.gpu_devices = 1;
        }
        if (i % 7 == 0) {
            w.failover = FailoverStrategy::standby;
            w.standbys = 1;
        }
        ws.push_back(w);
    }
    s.set_workloads(ws);
    const auto start = std::chrono::steady_clock::now();
    s.schedule();
    const auto initial = std::chrono::steady_clock::now() - start;
    EXPECT_TRUE(s.unplaced().empty());
    std::chrono::nanoseconds worst{0};
    for (NodeId id = 1; id <= 10; ++id) {
        worst = std::max(worst, s.fail_node(id * 7).decision_time);
    }
    EXPECT_TRUE(s.violations().empty());
    EXPECT_LT(worst, std::chrono::milliseconds(250)) << "a failover decision must fit well inside the RTO";
    RecordProperty("instances", static_cast<int>(s.assignments().size()));
    RecordProperty("initial_schedule_ms",
                   static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(initial).count()));
    RecordProperty("worst_failover_decision_us",
                   static_cast<int>(std::chrono::duration_cast<std::chrono::microseconds>(worst).count()));
}

}  // namespace
}  // namespace blackbox::sched
