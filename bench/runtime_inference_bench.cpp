// Inference benchmark: tokens/sec and memory footprint of the optimized engine versus the naive
// sequential loader, on a synthetic Llama-shaped checkpoint.
//
//   blackbox_inference_bench                 # generate the model, run every mode, print a table
//   blackbox_inference_bench --mode kernels  # kernel micro-benchmarks only
//
// Every mode runs in its own child process so that its peak memory is measured in isolation:
//   naive            NaiveSequentialModel: per token, ifstream-read every tensor into fresh
//                    vectors, scalar loops, contiguous KV cache sized for max_context.
//   streamed         Transformer + AVX2 + paged KV, weights through the double-buffered
//                    WeightStreamer (direct asynchronous I/O): ~2 layers of weights in memory.
//   resident         Transformer + AVX2 + paged KV, weights memory-mapped (all resident).
//   resident-scalar  as resident, with the SIMD kernels disabled (isolates the AVX2 speedup).
// Each child prints one "RESULT key=value ..." line; the parent tabulates them and checks that
// every mode generated the same greedy tokens.
//
// Build with the release preset (no sanitizers) for meaningful numbers.

#include "blackbox/runtime/kernels.hpp"
#include "blackbox/runtime/naive_model.hpp"
#include "blackbox/runtime/thread_pool.hpp"
#include "blackbox/runtime/transformer.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <iostream>
#include <map>
#include <random>
#include <sstream>
#include <string>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef PSAPI_VERSION
#define PSAPI_VERSION 2
#endif
#include <windows.h>
#include <psapi.h>
#define BB_POPEN _popen
#define BB_PCLOSE _pclose
#else
#include <sys/resource.h>
#define BB_POPEN popen
#define BB_PCLOSE pclose
#endif

namespace {

using namespace blackbox::runtime;
using Clock = std::chrono::steady_clock;

bool disable_power_throttling();

struct Options {
    std::string mode = "all";
    std::filesystem::path model;
    ModelConfig config;
    DType dtype = DType::BF16;
    std::uint32_t prompt = 32;
    std::uint32_t generate = 32;
    unsigned threads = 0;
    std::filesystem::path self;
};

struct Memory {
    double peak_working_set_mb = 0;  ///< Peak resident memory.
    double peak_private_mb = 0;      ///< Peak committed private memory (heap, pinned buffers...).
};

Memory process_memory() {
    Memory m;
#if defined(_WIN32)
    PROCESS_MEMORY_COUNTERS pmc{};
    if (K32GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc))) {
        m.peak_working_set_mb = static_cast<double>(pmc.PeakWorkingSetSize) / (1024.0 * 1024.0);
        m.peak_private_mb = static_cast<double>(pmc.PeakPagefileUsage) / (1024.0 * 1024.0);
    }
#else
    rusage usage{};
    if (getrusage(RUSAGE_SELF, &usage) == 0) {
        m.peak_working_set_mb = static_cast<double>(usage.ru_maxrss) / 1024.0;  // Linux: KiB.
    }
#endif
    return m;
}

double seconds(Clock::duration d) { return std::chrono::duration<double>(d).count(); }
double mib(std::uint64_t bytes) { return static_cast<double>(bytes) / (1024.0 * 1024.0); }

std::vector<std::uint32_t> prompt_tokens(const Options& o) {
    std::mt19937 rng(38);
    std::vector<std::uint32_t> t(o.prompt);
    for (std::uint32_t& x : t) {
        x = static_cast<std::uint32_t>(rng() % o.config.vocab);  // < vocab
    }
    return t;
}

/// FNV-1a over the generated tokens: equal hashes = identical generations.
std::uint64_t token_hash(const std::vector<std::uint32_t>& tokens) {
    std::uint64_t h = 1469598103934665603ull;
    for (const std::uint32_t t : tokens) {
        h = (h ^ t) * 1099511628211ull;
    }
    return h;
}

// ------------------------------------------------------------------------------------- modes

