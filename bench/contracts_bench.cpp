#include "blackbox/contracts/contract.hpp"
#include "blackbox/contracts/resolution.hpp"

#include "contracts/fixtures.hpp"

#include <benchmark/benchmark.h>

#include <algorithm>
#include <string>
#include <vector>

namespace {

using namespace blackbox::contracts;

void BM_ParseContractYaml(benchmark::State& state) {
    for (auto _ : state) {
        ContractResult result = parse_contract(fixtures::kFullYaml, Format::yaml);
        benchmark::DoNotOptimize(result);
    }
    state.SetBytesProcessed(static_cast<std::int64_t>(state.iterations()) *
                            static_cast<std::int64_t>(fixtures::kFullYaml.size()));
}
BENCHMARK(BM_ParseContractYaml);

void BM_ParseContractJson(benchmark::State& state) {
    for (auto _ : state) {
        ContractResult result = parse_contract(fixtures::kFullJson, Format::json);
        benchmark::DoNotOptimize(result);
    }
    state.SetBytesProcessed(static_cast<std::int64_t>(state.iterations()) *
                            static_cast<std::int64_t>(fixtures::kFullJson.size()));
}
BENCHMARK(BM_ParseContractJson);

void BM_RejectInvalidContract(benchmark::State& state) {
    std::string text(fixtures::kFullYaml);
    text.replace(text.find("cores: 2.5"), 10, "corez: 2.5");
    for (auto _ : state) {
        ContractResult result = parse_contract(text, Format::yaml);
        benchmark::DoNotOptimize(result);
    }
}
BENCHMARK(BM_RejectInvalidContract);

// A layered DAG: service i depends on up to three services from the previous layer.
std::vector<ServiceContract> layered_deployment(std::size_t services) {
    constexpr std::size_t kLayerWidth = 25;
    std::vector<ServiceContract> contracts(services);
    for (std::size_t i = 0; i < services; ++i) {
        ServiceContract& c = contracts[i];
        c.metadata.name = "svc-" + std::to_string(i);
        c.resources.cpu.millicores = static_cast<std::uint32_t>(250 + (i * 37) % 4000);
        c.resources.memory.bytes = (std::uint64_t{1} << 28u) * (1 + i % 16);
        if (i >= kLayerWidth) {
            const std::size_t layer_start = (i / kLayerWidth - 1) * kLayerWidth;
            for (std::size_t k = 0; k < 3; ++k) {
                const std::size_t target = layer_start + (i * 7 + k * 11) % kLayerWidth;
                const std::string name = "svc-" + std::to_string(target);
                if (std::none_of(c.dependencies.begin(), c.dependencies.end(),
                                 [&](const Dependency& d) { return d.service == name; })) {
                    c.dependencies.push_back(Dependency{name, false, SourceLocation{}});
                }
            }
        }
    }
    return contracts;
}

void BM_ResolveDependencies(benchmark::State& state) {
    const auto contracts = layered_deployment(static_cast<std::size_t>(state.range(0)));
    for (auto _ : state) {
        ResolutionResult result = resolve_dependencies(contracts);
        benchmark::DoNotOptimize(result);
    }
    state.SetComplexityN(state.range(0));
}
BENCHMARK(BM_ResolveDependencies)->RangeMultiplier(4)->Range(64, 4096)->Complexity();

void BM_PackServices(benchmark::State& state) {
    const auto contracts = layered_deployment(static_cast<std::size_t>(state.range(0)));
    const ResolutionResult resolution = resolve_dependencies(contracts);
    const ResourceEnvelope node{32'000, std::uint64_t{128} << 30u, 0, 0, 0};
    for (auto _ : state) {
        PackingPlan plan = pack_services(resolution, node);
        benchmark::DoNotOptimize(plan);
    }
}
BENCHMARK(BM_PackServices)->Arg(256)->Arg(4096);

}  // namespace
