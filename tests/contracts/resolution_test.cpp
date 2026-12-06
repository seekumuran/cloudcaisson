#include "blackbox/contracts/resolution.hpp"

#include "fixtures.hpp"
#include "test_support.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <random>
#include <set>
#include <string>
#include <vector>

namespace {

using namespace blackbox::contracts;
using blackbox::contracts::testing::find_diagnostic;
using blackbox::contracts::testing::render;
using Names = std::vector<std::string>;

constexpr std::uint64_t kGiB = std::uint64_t{1} << 30u;

struct Dep {
    std::string service;
    bool optional = false;
};

ServiceContract service(const std::string& name, const std::vector<Dep>& dependencies = {},
                        std::uint32_t millicores = 1000, std::uint64_t memory = kGiB) {
    ServiceContract contract;
    contract.api_version = std::string(kApiVersion);
    contract.metadata.name = name;
    contract.resources.cpu.millicores = millicores;
    contract.resources.memory.bytes = memory;
    contract.network.hostname = name + ".internal";
    for (const Dep& d : dependencies) {
        contract.dependencies.push_back(Dependency{d.service, d.optional, SourceLocation{}});
    }
    return contract;
}

Names order_of(const ResolutionResult& result) {
    Names names;
    for (const ResolvedService& s : result.order) {
        names.push_back(s.name);
    }
    return names;
}

const ResolvedService& find(const ResolutionResult& result, const std::string& name) {
    const auto it = std::find_if(result.order.begin(), result.order.end(),
                                 [&](const ResolvedService& s) { return s.name == name; });
    EXPECT_NE(it, result.order.end()) << name << " is not in the resolved order";
    static const ResolvedService kMissing;
    return it != result.order.end() ? *it : kMissing;
}

std::vector<Names> wave_names(const ResolutionResult& result) {
    std::vector<Names> waves;
    for (const StartupWave& wave : result.waves) {
        waves.push_back(wave.services);
    }
    return waves;
}

std::size_t count_code(const ResolutionResult& result, DiagnosticCode code) {
    return static_cast<std::size_t>(std::count_if(result.diagnostics.begin(), result.diagnostics.end(),
                                                  [code](const Diagnostic& d) { return d.code == code; }));
}

// ---------------------------------------------------------------------------- envelopes

TEST(ResourceEnvelope, DerivedFromContract) {
    const ContractResult parsed = parse_contract(fixtures::kFullYaml);
    ASSERT_TRUE(parsed.ok()) << render(parsed.diagnostics);
    const ResourceEnvelope e = envelope_of(*parsed.contract);
    EXPECT_EQ(e.cpu_millicores, 2500u);
    EXPECT_EQ(e.memory_bytes, 16 * kGiB);
    EXPECT_EQ(e.vram_bytes, 48 * kGiB);  // 24GiB per device x 2 devices
    EXPECT_EQ(e.gpu_devices, 2u);
    EXPECT_EQ(e.nvme_bytes, 1536 * kGiB + 512 * kGiB);
    EXPECT_EQ(e.to_string(), "cpu=2500m memory=16GiB vram=48GiB gpus=2 nvme=2TiB");
}

TEST(ResourceEnvelope, ArithmeticSaturatesAndCompares) {
    const ResourceEnvelope a{1000, 4 * kGiB, 0, 0, 0};
    const ResourceEnvelope b{500, 8 * kGiB, kGiB, 1, 0};
    EXPECT_EQ(a + b, (ResourceEnvelope{1500, 12 * kGiB, kGiB, 1, 0}));
    EXPECT_EQ(component_max(a, b), (ResourceEnvelope{1000, 8 * kGiB, kGiB, 1, 0}));
    EXPECT_TRUE(a.fits_within(a + b));
    EXPECT_FALSE((a + b).fits_within(a));

    const ResourceEnvelope huge{UINT64_MAX - 1, UINT64_MAX, 0, 0, 0};
    const ResourceEnvelope sum = huge + a;
    EXPECT_EQ(sum.cpu_millicores, UINT64_MAX);
    EXPECT_EQ(sum.memory_bytes, UINT64_MAX);
    EXPECT_EQ((ResourceEnvelope{1, 1536, 7, 0, 3}).to_string(), "cpu=1m memory=1536B vram=7B gpus=0 nvme=3B");
}

// ---------------------------------------------------------------------------- ordering

TEST(Resolution, EmptyDeployment) {
    const ResolutionResult result = resolve_dependencies({});
    EXPECT_TRUE(result.ok());
    EXPECT_TRUE(result.order.empty());
    EXPECT_TRUE(result.waves.empty());
    EXPECT_EQ(result.total, ResourceEnvelope{});
}

TEST(Resolution, LinearChain) {
    const std::vector<ServiceContract> contracts{service("api", {{"cache"}}), service("cache", {{"db"}}),
                                                 service("db")};
    const ResolutionResult result = resolve_dependencies(contracts);
    ASSERT_TRUE(result.ok()) << render(result.diagnostics);
    EXPECT_EQ(order_of(result), (Names{"db", "cache", "api"}));
    EXPECT_EQ(wave_names(result), (std::vector<Names>{{"db"}, {"cache"}, {"api"}}));
    EXPECT_EQ(find(result, "api").wave, 2u);
    EXPECT_EQ(find(result, "api").dependencies, Names{"cache"});
    EXPECT_EQ(find(result, "api").closure.cpu_millicores, 3000u);
    EXPECT_EQ(find(result, "db").closure, find(result, "db").own);
}

TEST(Resolution, DiamondCountsSharedDependencyOnce) {
    const std::vector<ServiceContract> contracts{
        service("top", {{"left"}, {"right"}}, 100),
        service("left", {{"base"}}, 200),
        service("right", {{"base"}}, 400),
        service("base", {}, 800),
    };
    const ResolutionResult result = resolve_dependencies(contracts);
    ASSERT_TRUE(result.ok()) << render(result.diagnostics);
    EXPECT_EQ(wave_names(result), (std::vector<Names>{{"base"}, {"left", "right"}, {"top"}}));
    EXPECT_EQ(find(result, "top").closure.cpu_millicores, 1500u);  // not 2300: base counted once
    EXPECT_EQ(find(result, "top").closure.memory_bytes, 4 * kGiB);
    EXPECT_EQ(find(result, "left").closure.cpu_millicores, 1000u);
    EXPECT_EQ(result.total.cpu_millicores, 1500u);
}

TEST(Resolution, WaveEnvelopesAccumulate) {
    const std::vector<ServiceContract> contracts{service("a", {}, 100), service("b", {}, 200),
                                                 service("c", {{"a"}, {"b"}}, 400)};
    const ResolutionResult result = resolve_dependencies(contracts);
    ASSERT_EQ(result.waves.size(), 2u);
    EXPECT_EQ(result.waves[0].envelope.cpu_millicores, 300u);
    EXPECT_EQ(result.waves[0].cumulative.cpu_millicores, 300u);
    EXPECT_EQ(result.waves[1].envelope.cpu_millicores, 400u);
    EXPECT_EQ(result.waves[1].cumulative, result.total);
}

TEST(Resolution, TiesAreBrokenByName) {
    const std::vector<ServiceContract> contracts{service("zeta"), service("alpha", {{"zeta"}}), service("mid")};
    const ResolutionResult result = resolve_dependencies(contracts);
    EXPECT_EQ(order_of(result), (Names{"mid", "zeta", "alpha"}));
    EXPECT_EQ(wave_names(result), (std::vector<Names>{{"mid", "zeta"}, {"alpha"}}));
}

TEST(Resolution, IsIndependentOfInputOrder) {
    std::vector<ServiceContract> contracts{
        service("gateway", {{"auth"}, {"search"}, {"metrics", true}}, 1500),
        service("auth", {{"users"}, {"cache"}}, 500),
        service("search", {{"index"}, {"cache"}}, 2000),
        service("index", {{"blob"}}, 4000),
        service("users", {{"postgres"}}, 250),
        service("cache", {}, 1000),
        service("postgres", {{"blob"}}, 2000),
        service("blob", {}, 750),
        service("metrics", {}, 100),
        service("batch", {{"index"}, {"users"}}, 3000),
    };
    const ResolutionResult reference = resolve_dependencies(contracts);
    ASSERT_TRUE(reference.ok()) << render(reference.diagnostics);
    std::mt19937_64 rng(2024);
    for (int trial = 0; trial < 50; ++trial) {
        std::shuffle(contracts.begin(), contracts.end(), rng);
        const ResolutionResult result = resolve_dependencies(contracts);
        ASSERT_EQ(order_of(result), order_of(reference));
        ASSERT_EQ(wave_names(result), wave_names(reference));
        for (std::size_t i = 0; i < result.order.size(); ++i) {
            ASSERT_EQ(result.order[i].closure, reference.order[i].closure);
            ASSERT_EQ(result.order[i].wave, reference.order[i].wave);
        }
    }
    EXPECT_EQ(find(reference, "gateway").wave, 4u);  // gateway <- search <- index <- blob, but auth <- users <- postgres <- blob is longer
    EXPECT_EQ(find(reference, "gateway").closure.cpu_millicores, 1500u + 500 + 2000 + 4000 + 250 + 1000 + 2000 + 750 + 100);
}

TEST(Resolution, LongChainOfServices) {
    constexpr std::size_t kServices = 2000;
    std::vector<ServiceContract> contracts;
    for (std::size_t i = 0; i < kServices; ++i) {
        std::vector<Dep> deps;
        if (i > 0) {
            deps.push_back({"s" + std::to_string(i - 1)});
        }
        contracts.push_back(service("s" + std::to_string(i), deps, 1));
    }
    const ResolutionResult result = resolve_dependencies(contracts);
    ASSERT_TRUE(result.ok());
    EXPECT_EQ(result.waves.size(), kServices);
    EXPECT_EQ(result.order.back().name, "s" + std::to_string(kServices - 1));
    EXPECT_EQ(result.order.back().closure.cpu_millicores, kServices);
}

// ---------------------------------------------------------------------------- missing and duplicate services

TEST(Resolution, MissingHardDependencyIsAnError) {
    const std::vector<ServiceContract> contracts{service("app", {{"databse"}}), service("database")};
    const ResolutionResult result = resolve_dependencies(contracts);
    EXPECT_FALSE(result.ok());
    const Diagnostic* d = find_diagnostic(result.diagnostics, DiagnosticCode::unresolved_reference,
                                          "app/spec.dependencies[0]");
    ASSERT_NE(d, nullptr) << render(result.diagnostics);
    EXPECT_EQ(d->message, "'app' depends on 'databse', which is not part of this deployment");
    EXPECT_EQ(d->hint, "did you mean 'database'?");
    EXPECT_EQ(order_of(result), (Names{"app", "database"}));  // the dangling edge is dropped
}

TEST(Resolution, MissingOptionalDependencyIsAWarning) {
    const std::vector<ServiceContract> contracts{service("app", {{"db"}, {"tracing", true}}), service("db")};
    const ResolutionResult result = resolve_dependencies(contracts);
    EXPECT_TRUE(result.ok()) << render(result.diagnostics);
    const Diagnostic* d = find_diagnostic(result.diagnostics, DiagnosticCode::ineffective_setting,
                                          "app/spec.dependencies[1]");
    ASSERT_NE(d, nullptr);
    EXPECT_EQ(d->severity, Severity::warning);
    EXPECT_EQ(find(result, "app").dependencies, Names{"db"});
}

TEST(Resolution, PresentOptionalDependencyIsOrdered) {
    const std::vector<ServiceContract> contracts{service("app", {{"tracing", true}}), service("tracing")};
    const ResolutionResult result = resolve_dependencies(contracts);
    EXPECT_TRUE(result.diagnostics.empty());
    EXPECT_EQ(order_of(result), (Names{"tracing", "app"}));
}

TEST(Resolution, DuplicateServiceNamesAreAnError) {
    const std::vector<ServiceContract> contracts{service("db", {}, 100), service("db", {}, 900), service("app", {{"db"}})};
    const ResolutionResult result = resolve_dependencies(contracts);
    EXPECT_FALSE(result.ok());
    EXPECT_NE(find_diagnostic(result.diagnostics, DiagnosticCode::duplicate_entry, "db/metadata.name"), nullptr);
    EXPECT_EQ(find(result, "db").own.cpu_millicores, 100u);  // the first declaration wins
}

// ---------------------------------------------------------------------------- cyclic graph faults

TEST(CyclicFaults, TwoServiceCycle) {
    const std::vector<ServiceContract> contracts{service("a", {{"b"}}), service("b", {{"a"}})};
    const ResolutionResult result = resolve_dependencies(contracts);
    EXPECT_FALSE(result.ok());
    ASSERT_EQ(result.cycles.size(), 1u);
    EXPECT_EQ(result.cycles[0].members, (Names{"a", "b"}));
    EXPECT_EQ(result.cycles[0].path, (Names{"a", "b", "a"}));
    EXPECT_TRUE(result.order.empty());
    EXPECT_TRUE(result.blocked.empty());
    const Diagnostic* d = find_diagnostic(result.diagnostics, DiagnosticCode::dependency_cycle, "a/spec.dependencies[0]");
    ASSERT_NE(d, nullptr) << render(result.diagnostics);
    EXPECT_EQ(d->message, "circular dependency: a -> b -> a");
    EXPECT_FALSE(d->hint.empty());
}

TEST(CyclicFaults, ThreeServiceCycleReportsConcretePath) {
    const std::vector<ServiceContract> contracts{service("gamma", {{"alpha"}}), service("alpha", {{"beta"}}),
                                                 service("beta", {{"gamma"}})};
    const ResolutionResult result = resolve_dependencies(contracts);
    ASSERT_EQ(result.cycles.size(), 1u);
    EXPECT_EQ(result.cycles[0].path, (Names{"alpha", "beta", "gamma", "alpha"}));
    EXPECT_EQ(count_code(result, DiagnosticCode::dependency_cycle), 1u);
}

TEST(CyclicFaults, SelfDependency) {
    const std::vector<ServiceContract> contracts{service("loop", {{"db"}, {"loop"}}), service("db")};
    const ResolutionResult result = resolve_dependencies(contracts);
    EXPECT_FALSE(result.ok());
    ASSERT_EQ(result.cycles.size(), 1u);
    EXPECT_EQ(result.cycles[0].members, Names{"loop"});
    EXPECT_EQ(result.cycles[0].path, (Names{"loop", "loop"}));
    const Diagnostic* d =
        find_diagnostic(result.diagnostics, DiagnosticCode::dependency_cycle, "loop/spec.dependencies[1]");
    ASSERT_NE(d, nullptr) << render(result.diagnostics);
    EXPECT_EQ(d->message, "'loop' depends on itself");
    EXPECT_EQ(order_of(result), Names{"db"});
}

TEST(CyclicFaults, ReportsShortestCycleInsideLargerComponent) {
    // a -> b -> c -> a and b -> a: one SCC {a, b, c}; the shortest cycle through a is a -> b -> a.
    const std::vector<ServiceContract> contracts{service("a", {{"b"}}), service("b", {{"c"}, {"a"}}),
                                                 service("c", {{"a"}})};
    const ResolutionResult result = resolve_dependencies(contracts);
    ASSERT_EQ(result.cycles.size(), 1u);
    EXPECT_EQ(result.cycles[0].members, (Names{"a", "b", "c"}));
    EXPECT_EQ(result.cycles[0].path, (Names{"a", "b", "a"}));
    const Diagnostic* d = find_diagnostic(result.diagnostics, DiagnosticCode::dependency_cycle, "a/spec.dependencies[0]");
    ASSERT_NE(d, nullptr);
    EXPECT_EQ(d->message, "circular dependency: a -> b -> a (cycle group: 'a', 'b', 'c')");
}

TEST(CyclicFaults, FigureEightIsOneComponent) {
    // Two cycles sharing hub: hub <-> left and hub <-> right.
    const std::vector<ServiceContract> contracts{service("hub", {{"left"}, {"right"}}), service("left", {{"hub"}}),
                                                 service("right", {{"hub"}})};
    const ResolutionResult result = resolve_dependencies(contracts);
    ASSERT_EQ(result.cycles.size(), 1u);
    EXPECT_EQ(result.cycles[0].members, (Names{"hub", "left", "right"}));
    EXPECT_EQ(result.cycles[0].path, (Names{"hub", "left", "hub"}));
}

TEST(CyclicFaults, DisjointCyclesAreReportedSeparatelyInOrder) {
    const std::vector<ServiceContract> contracts{
        service("y", {{"x"}}), service("x", {{"y"}}), service("healthy"),
        service("b", {{"a"}}), service("a", {{"b"}}),
    };
    const ResolutionResult result = resolve_dependencies(contracts);
    ASSERT_EQ(result.cycles.size(), 2u);
    EXPECT_EQ(result.cycles[0].members, (Names{"a", "b"}));
    EXPECT_EQ(result.cycles[1].members, (Names{"x", "y"}));
    EXPECT_EQ(count_code(result, DiagnosticCode::dependency_cycle), 2u);
    EXPECT_EQ(order_of(result), Names{"healthy"});
}

TEST(CyclicFaults, DownstreamServicesAreBlocked) {
    const std::vector<ServiceContract> contracts{
        service("app", {{"cache"}, {"api"}}), service("api", {{"db"}}), service("db", {{"api"}}),
        service("worker", {{"app"}}), service("cache"), service("metrics"),
    };
    const ResolutionResult result = resolve_dependencies(contracts);
    EXPECT_FALSE(result.ok());
    ASSERT_EQ(result.cycles.size(), 1u);
    EXPECT_EQ(result.cycles[0].members, (Names{"api", "db"}));
    EXPECT_EQ(result.blocked, (Names{"app", "worker"}));
    EXPECT_EQ(order_of(result), (Names{"cache", "metrics"}));
    EXPECT_EQ(count_code(result, DiagnosticCode::dependency_cycle), 3u);

    const Diagnostic* app = find_diagnostic(result.diagnostics, DiagnosticCode::dependency_cycle, "app/spec.dependencies[1]");
    ASSERT_NE(app, nullptr) << render(result.diagnostics);
    EXPECT_EQ(app->message,
              "'app' cannot be scheduled because it depends on 'api', which is part of or blocked by a dependency cycle");
    const Diagnostic* worker =
        find_diagnostic(result.diagnostics, DiagnosticCode::dependency_cycle, "worker/spec.dependencies[0]");
    ASSERT_NE(worker, nullptr);
    EXPECT_NE(worker->message.find("depends on 'app'"), std::string::npos);
}

TEST(CyclicFaults, DependenciesOfACycleRemainSchedulable) {
    const std::vector<ServiceContract> contracts{service("a", {{"b"}, {"base"}}), service("b", {{"a"}, {"base"}}),
                                                 service("base")};
    const ResolutionResult result = resolve_dependencies(contracts);
    EXPECT_EQ(order_of(result), Names{"base"});
    EXPECT_TRUE(result.blocked.empty());
    EXPECT_EQ(result.total, find(result, "base").own);
}

TEST(CyclicFaults, CycleIsDetectedRegardlessOfInputOrder) {
    std::vector<ServiceContract> contracts{service("p", {{"q"}}), service("q", {{"r"}}), service("r", {{"s"}}),
                                           service("s", {{"q"}}), service("t", {{"p"}}), service("u")};
    std::mt19937_64 rng(99);
    for (int trial = 0; trial < 30; ++trial) {
        std::shuffle(contracts.begin(), contracts.end(), rng);
        const ResolutionResult result = resolve_dependencies(contracts);
        ASSERT_EQ(result.cycles.size(), 1u);
        ASSERT_EQ(result.cycles[0].path, (Names{"q", "r", "s", "q"}));
        ASSERT_EQ(result.blocked, (Names{"p", "t"}));
        ASSERT_EQ(order_of(result), Names{"u"});
    }
}

TEST(CyclicFaults, LargeRing) {
    constexpr std::size_t kServices = 5000;
    std::vector<ServiceContract> contracts;
    for (std::size_t i = 0; i < kServices; ++i) {
        contracts.push_back(service("svc-" + std::to_string(i), {{"svc-" + std::to_string((i + 1) % kServices)}}));
    }
    const ResolutionResult result = resolve_dependencies(contracts);
    ASSERT_EQ(result.cycles.size(), 1u);
    EXPECT_EQ(result.cycles[0].members.size(), kServices);
    EXPECT_EQ(result.cycles[0].path.size(), kServices + 1);
    EXPECT_EQ(result.cycles[0].path.front(), "svc-0");
    EXPECT_EQ(result.cycles[0].path[1], "svc-1");
    EXPECT_TRUE(result.order.empty());
}

TEST(CyclicFaults, RandomGraphsPartitionEveryService) {
    std::mt19937_64 rng(1234);
    std::bernoulli_distribution edge(0.08);
    for (int trial = 0; trial < 100; ++trial) {
        std::vector<ServiceContract> contracts;
        constexpr std::size_t kServices = 20;
        for (std::size_t i = 0; i < kServices; ++i) {
            std::vector<Dep> deps;
            for (std::size_t j = 0; j < kServices; ++j) {
                if (edge(rng)) {
                    deps.push_back({"n" + std::to_string(j)});
                }
            }
            contracts.push_back(service("n" + std::to_string(i), deps));
        }
        const ResolutionResult result = resolve_dependencies(contracts);
        std::set<std::string> seen;
        for (const auto& s : result.order) {
            ASSERT_TRUE(seen.insert(s.name).second);
            for (const auto& dependency : s.dependencies) {
                ASSERT_TRUE(seen.count(dependency)) << s.name << " ordered before its dependency " << dependency;
            }
        }
        for (const auto& cycle : result.cycles) {
            for (const auto& member : cycle.members) {
                ASSERT_TRUE(seen.insert(member).second);
            }
            ASSERT_EQ(cycle.path.front(), cycle.path.back());
        }
        for (const auto& name : result.blocked) {
            ASSERT_TRUE(seen.insert(name).second);
        }
        ASSERT_EQ(seen.size(), kServices) << "every service is ordered, cyclic, or blocked exactly once";
        ASSERT_EQ(result.ok(), result.cycles.empty());
    }
}

TEST(CyclicFaults, DiagnosticPointsAtDependencyEntryInSource) {
    const std::string api_source = std::string(fixtures::kBaseYaml) + "  dependencies:\n    - db\n";
    std::string db_source = std::string(fixtures::kBaseYaml) + "  dependencies:\n    - cache\n    - api\n";
    db_source.replace(db_source.find("name: svc"), 9, "name: db");
    std::string api_named = api_source;
    api_named.replace(api_named.find("name: svc"), 9, "name: api");

    const ContractResult api = parse_contract(api_named);
    const ContractResult db = parse_contract(db_source);
    ASSERT_TRUE(api.ok() && db.ok()) << render(api.diagnostics) << render(db.diagnostics);

    const std::vector<ServiceContract> contracts{*db.contract, *api.contract, service("cache")};
    const ResolutionResult result = resolve_dependencies(contracts);
    ASSERT_EQ(result.cycles.size(), 1u);
    const Diagnostic* d = find_diagnostic(result.diagnostics, DiagnosticCode::dependency_cycle, "api/spec.dependencies[0]");
    ASSERT_NE(d, nullptr) << render(result.diagnostics);
    EXPECT_EQ(d->location.line, 20u);
    EXPECT_EQ(d->location.column, 7u);
    EXPECT_EQ(format_diagnostic(*d, "api.yaml", api_named),
              "api.yaml:20:7: error[E0110]: api/spec.dependencies[0]: circular dependency: api -> db -> api\n"
              " 20 |     - db\n"
              "    |       ^\n"
              "    = help: remove or reverse one of these dependencies; services in a cycle can never become ready\n");
}

// ---------------------------------------------------------------------------- bin packing

TEST(BinPacking, FirstFitDecreasingByDominantShare) {
    const std::vector<ServiceContract> contracts{
        service("a", {}, 3000, 2 * kGiB), service("b", {}, 2000, 4 * kGiB), service("c", {}, 2000, 2 * kGiB),
        service("d", {}, 1000, 1 * kGiB), service("e", {}, 1000, 6 * kGiB),
    };
    const ResourceEnvelope node{4000, 8 * kGiB, 0, 0, 0};
    const PackingPlan plan = pack_services(resolve_dependencies(contracts), node);
    EXPECT_TRUE(plan.diagnostics.empty());
    ASSERT_EQ(plan.bins.size(), 3u);
    EXPECT_EQ(plan.bins[0].services, (Names{"a", "e"}));
    EXPECT_EQ(plan.bins[0].used, node);  // packed exactly full
    EXPECT_EQ(plan.bins[1].services, (Names{"b", "c"}));
    EXPECT_EQ(plan.bins[2].services, Names{"d"});
    EXPECT_EQ(plan.lower_bound, 3u);  // ceil(9000m / 4000m)
}

TEST(BinPacking, OversizedServicesAreReported) {
    ServiceContract gpu = service("trainer", {}, 2000, 4 * kGiB);
    gpu.resources.vram = VramRequirement{24 * kGiB, 1, GpuVendor::nvidia};
    const std::vector<ServiceContract> contracts{gpu, service("web", {}, 500, kGiB),
                                                 service("bigmem", {}, 500, 64 * kGiB)};
    const PackingPlan plan = pack_services(resolve_dependencies(contracts), ResourceEnvelope{8000, 32 * kGiB, 0, 0, 0});
    EXPECT_EQ(plan.unplaced, (Names{"bigmem", "trainer"}));
    ASSERT_EQ(plan.bins.size(), 1u);
    EXPECT_EQ(plan.bins[0].services, Names{"web"});
    const Diagnostic* d = find_diagnostic(plan.diagnostics, DiagnosticCode::resource_exceeds_capacity,
                                          "trainer/spec.resources");
    ASSERT_NE(d, nullptr);
    EXPECT_EQ(d->message, "service 'trainer' does not fit on an empty node (vram 24GiB > 0B, gpus 1 > 0)");
    const Diagnostic* mem = find_diagnostic(plan.diagnostics, DiagnosticCode::resource_exceeds_capacity,
                                            "bigmem/spec.resources");
    ASSERT_NE(mem, nullptr);
    EXPECT_NE(mem->message.find("memory 64GiB > 32GiB"), std::string::npos);
}

TEST(BinPacking, EmptyResolution) {
    const PackingPlan plan = pack_services(ResolutionResult{}, ResourceEnvelope{1000, kGiB, 0, 0, 0});
    EXPECT_TRUE(plan.bins.empty());
    EXPECT_EQ(plan.lower_bound, 0u);
}

TEST(BinPacking, RandomDeploymentsRespectCapacityAndAreDeterministic) {
    std::mt19937_64 rng(77);
    std::uniform_int_distribution<std::uint32_t> cpu(100, 4000);
    std::uniform_int_distribution<std::uint64_t> memory(1, 16);
    const ResourceEnvelope node{8000, 32 * kGiB, 0, 0, 0};
    for (int trial = 0; trial < 40; ++trial) {
        std::vector<ServiceContract> contracts;
        for (int i = 0; i < 40; ++i) {
            contracts.push_back(service("s" + std::to_string(i), {}, cpu(rng), memory(rng) * kGiB));
        }
        const PackingPlan plan = pack_services(resolve_dependencies(contracts), node);
        ASSERT_TRUE(plan.unplaced.empty());
        std::set<std::string> placed;
        for (const NodeBin& bin : plan.bins) {
            ASSERT_TRUE(bin.used.fits_within(node));
            ResourceEnvelope sum;
            for (const std::string& name : bin.services) {
                ASSERT_TRUE(placed.insert(name).second);
                sum += envelope_of(*std::find_if(contracts.begin(), contracts.end(),
                                                 [&](const ServiceContract& c) { return c.metadata.name == name; }));
            }
            ASSERT_EQ(sum, bin.used);
        }
        ASSERT_EQ(placed.size(), contracts.size());
        ASSERT_GE(plan.bins.size(), plan.lower_bound);

        std::shuffle(contracts.begin(), contracts.end(), rng);
        const PackingPlan again = pack_services(resolve_dependencies(contracts), node);
        ASSERT_EQ(again.bins.size(), plan.bins.size());
        for (std::size_t b = 0; b < plan.bins.size(); ++b) {
            ASSERT_EQ(again.bins[b].services, plan.bins[b].services);
        }
    }
}

}  // namespace