void run_naive(const Options& o) {
    NaiveSequentialModel naive(o.model, o.config);
    const std::vector<std::uint32_t> prompt = prompt_tokens(o);
    std::vector<float> logits;
    const auto t0 = Clock::now();
    for (const std::uint32_t t : prompt) {
        logits = naive.forward(t);
    }
    const auto t1 = Clock::now();
    std::vector<std::uint32_t> generated;
    for (std::uint32_t i = 0; i < o.generate; ++i) {
        generated.push_back(Transformer::argmax(logits));
        logits = naive.forward(generated.back());
    }
    const auto t2 = Clock::now();
    const Memory m = process_memory();
    std::printf("RESULT mode=naive prefill_tps=%.3f decode_tps=%.3f peak_ws_mb=%.1f peak_private_mb=%.1f "
                "kv_mb=%.1f weights_in_memory_mb=%.1f read_gb=%.2f tokens=%016llx\n",
                o.prompt / seconds(t1 - t0), o.generate / seconds(t2 - t1), m.peak_working_set_mb, m.peak_private_mb,
                mib(naive.kv_bytes()), 0.0, static_cast<double>(naive.bytes_read()) / 1e9,
                static_cast<unsigned long long>(token_hash(generated)));
}

void run_engine(const Options& o, bool streamed, bool scalar) {
    if (scalar) {
        kernels::set_isa(kernels::Isa::scalar);
    }
    const SafetensorsFile file = SafetensorsFile::open(o.model);
    ThreadPool pool(o.threads);
    KvCacheConfig kc;
    kc.layers = o.config.layers;
    kc.kv_heads = o.config.kv_heads;
    kc.head_dim = o.config.head_dim();
    kc.block_tokens = 16;
    kc.max_blocks_per_sequence = (o.config.max_context + 15) / 16;
    kc.num_blocks = kc.max_blocks_per_sequence;
    kc.max_sequences = 1;
    PagedKvCache cache(kc);
    Transformer model(o.config, file, cache, &pool, 64);
    std::unique_ptr<AsyncFileReader> reader;
    std::unique_ptr<WeightSource> weights;
    if (streamed) {
        reader = std::make_unique<AsyncFileReader>(AsyncFileReader::open(o.model, {}));
        weights = std::make_unique<StreamedWeights>(file, o.config, *reader, StreamingConfig{});
    } else {
        weights = std::make_unique<ResidentWeights>(file, o.config);
    }
    SeqId seq = 0;
    if (cache.create(seq)) {
        std::fprintf(stderr, "cannot create sequence\n");
        std::exit(1);
    }
    std::vector<float> logits(o.config.vocab);
    const std::vector<std::uint32_t> prompt = prompt_tokens(o);
    const auto t0 = Clock::now();
    if (const std::error_code ec = model.forward(seq, prompt, *weights, logits)) {
        std::fprintf(stderr, "prefill failed: %s\n", ec.message().c_str());
        std::exit(1);
    }
    const auto t1 = Clock::now();
    std::vector<std::uint32_t> generated;
    for (std::uint32_t i = 0; i < o.generate; ++i) {
        generated.push_back(Transformer::argmax(logits));
        const std::uint32_t one[] = {generated.back()};
        if (const std::error_code ec = model.forward(seq, one, *weights, logits)) {
            std::fprintf(stderr, "decode failed: %s\n", ec.message().c_str());
            std::exit(1);
        }
    }
    const auto t2 = Clock::now();
    const Memory m = process_memory();
    double weights_mb = 0;
    if (streamed) {
        const auto& s = static_cast<StreamedWeights&>(*weights).streamer();
        weights_mb = mib(s.slot_bytes() * s.buffers());
    } else {
        weights_mb = mib(file.mapping().size());
    }
    const char* name = streamed ? "streamed" : scalar ? "resident-scalar" : "resident";
    StreamingStats st;
    if (streamed) {
        st = static_cast<StreamedWeights&>(*weights).streamer().stats();
    }
    const auto as_ms = [](std::chrono::nanoseconds d) { return static_cast<double>(d.count()) / 1e6; };
    std::printf("RESULT mode=%s prefill_tps=%.3f decode_tps=%.3f peak_ws_mb=%.1f peak_private_mb=%.1f "
                "kv_mb=%.1f weights_in_memory_mb=%.1f read_gb=%.2f tokens=%016llx isa=%s threads=%u "
                "overlap=%.4f io_ms=%.1f stall_ms=%.1f first_stall_ms=%.1f layers_loaded=%llu\n",
                name, o.prompt / seconds(t1 - t0), o.generate / seconds(t2 - t1), m.peak_working_set_mb,
                m.peak_private_mb, mib(cache.used_bytes()), weights_mb, static_cast<double>(st.bytes_read) / 1e9,
                static_cast<unsigned long long>(token_hash(generated)), kernels::isa_name(kernels::active_isa()),
                pool.size(), streamed ? st.overlap_efficiency() : 0.0, as_ms(st.io_time), as_ms(st.stall_time),
                as_ms(st.first_stall), static_cast<unsigned long long>(st.layers_loaded));
}

