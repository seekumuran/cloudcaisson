// "Zero uncontrolled allocations", measured: this executable replaces every global operator new /
// delete with counting versions. After the memory manager is constructed and its tensors are
// registered, a long workload of acquires, releases, evictions, write-backs, trims, scratch
// create/unregister cycles and failed (budget-exhausted, injected-fault) requests must perform
// zero heap allocations. A positive control proves the counter actually sees allocations.

#include "blackbox/runtime/memory_manager.hpp"
#include "blackbox/runtime/thread_pool.hpp"
#include "blackbox/runtime/transformer.hpp"
#include "blackbox/runtime/weight_streamer.hpp"

#include "runtime_test_util.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <string>
#include <new>
#include <random>

namespace {

std::atomic<bool> g_counting{false};
std::atomic<std::uint64_t> g_allocations{0};

void* counted_alloc(std::size_t size) {
    if (g_counting.load(std::memory_order_relaxed)) {
        g_allocations.fetch_add(1, std::memory_order_relaxed);
    }
    void* p = std::malloc(size == 0 ? 1 : size);
    if (p == nullptr) {
        throw std::bad_alloc();
    }
    return p;
}

void* counted_aligned_alloc(std::size_t size, std::align_val_t alignment) {
    if (g_counting.load(std::memory_order_relaxed)) {
        g_allocations.fetch_add(1, std::memory_order_relaxed);
    }
    const auto align = static_cast<std::size_t>(alignment);
    // Over-allocate and stash the original pointer just below the aligned block.
    void* raw = std::malloc(size + align + sizeof(void*));
    if (raw == nullptr) {
        throw std::bad_alloc();
    }
    const auto base = reinterpret_cast<std::uintptr_t>(raw) + sizeof(void*);
    const std::uintptr_t aligned = (base + align - 1) & ~(static_cast<std::uintptr_t>(align) - 1);
    std::memcpy(reinterpret_cast<void*>(aligned - sizeof(void*)), &raw, sizeof(void*));
    return reinterpret_cast<void*>(aligned);
}

void counted_aligned_free(void* p) noexcept {
    if (p != nullptr) {
        void* raw = nullptr;
        std::memcpy(&raw, static_cast<char*>(p) - sizeof(void*), sizeof(void*));
        std::free(raw);
    }
}

}  // namespace

// The replaceable global allocation functions ([new.delete]).
void* operator new(std::size_t size) { return counted_alloc(size); }
void* operator new[](std::size_t size) { return counted_alloc(size); }
void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
    try {
        return counted_alloc(size);
    } catch (...) {
        return nullptr;
    }
}
void* operator new[](std::size_t size, const std::nothrow_t&) noexcept {
    try {
        return counted_alloc(size);
    } catch (...) {
        return nullptr;
    }
}
void* operator new(std::size_t size, std::align_val_t a) { return counted_aligned_alloc(size, a); }
void* operator new[](std::size_t size, std::align_val_t a) { return counted_aligned_alloc(size, a); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }
void operator delete(void* p, std::align_val_t) noexcept { counted_aligned_free(p); }
void operator delete[](void* p, std::align_val_t) noexcept { counted_aligned_free(p); }
void operator delete(void* p, std::size_t, std::align_val_t) noexcept { counted_aligned_free(p); }
void operator delete[](void* p, std::size_t, std::align_val_t) noexcept { counted_aligned_free(p); }

