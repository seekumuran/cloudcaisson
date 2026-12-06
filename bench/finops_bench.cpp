// bb-finops overhead: the primitives (thread CPU clock, charge, scope open/close) and the
// end-to-end cost of metering real bb-runtime decode on a thread pool, with one transaction per
// token (the worst case: every step pays a scope and every worker an attribution switch).
//
// Run from the release preset:  build-release/bench/blackbox_finops_bench

#include "blackbox/finops/meter.hpp"
#include "blackbox/runtime/kv_cache.hpp"
#include "blackbox/runtime/thread_pool.hpp"
#include "blackbox/runtime/transformer.hpp"

#include <benchmark/benchmark.h>

#include <filesystem>
#include <memory>

namespace {

using namespace blackbox;

void BM_ThreadCpuNs(benchmark::State& state) {
    for (auto _ : state) {
        benchmark::DoNotOptimize(finops::thread_cpu_ns());
    }
}
BENCHMARK(BM_ThreadCpuNs);

void BM_ChargeInScope(benchmark::State& state) {
    finops::Collector collector;
    finops::TransactionScope tx(&collector, "bench", "charge");
    for (auto _ : state) {
        finops::charge(finops::Metric::io_write_bytes, 64);
    }
}
BENCHMARK(BM_ChargeInScope);

void BM_ChargeNoTransaction(benchmark::State& state) {
    for (auto _ : state) {
        finops::charge(finops::Metric::io_write_bytes, 64);
    }
}
BENCHMARK(BM_ChargeNoTransaction);

void BM_ScopeOpenClose(benchmark::State& state) {
    finops::Collector collector({.recent_capacity = 1024});
    for (auto _ : state) {
        finops::TransactionScope tx(&collector, "bench", "scope", "acme");
    }
}
BENCHMARK(BM_ScopeOpenClose);

struct Model {
    std::filesystem::path dir = std::filesystem::temp_directory_path() / "bb_finops_bench";
    runtime::ModelConfig config;
    std::unique_ptr<runtime::SafetensorsFile> file;
    std::unique_ptr<runtime::ResidentWeights> weights;

    Model() {
        std::filesystem::create_directories(dir);
        config.vocab = 2048;
        config.dim = 512;
        config.layers = 8;
        config.heads = 8;
        config.kv_heads = 4;
        config.ffn = 1536;
        config.max_context = 2048;
        runtime::write_synthetic_model(dir / "m.safetensors", config, runtime::DType::BF16, 5);
        file = std::make_unique<runtime::SafetensorsFile>(runtime::SafetensorsFile::open(dir / "m.safetensors"));
        weights = std::make_unique<runtime::ResidentWeights>(*file, config);
    }
};

Model& model() {
    static Model m;
    return m;
}

/// Decode steps; arg 0: metering off (null collector), 1: one transaction per token; arg 1: pool threads.
void BM_Decode(benchmark::State& state) {
    Model& m = model();
    runtime::ThreadPool pool(static_cast<unsigned>(state.range(1)));
    runtime::KvCacheConfig k;
    k.layers = m.config.layers;
    k.kv_heads = m.config.kv_heads;
    k.head_dim = m.config.head_dim();
    k.block_tokens = 16;
    k.num_blocks = 256;
    k.max_sequences = 1;
    k.max_blocks_per_sequence = m.config.max_context / 16;
    finops::Collector collector({.recent_capacity = 64});
    finops::Collector* meter = state.range(0) != 0 ? &collector : nullptr;
    std::vector<float> logits(m.config.vocab);
    std::uint32_t token = 1;
    std::uint64_t steps = 0;
    std::unique_ptr<runtime::PagedKvCache> cache;
    std::unique_ptr<runtime::Transformer> engine;
    runtime::SeqId seq = 0;
    auto restart = [&] {
        engine.reset();
        cache = std::make_unique<runtime::PagedKvCache>(k);
        engine = std::make_unique<runtime::Transformer>(m.config, *m.file, *cache, &pool, 8);
        (void)cache->create(seq);
        steps = 0;
    };
    restart();
    for (auto _ : state) {
        if (steps + 1 >= 256) {
            state.PauseTiming();
            restart();
            state.ResumeTiming();
        }
        finops::TransactionScope tx(meter, "decode", "token", "acme");
        const std::uint32_t in[] = {token};
        if (engine->forward(seq, in, *m.weights, logits)) {
            state.SkipWithError("forward failed");
            break;
        }
        finops::charge(finops::Metric::completion_tokens, 1);
        token = runtime::Transformer::argmax(logits) % m.config.vocab;
        ++steps;
    }
    state.SetItemsProcessed(state.iterations());
    if (meter != nullptr) {
        const finops::CollectorSnapshot s = collector.snapshot();
        state.counters["attributed_cpu_ms"] = static_cast<double>(s.finished_self[finops::Metric::cpu_ns]) / 1e6;
        state.counters["coverage_pct"] =
            100.0 * static_cast<double>(s.finished_self[finops::Metric::cpu_ns]) / static_cast<double>(s.process_cpu_ns);
    }
}
BENCHMARK(BM_Decode)->Args({0, 8})->Args({1, 8})->Args({1, 1})->Unit(benchmark::kMillisecond)->MinTime(3.0);

}  // namespace