void run_kernels_for(const Options& o, std::size_t rows, std::size_t cols);

void run_kernels(const Options& o) {
    // An MLP matrix ([ffn, dim]: may fit in the last-level cache) and the LM head ([vocab, dim]:
    // larger than any cache, so it measures DRAM bandwidth — what decode is actually bound by).
    run_kernels_for(o, o.config.ffn, o.config.dim);
    run_kernels_for(o, o.config.vocab, o.config.dim);
}

void run_kernels_for(const Options& o, std::size_t rows, std::size_t cols) {
    std::vector<std::uint16_t> w(rows * cols);
    std::mt19937 rng(1);
    std::uniform_real_distribution<float> dist(-0.05f, 0.05f);
    for (std::uint16_t& v : w) {
        v = kernels::f32_to_bf16(dist(rng));
    }
    std::vector<float> x(cols, 0.5f);
    std::vector<float> y(rows);
    const kernels::Matrix m{w.data(), DType::BF16, rows, cols};
    ThreadPool pool(o.threads);
    const auto bench = [&](const char* label, kernels::Isa isa, ThreadPool* p) {
        kernels::set_isa(isa);
        int iterations = 0;
        const auto start = Clock::now();
        while (Clock::now() - start < std::chrono::milliseconds(500)) {
            kernels::gemv(m, x.data(), y.data(), p);
            ++iterations;
        }
        const double s = seconds(Clock::now() - start) / iterations;
        const double flops = 2.0 * static_cast<double>(rows * cols);  // One multiply-add per weight.
        const double bytes = static_cast<double>(rows * cols * sizeof(std::uint16_t));
        std::printf("KERNEL gemv_bf16 %zux%zu %-24s %8.3f ms  %7.2f GFLOP/s  %7.2f GB/s of weights\n", rows, cols, label,
                    s * 1e3, flops / s / 1e9, bytes / s / 1e9);
    };
    bench("scalar, 1 thread", kernels::Isa::scalar, nullptr);
    if (kernels::best_isa() == kernels::Isa::avx2) {
        bench("avx2, 1 thread", kernels::Isa::avx2, nullptr);
        bench(("avx2, " + std::to_string(pool.size()) + " threads").c_str(), kernels::Isa::avx2, &pool);
    }
    // Batched prefill GEMM: weight reuse across tokens.
    if (kernels::best_isa() == kernels::Isa::avx2) {
        kernels::set_isa(kernels::Isa::avx2);
        constexpr std::size_t kBatch = 32;
        std::vector<float> xb(kBatch * cols, 0.25f);
        std::vector<float> yb(kBatch * rows);
        int iterations = 0;
        const auto start = Clock::now();
        while (Clock::now() - start < std::chrono::milliseconds(500)) {
            kernels::gemm(m, xb.data(), kBatch, yb.data(), &pool);
            ++iterations;
        }
        const double s = seconds(Clock::now() - start) / iterations;
        std::printf("KERNEL gemm_bf16 %zux%zu x%zu avx2, %u threads   %8.3f ms  %7.2f GFLOP/s\n", rows, cols, kBatch,
                    pool.size(), s * 1e3, 2.0 * static_cast<double>(rows * cols * kBatch) / s / 1e9);
        // Re-measure GEMV right after the all-core GEMM: on a power-limited laptop CPU the GEMM can
        // drop the package into a lower power state, which this line makes visible.
        bench(("avx2, " + std::to_string(pool.size()) + " thr, after gemm").c_str(), kernels::Isa::avx2, &pool);
    }
}