namespace {

using namespace blackbox::runtime;

constexpr std::uint64_t kKiB = 1024;

/// Counts heap allocations made while it is alive.
class AllocationWindow {
public:
    AllocationWindow() {
        g_allocations.store(0);
        g_counting.store(true);
    }
    AllocationWindow(const AllocationWindow&) = delete;
    AllocationWindow& operator=(const AllocationWindow&) = delete;
    ~AllocationWindow() { g_counting.store(false); }
    [[nodiscard]] std::uint64_t count() const { return g_allocations.load(); }
};

TEST(RuntimeZeroAlloc, TheCounterSeesAllocations) {
    std::uint64_t seen = 0;
    {
        const AllocationWindow window;
        auto* volatile p = new std::uint64_t(7);
        delete p;
        std::vector<int> v(100);
        v[0] = 1;
        seen = window.count();
    }
    EXPECT_EQ(seen, 2u);  // Positive control: the replacement is in effect.
}

TEST(RuntimeZeroAlloc, SteadyStateMemoryManagementNeverTouchesTheHeap) {
    const bbrt_test::ScratchDir dir("zero-alloc");
    constexpr std::size_t kTensors = 32;
    std::vector<std::vector<std::byte>> buffers(kTensors, std::vector<std::byte>(3 * kKiB + 5, std::byte{0x11}));
    std::vector<TensorSource> sources;
    std::vector<std::string> names;
    for (std::size_t i = 0; i < kTensors; ++i) {
        names.push_back("w" + std::to_string(i));
        sources.push_back({names.back(), DType::U8, {buffers[i].size()}, buffers[i]});
    }
    save_safetensors(dir / "m.safetensors", sources);
    const SafetensorsFile file = SafetensorsFile::open(dir / "m.safetensors");

    EmulatedDevice device(1 << 20);
    MemoryManagerConfig config;
    config.host_budget_bytes = 48 * kKiB;
    config.device_budget_bytes = 24 * kKiB;
    config.max_tensors = 64;
    MemoryManager mm(config, &device);

    // Everything below — registration included — runs inside the counting window.
    std::array<TensorId, kTensors> ids{};
    std::array<Lease, 8> held{};
    std::array<TensorId, 8> scratch{};
    std::size_t scratch_count = 0;
    std::mt19937_64 rng(36);  // Its state is inline: no heap.
    std::uint64_t ok = 0;
    std::uint64_t failed = 0;
    std::uint64_t allocations = 0;
    bool invariants_ok = true;
    {
        const AllocationWindow window;
        for (std::size_t i = 0; i < kTensors; ++i) {
            if (mm.register_weight(file.mapping(), file->tensors()[i], ids[i])) {
                ++failed;
            }
        }
        for (int step = 0; step < 20'000; ++step) {
            const auto op = rng() % 12;
            std::error_code ec;
            if (op < 6) {
                const Tier tier = static_cast<Tier>(rng() % 3);
                Lease lease;
                ec = mm.acquire(ids[rng() % kTensors], tier, Access::read, lease);
                if (!ec && rng() % 3 == 0) {
                    held[rng() % held.size()] = std::move(lease);  // Releases what was there.
                }
            } else if (op == 6) {
                held[rng() % held.size()].release();
            } else if (op == 7) {
                ec = mm.evict(ids[rng() % kTensors], rng() % 2 == 0 ? Tier::host : Tier::device);
            } else if (op == 8 && scratch_count < scratch.size()) {
                ec = mm.create_scratch(2 * kKiB, rng() % 2 == 0 ? Tier::host : Tier::device, scratch[scratch_count]);
                if (!ec) {
                    Lease w;
                    ec = mm.acquire(scratch[scratch_count], Tier::device, Access::write, w);
                    ++scratch_count;
                }
            } else if (op == 9 && scratch_count > 0) {
                ec = mm.unregister(scratch[--scratch_count]);
                if (ec) {
                    ++scratch_count;  // Leased: keep it.
                }
            } else if (op == 10) {
                ec = mm.trim(rng() % 2 == 0 ? Tier::host : Tier::device, (rng() % 4) * 8 * kKiB);
            } else {
                device.inject_transfer_failures(1);
                Lease lease;
                ec = mm.acquire(ids[rng() % kTensors], Tier::device, Access::read, lease);
                device.inject_transfer_failures(0);
            }
            (ec ? failed : ok) += 1;
            if (step % 500 == 0) {
                invariants_ok = invariants_ok && mm.check_invariants();
                (void)mm.stats();
            }
        }
        for (Lease& lease : held) {
            lease.release();
        }
        allocations = window.count();
    }
    EXPECT_EQ(allocations, 0u) << "the memory manager allocated on the heap after construction";
    EXPECT_TRUE(invariants_ok);
    // The workload really exercised the slow paths, failures included.
    const MemoryStats s = mm.stats();
    EXPECT_GT(ok, 5000u);
    EXPECT_GT(failed, 100u);
    EXPECT_GT(s.tier(Tier::host).evictions, 500u);
    EXPECT_GT(s.tier(Tier::device).evictions, 500u);
    EXPECT_GT(s.writebacks, 0u);
    EXPECT_LE(s.tier(Tier::host).peak, 48 * kKiB);
    EXPECT_LE(s.tier(Tier::device).peak, 24 * kKiB);
}

TEST(RuntimeZeroAlloc, SteadyStateWeightStreamingNeverTouchesTheHeap) {
    // The counter is global, so this also covers the loader thread, the overlapped reads and the
    // device uploads it performs concurrently with the consumer.
    const bbrt_test::ScratchDir dir("zero-alloc-stream");
    constexpr std::size_t kLayers = 6;
    std::vector<std::vector<std::byte>> buffers;
    std::vector<TensorSource> sources;
    std::vector<LayerSpec> layers;
    buffers.reserve(kLayers * 2);
    for (std::size_t l = 0; l < kLayers; ++l) {
        const std::string p = "layers." + std::to_string(l) + ".";
        buffers.emplace_back(20'000, static_cast<std::byte>(l));
        sources.push_back({p + "w", DType::F32, {5'000}, buffers.back()});
        buffers.emplace_back(3'000, static_cast<std::byte>(l + 100));
        sources.push_back({p + "b", DType::F16, {1'500}, buffers.back()});
        layers.push_back({"layer" + std::to_string(l), {p + "w", p + "b"}});
    }
    save_safetensors(dir / "m.safetensors", sources);
    const SafetensorsFile file = SafetensorsFile::open(dir / "m.safetensors");
    AsyncFileReader reader = AsyncFileReader::open(dir / "m.safetensors", {});
    EmulatedDevice device(4 << 20);
    StreamingConfig config;
    config.buffers = 2;
    config.passes = 0;
    config.device = &device;
    WeightStreamer streamer(file, layers, reader, config);

    std::uint64_t consumed = 0;
    std::uint64_t checksum = 0;
    std::uint64_t allocations = 0;
    bool ok = true;
    {
        const AllocationWindow window;
        LayerLease lease;
        for (int i = 0; i < 60 && ok; ++i) {
            ok = !streamer.next(lease);
            for (const StreamedTensor& t : lease.tensors()) {
                checksum += std::to_integer<std::uint64_t>(t.bytes[t.bytes.size() / 2]);
            }
            ++consumed;
        }
        lease.release();
        (void)streamer.stats();
        allocations = window.count();
    }
    EXPECT_TRUE(ok);
    EXPECT_EQ(consumed, 60u);
    EXPECT_EQ(allocations, 0u) << "weight streaming allocated on the heap in steady state";
    // Ten passes over six layers, each layer's middle bytes: (l) and (l + 100).
    std::uint64_t expected = 0;
    for (std::size_t l = 0; l < kLayers; ++l) {
        expected += 10 * (l + l + 100);
    }
    EXPECT_EQ(checksum, expected);
}

TEST(RuntimeZeroAlloc, SteadyStateDecodeNeverTouchesTheHeap) {
    // Prefill + decode through the SIMD kernels, the thread pool and the paged KV cache, with both
    // resident and streamed weights. Counted globally: pool workers and the loader included.
    const bbrt_test::ScratchDir dir("zero-alloc-decode");
    ModelConfig config;
    config.vocab = 128;
    config.dim = 64;
    config.layers = 3;
    config.heads = 8;
    config.kv_heads = 2;
    config.ffn = 172;
    config.max_context = 128;
    write_synthetic_model(dir / "m.safetensors", config, DType::BF16, 1);
    const SafetensorsFile file = SafetensorsFile::open(dir / "m.safetensors");
    KvCacheConfig kc;
    kc.layers = config.layers;
    kc.kv_heads = config.kv_heads;
    kc.head_dim = config.head_dim();
    kc.block_tokens = 16;
    kc.num_blocks = 32;
    kc.max_sequences = 4;
    kc.max_blocks_per_sequence = 8;
    PagedKvCache cache(kc);
    ThreadPool pool(4);
    Transformer model(config, file, cache, &pool, 16);
    ResidentWeights resident(file, config);
    AsyncFileReader reader = AsyncFileReader::open(dir / "m.safetensors", {});
    StreamedWeights streamed(file, config, reader, {});
    std::vector<float> logits(config.vocab);
    const std::uint32_t prompt[] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
    SeqId a = 0;
    SeqId b = 0;
    bool ok = !cache.create(a) && !cache.create(b);

    std::uint64_t allocations = 0;
    std::uint32_t last = 0;
    {
        const AllocationWindow window;
        ok = ok && !model.forward(a, prompt, resident, logits);
        ok = ok && !model.forward(b, prompt, streamed, logits);
        for (int step = 0; step < 40 && ok; ++step) {
            const std::uint32_t next[] = {Transformer::argmax(logits)};
            ok = !model.forward(a, next, resident, logits);
            const std::uint32_t next_b[] = {Transformer::argmax(logits)};
            ok = ok && !model.forward(b, next_b, streamed, logits);
            last = next_b[0];
        }
        SeqId c = 0;
        ok = ok && !cache.fork(a, c);  // Prefix sharing + copy-on-write, also allocation-free.
        const std::uint32_t one[] = {last};
        ok = ok && !model.forward(c, one, resident, logits);
        cache.release(c);
        allocations = window.count();
    }
    EXPECT_TRUE(ok);
    EXPECT_EQ(allocations, 0u) << "inference allocated on the heap in steady state";
    EXPECT_EQ(cache.length(a), 12u + 40u);
}

}  // namespace