// ------------------------------------------------------------------------------------ driver

std::map<std::string, std::string> parse_result(const std::string& line) {
    std::map<std::string, std::string> kv;
    std::istringstream in(line.substr(7));
    std::string field;
    while (in >> field) {
        const auto eq = field.find('=');
        if (eq != std::string::npos) {
            kv[field.substr(0, eq)] = field.substr(eq + 1);
        }
    }
    return kv;
}

std::string run_child(const Options& o, const std::string& mode) {
    std::ostringstream cmd;
    cmd << o.self.string() << " --mode " << mode << " --model " << o.model.string() << " --dim " << o.config.dim
        << " --layers " << o.config.layers << " --heads " << o.config.heads << " --kv-heads " << o.config.kv_heads
        << " --ffn " << o.config.ffn << " --vocab " << o.config.vocab << " --context " << o.config.max_context
        << " --prompt " << o.prompt << " --generate " << o.generate << " --threads " << o.threads;
    std::FILE* pipe = BB_POPEN(cmd.str().c_str(), "r");
    if (pipe == nullptr) {
        return {};
    }
    std::string out;
    char buf[512];
    while (std::fgets(buf, sizeof(buf), pipe) != nullptr) {
        out += buf;
    }
    BB_PCLOSE(pipe);
    std::cout << out << std::flush;
    return out;
}

int run_all(Options o) {
    if (o.model.empty()) {
        o.model = std::filesystem::temp_directory_path() / "bb-inference-bench.safetensors";
    }
    const std::uint64_t params = o.config.parameters();
    std::printf("power throttling (EcoQoS) disabled: %s\n", disable_power_throttling() ? "yes" : "no");
    std::printf("model: dim=%u layers=%u heads=%u kv_heads=%u ffn=%u vocab=%u context=%u  %.1fM params, %s\n",
                o.config.dim, o.config.layers, o.config.heads, o.config.kv_heads, o.config.ffn, o.config.vocab,
                o.config.max_context, static_cast<double>(params) / 1e6, std::string(dtype_name(o.dtype)).c_str());
    bool regenerate = true;
    if (std::filesystem::exists(o.model)) {
        try {
            const SafetensorsFile existing = SafetensorsFile::open(o.model);
            const ModelConfig c = ModelConfig::from_metadata(existing.view());
            regenerate = c.dim != o.config.dim || c.layers != o.config.layers || c.ffn != o.config.ffn ||
                         c.vocab != o.config.vocab || c.heads != o.config.heads || c.kv_heads != o.config.kv_heads ||
                         c.max_context != o.config.max_context;
        } catch (const std::exception&) {
            regenerate = true;
        }
    }
    if (regenerate) {
        std::printf("writing %s ...\n", o.model.string().c_str());
        write_synthetic_model(o.model, o.config, o.dtype, 2026);
    }
    std::printf("checkpoint: %.1f MiB\n\n", mib(std::filesystem::file_size(o.model)));
    std::fflush(stdout);

    std::vector<std::map<std::string, std::string>> results;
    for (const char* mode : {"naive", "streamed", "resident", "resident-scalar"}) {
        const std::string out = run_child(o, mode);
        const auto pos = out.find("RESULT ");
        if (pos == std::string::npos) {
            std::fprintf(stderr, "mode %s produced no result\n", mode);
            return 1;
        }
        results.push_back(parse_result(out.substr(pos, out.find('\n', pos) - pos)));
    }
    const double naive_decode = std::stod(results[0]["decode_tps"]);
    std::printf("\n%-16s %12s %12s %10s %12s %12s %10s %10s\n", "mode", "prefill t/s", "decode t/s", "vs naive",
                "peak RSS MB", "private MB", "KV MB", "weights MB");
    for (auto& r : results) {
        std::printf("%-16s %12.2f %12.2f %9.1fx %12.1f %12.1f %10.1f %10.1f\n", r["mode"].c_str(),
                    std::stod(r["prefill_tps"]), std::stod(r["decode_tps"]), std::stod(r["decode_tps"]) / naive_decode,
                    std::stod(r["peak_ws_mb"]), std::stod(r["peak_private_mb"]), std::stod(r["kv_mb"]),
                    std::stod(r["weights_in_memory_mb"]));
    }
    bool same = true;
    for (auto& r : results) {
        same = same && r["tokens"] == results[0]["tokens"];
    }
    std::printf("\ngreedy generations identical across modes: %s\n", same ? "yes" : "NO");
    return same ? 0 : 2;
}

std::uint32_t number(const char* text) { return static_cast<std::uint32_t>(std::strtoul(text, nullptr, 10)); }

/// Opts the process out of Windows power throttling (EcoQoS). Without this, a console benchmark
/// that is not the foreground window can be migrated to efficiency cores mid-run on hybrid
/// (P-core + E-core) CPUs, and later measurements come out several times slower than earlier
/// ones. Returns false where the OS has no such control.
bool disable_power_throttling() {
#if defined(_WIN32)
    PROCESS_POWER_THROTTLING_STATE state{};
    state.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    state.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
    state.StateMask = 0;  // Control EXECUTION_SPEED, and turn it off.
    return SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &state, sizeof(state)) != 0;
#else
    return false;
#endif
}

}  // namespace

int main(int argc, char** argv) {
    (void)disable_power_throttling();
    Options o;
    o.self = std::filesystem::absolute(argv[0]);
    // Default: a ~170M-parameter Llama-shaped model (~330 MiB in BF16).
    o.config.dim = 1024;
    o.config.layers = 12;
    o.config.heads = 16;
    o.config.kv_heads = 4;
    o.config.ffn = 2816;
    o.config.vocab = 16000;
    o.config.max_context = 512;
    for (int i = 1; i + 1 < argc; i += 2) {
        const std::string key = argv[i];
        const char* value = argv[i + 1];
        if (key == "--mode") o.mode = value;
        else if (key == "--model") o.model = value;
        else if (key == "--dim") o.config.dim = number(value);
        else if (key == "--layers") o.config.layers = number(value);
        else if (key == "--heads") o.config.heads = number(value);
        else if (key == "--kv-heads") o.config.kv_heads = number(value);
        else if (key == "--ffn") o.config.ffn = number(value);
        else if (key == "--vocab") o.config.vocab = number(value);
        else if (key == "--context") o.config.max_context = number(value);
        else if (key == "--prompt") o.prompt = number(value);
        else if (key == "--generate") o.generate = number(value);
        else if (key == "--threads") o.threads = number(value);
        else if (key == "--dtype") o.dtype = std::string(value) == "f32" ? DType::F32 : std::string(value) == "f16" ? DType::F16 : DType::BF16;
        else {
            std::fprintf(stderr, "unknown option %s\n", key.c_str());
            return 1;
        }
    }
    try {
        o.config.validate();
        if (o.mode == "all") {
            return run_all(o);
        }
        if (o.mode == "kernels") {
            run_kernels(o);
        } else if (o.mode == "naive") {
            run_naive(o);
        } else if (o.mode == "streamed" || o.mode == "resident" || o.mode == "resident-scalar") {
            run_engine(o, o.mode == "streamed", o.mode == "resident-scalar");
        } else {
            std::fprintf(stderr, "unknown mode %s\n", o.mode.c_str());
            return 1;
        }
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "error: %s\n", e.what());
        return 1;
    }
}
