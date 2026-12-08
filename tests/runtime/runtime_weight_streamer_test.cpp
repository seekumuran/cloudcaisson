// WeightStreamer over a real transformer-shaped checkpoint and real direct asynchronous reads:
// data integrity across passes, the extent plan, *deterministic* proof that layer i+1 is read
// while layer i is in use (and never layer i+N), measured overlap versus a serial baseline,
// device upload, budgets, back-pressure, end of stream, failure poisoning and stop().

#include "blackbox/runtime/weight_streamer.hpp"

#include "runtime_test_util.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <condition_variable>
#include <cstring>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>

namespace {

using namespace blackbox::runtime;
using namespace std::chrono_literals;
using bbrt_test::ScratchDir;

// ------------------------------------------------------------------------------------- model

/// A little transformer: per layer an F32 attention matrix, an F16 MLP matrix, an F32 norm and
/// an I32 index table — mixed widths, so the writer scatters a layer's tensors across the file.
struct Model {
    ScratchDir dir{"stream"};
    std::size_t layers;
    SafetensorsFile file;
    std::vector<LayerSpec> specs;

    static std::vector<std::byte> fill(std::size_t n, std::size_t seed) {
        std::vector<std::byte> v(n);
        for (std::size_t i = 0; i < n; ++i) {
            v[i] = static_cast<std::byte>((seed * 131 + i * 17 + (i >> 8)) & 0xFF);
        }
        return v;
    }

    static SafetensorsFile build(const ScratchDir& dir, std::size_t layers, std::size_t width) {
        std::vector<std::vector<std::byte>> buffers;
        std::vector<TensorSource> sources;
        buffers.reserve(layers * 4);
        for (std::size_t l = 0; l < layers; ++l) {
            const std::string p = "layers." + std::to_string(l) + ".";
            const auto add = [&](const std::string& name, DType dtype, std::vector<std::uint64_t> shape,
                                 std::size_t bytes) {
                buffers.push_back(fill(bytes, buffers.size()));
                sources.push_back({p + name, dtype, std::move(shape), buffers.back()});
            };
            add("attn.qkv", DType::F32, {width, width}, width * width * 4);
            add("mlp.up", DType::F16, {width, 2 * width}, width * 2 * width * 2);
            add("norm", DType::F32, {width}, width * 4);
            add("route", DType::I32, {7}, 28);
        }
        save_safetensors(dir / "model.safetensors", sources);
        return SafetensorsFile::open(dir / "model.safetensors");
    }

    Model(std::size_t layer_count, std::size_t width) : layers(layer_count), file(build(dir, layer_count, width)) {
        for (std::size_t l = 0; l < layers; ++l) {
            const std::string p = "layers." + std::to_string(l) + ".";
            specs.push_back({"layer" + std::to_string(l), {p + "attn.qkv", p + "mlp.up", p + "norm", p + "route"}});
        }
    }

    [[nodiscard]] std::filesystem::path path() const { return dir / "model.safetensors"; }
};

/// Every streamed tensor equals the checkpoint's bytes.
bool intact(const LayerLease& lease, const SafetensorsFile& file) {
    for (const StreamedTensor& t : lease.tensors()) {
        const TensorDescriptor& d = file->at(t.name());
        if (t.bytes.size() != d.bytes.size() || std::memcmp(t.bytes.data(), d.bytes.data(), d.bytes.size()) != 0) {
            return false;
        }
    }
    return true;
}

// ---------------------------------------------------------------------------- reader probes

/// Records every batch (which layer it was for) and can hold batches at a gate.
class ProbeReader final : public BlockReader {
public:
    explicit ProbeReader(BlockReader& inner) : inner_(inner) {}

    std::error_code read(std::span<const ReadRequest> requests) noexcept override {
        std::unique_lock lock(mutex_);
        const std::uint64_t call = calls_++;
        changed_.notify_all();
        changed_.wait(lock, [&] { return call < open_until_; });
        lock.unlock();
        if (latency_.count() > 0) {
            std::this_thread::sleep_for(latency_);
        }
        if (call == fail_call_) {
            return std::make_error_code(std::errc::io_error);
        }
        return inner_.read(requests);
    }
    [[nodiscard]] std::uint64_t alignment() const noexcept override { return inner_.alignment(); }

    /// Batches with index >= n block until open_until(> index).
    void open_until(std::uint64_t n) {
        const std::lock_guard lock(mutex_);
        open_until_ = n;
        changed_.notify_all();
    }
    /// Waits until at least n batches have been issued; false on timeout.
    bool wait_for_calls(std::uint64_t n, std::chrono::milliseconds timeout = 5s) {
        std::unique_lock lock(mutex_);
        return changed_.wait_for(lock, timeout, [&] { return calls_ >= n; });
    }
    [[nodiscard]] std::uint64_t calls() {
        const std::lock_guard lock(mutex_);
        return calls_;
    }
    void set_latency(std::chrono::milliseconds latency) { latency_ = latency; }
    void fail_on_call(std::uint64_t call) { fail_call_ = call; }

private:
    BlockReader& inner_;
    std::mutex mutex_;
    std::condition_variable changed_;
    std::uint64_t calls_ = 0;
    std::uint64_t open_until_ = UINT64_MAX;
    std::uint64_t fail_call_ = UINT64_MAX;
    std::chrono::milliseconds latency_{0};
};

StreamingConfig streaming(std::uint32_t buffers, std::uint32_t passes = 1) {
    StreamingConfig c;
    c.buffers = buffers;
    c.passes = passes;
    return c;
}

// ------------------------------------------------------------------------------- integrity

TEST(RuntimeWeightStreamer, StreamsEveryLayerIntactAcrossPasses) {
    const Model model(6, 48);
    AsyncFileReader reader = AsyncFileReader::open(model.path(), {});
    WeightStreamer streamer(model.file, model.specs, reader, streaming(2, 3));
    EXPECT_EQ(streamer.layer_count(), 6u);
    EXPECT_EQ(streamer.buffers(), 2u);
    EXPECT_EQ(streamer.slot_bytes() % PinnedRegion::page_size(), 0u);
    EXPECT_TRUE(streamer.host_locked());

    LayerLease lease;
    for (std::uint64_t seq = 0; seq < 18; ++seq) {
        ASSERT_FALSE(streamer.next(lease)) << seq;
        EXPECT_EQ(lease.sequence(), seq);
        EXPECT_EQ(lease.layer(), seq % 6);
        EXPECT_EQ(lease.name(), "layer" + std::to_string(seq % 6));
        ASSERT_EQ(lease.tensors().size(), 4u);
        ASSERT_TRUE(intact(lease, model.file)) << "layer " << seq;
        const StreamedTensor* qkv = lease.find("layers." + std::to_string(seq % 6) + ".attn.qkv");
        ASSERT_NE(qkv, nullptr);
        EXPECT_EQ(qkv->source->shape, (std::vector<std::uint64_t>{48, 48}));
        EXPECT_EQ(lease.find("nope"), nullptr);
        lease.release();
    }
    EXPECT_EQ(streamer.next(lease), make_error_code(StreamErrc::end_of_stream));
    EXPECT_EQ(streamer.next(lease), make_error_code(StreamErrc::end_of_stream));
    const StreamingStats s = streamer.stats();
    EXPECT_EQ(s.layers_loaded, 18u);
    EXPECT_EQ(s.layers_consumed, 18u);
    std::uint64_t payload = 0;
    for (const TensorDescriptor& d : model.file->tensors()) {
        payload += d.nbytes();
    }
    EXPECT_EQ(s.payload_bytes, 3 * payload);
    EXPECT_GE(s.bytes_read, s.payload_bytes);
}

TEST(RuntimeWeightStreamer, ExtentPlanMergesNeighboursAndAlignsForDirectIo) {
    const Model model(3, 32);
    AsyncFileReader reader = AsyncFileReader::open(model.path(), {});
    StreamingConfig merged = streaming(2);
    merged.merge_gap_bytes = 1ull << 40;
    StreamingConfig separate = streaming(2);
    separate.merge_gap_bytes = 0;
    WeightStreamer one(model.file, model.specs, reader, merged);
    AsyncFileReader reader2 = AsyncFileReader::open(model.path(), {});
    WeightStreamer many(model.file, model.specs, reader2, separate);
    for (std::size_t l = 0; l < 3; ++l) {
        EXPECT_EQ(one.extent_count(l), 1u);       // One big read per layer.
        EXPECT_GT(many.extent_count(l), 1u);      // The writer scattered the layer by dtype width.
        EXPECT_LE(many.extent_count(l), 4u);
    }
    LayerLease a;
    LayerLease b;
    for (int i = 0; i < 3; ++i) {
        ASSERT_FALSE(one.next(a));
        ASSERT_FALSE(many.next(b));
        EXPECT_TRUE(intact(a, model.file));
        EXPECT_TRUE(intact(b, model.file));
        if (reader.direct()) {
            EXPECT_EQ(reinterpret_cast<std::uintptr_t>(a.tensors()[0].bytes.data()) % 4, 0u);
        }
    }
    // Merging reads the gaps too; separate extents read only (aligned) tensor bytes.
    EXPECT_GE(one.stats().bytes_read, many.stats().bytes_read);
}

// -------------------------------------------------------------------------- overlap: proven

TEST(RuntimeWeightStreamer, NextLayerIsReadWhileTheCurrentOneIsInUse) {
    const Model model(5, 32);
    AsyncFileReader file_reader = AsyncFileReader::open(model.path(), {});
    ProbeReader probe(file_reader);
    WeightStreamer streamer(model.file, model.specs, probe, streaming(2));

    LayerLease l0;
    ASSERT_FALSE(streamer.next(l0));
    // While compute holds layer 0, the loader has already issued layer 1's read...
    ASSERT_TRUE(probe.wait_for_calls(2)) << "layer 1 was not prefetched during layer 0";
    // ...and nothing further: both buffers are in use (layer 0 held, layer 1 loaded).
    std::this_thread::sleep_for(60ms);
    EXPECT_EQ(probe.calls(), 2u) << "read past the double buffer";
    // Releasing layer 0 frees its buffer for layer 2.
    l0.release();
    ASSERT_TRUE(probe.wait_for_calls(3));
    LayerLease l1;
    ASSERT_FALSE(streamer.next(l1));
    EXPECT_EQ(l1.layer(), 1u);
    EXPECT_TRUE(intact(l1, model.file));
}

TEST(RuntimeWeightStreamer, DeeperBufferingPrefetchesFurtherAndOneBufferIsSerial) {
    const Model model(6, 32);
    {
        AsyncFileReader file_reader = AsyncFileReader::open(model.path(), {});
        ProbeReader probe(file_reader);
        WeightStreamer streamer(model.file, model.specs, probe, streaming(3));
        LayerLease l0;
        ASSERT_FALSE(streamer.next(l0));
        ASSERT_TRUE(probe.wait_for_calls(3));  // Layers 1 and 2 in flight behind layer 0.
        std::this_thread::sleep_for(60ms);
        EXPECT_EQ(probe.calls(), 3u);
    }
    {
        AsyncFileReader file_reader = AsyncFileReader::open(model.path(), {});
        ProbeReader probe(file_reader);
        WeightStreamer streamer(model.file, model.specs, probe, streaming(1));
        LayerLease l0;
        ASSERT_FALSE(streamer.next(l0));
        std::this_thread::sleep_for(60ms);
        EXPECT_EQ(probe.calls(), 1u);  // No overlap possible with a single buffer.
        LayerLease l1;
        EXPECT_EQ(streamer.next(l1), make_error_code(StreamErrc::all_buffers_held));
        l0.release();
        ASSERT_FALSE(streamer.next(l1));
        EXPECT_EQ(l1.layer(), 1u);
    }
}

// ------------------------------------------------------------------------ overlap: measured

[[maybe_unused]] StreamingStats run_pipeline(const Model& model, std::uint32_t buffers, std::chrono::milliseconds io,
                            std::chrono::milliseconds compute) {
    AsyncFileReader file_reader = AsyncFileReader::open(model.path(), {});
    ProbeReader probe(file_reader);
    probe.set_latency(io);
    WeightStreamer streamer(model.file, model.specs, probe, streaming(buffers));
    LayerLease lease;
    while (!streamer.next(lease)) {
        std::this_thread::sleep_for(compute);  // "Compute" on the layer.
        lease.release();
    }
    return streamer.stats();
}

TEST(RuntimeWeightStreamer, DoubleBufferingHidesIoBehindCompute) {
#if defined(BLACKBOX_UNDER_TSAN)
    GTEST_SKIP() << "asserts wall-clock overlap; ThreadSanitizer's slowdown makes that meaningless "
                    "(the ASan jobs and the release benchmark cover it)";
#else
    const Model model(8, 32);
    // Reads take 20 ms, compute 35 ms: with overlap, only the first layer's read is exposed.
    // A loaded machine (ctest -j on a shared CI runner) stretches every sleep and read, which
    // can only hide less I/O, never more - so each property is checked on the best of a few
    // trials, and the exposed-stall bound is relative to the serial baseline measured on the
    // same machine rather than an absolute number of milliseconds.
    const auto warm = [](const StreamingStats& s) { return s.stall_time - s.first_stall; };
    const StreamingStats serial = run_pipeline(model, 1, 20ms, 35ms);
    const auto hidden = [&](const StreamingStats& s) {
        return s.overlap_efficiency() > 0.75 && warm(s) * 4 < warm(serial);
    };
    StreamingStats overlapped = run_pipeline(model, 2, 20ms, 35ms);
    for (int trial = 1; trial < 4 && !hidden(overlapped); ++trial) {
        const StreamingStats retry = run_pipeline(model, 2, 20ms, 35ms);
        if (warm(retry) < warm(overlapped)) {
            overlapped = retry;
        }
    }
    const auto ms = [](std::chrono::nanoseconds ns) { return static_cast<double>(ns.count()) / 1e6; };
    std::cout << "[overlap] double-buffered: stall " << ms(overlapped.stall_time) << " ms (cold start "
              << ms(overlapped.first_stall) << " ms) of io " << ms(overlapped.io_time)
              << " ms, efficiency " << overlapped.overlap_efficiency() << '\n'
              << "[overlap] serial baseline: stall " << ms(serial.stall_time) << " ms of io " << ms(serial.io_time)
              << " ms, efficiency " << serial.overlap_efficiency() << '\n';
    EXPECT_EQ(overlapped.layers_consumed, 8u);
    EXPECT_EQ(serial.layers_consumed, 8u);
    EXPECT_GT(overlapped.overlap_efficiency(), 0.75) << "stall " << overlapped.stall_time.count() << "ns of io "
                                                     << overlapped.io_time.count() << "ns";
    EXPECT_LT(serial.overlap_efficiency(), 0.25);
    // The serial baseline waits for every read; the pipeline only for (about) the first one.
    EXPECT_GT(warm(serial), 7 * 15ms);
    EXPECT_LT(warm(overlapped) * 4, warm(serial));
    EXPECT_GE(overlapped.first_stall, 15ms);  // The cold start cannot be hidden.
#endif
}

// ------------------------------------------------------------------------------- device

TEST(RuntimeWeightStreamer, UploadsEachLayerToItsDeviceBuffer) {
    const Model model(4, 32);
    EmulatedDevice device(8 << 20);  // Strict DMA: uploads must come from the registered slots.
    AsyncFileReader reader = AsyncFileReader::open(model.path(), {});
    StreamingConfig config = streaming(2, 2);
    config.device = &device;
    std::vector<std::byte> bounce(64 * 1024);
    ASSERT_FALSE(device.register_host(bounce.data(), bounce.size()));
    {
        WeightStreamer streamer(model.file, model.specs, reader, config);
        EXPECT_EQ(device.stats().reserved_bytes, 2 * streamer.slot_bytes());
        LayerLease lease;
        while (!streamer.next(lease)) {
            for (const StreamedTensor& t : lease.tensors()) {
                ASSERT_TRUE(t.device);
                ASSERT_FALSE(device.copy_to_host(bounce.data(), t.device, t.bytes.size()));
                ASSERT_EQ(std::memcmp(bounce.data(), t.source->bytes.data(), t.bytes.size()), 0) << t.name();
            }
            lease.release();
        }
        EXPECT_GE(device.stats().h2d_bytes, streamer.stats().payload_bytes);
    }
    device.unregister_host(bounce.data());
    EXPECT_EQ(device.stats().reserved_bytes, 0u);
    EXPECT_EQ(device.registered_host_ranges(), 0u);
}

// ------------------------------------------------------------------------- budgets & errors

TEST(RuntimeWeightStreamer, ConstructionEnforcesTheStagingBudgetAndThePlan) {
    const Model model(2, 64);
    AsyncFileReader reader = AsyncFileReader::open(model.path(), {});
    StreamingConfig tight = streaming(2);
    tight.max_staging_bytes = 4096;
    EXPECT_THROW(WeightStreamer(model.file, model.specs, reader, tight), std::invalid_argument);

    std::vector<LayerSpec> bad = model.specs;
    bad[1].tensors.push_back("layers.1.missing");
    EXPECT_THROW(WeightStreamer(model.file, bad, reader, streaming(2)), std::invalid_argument);
    EXPECT_THROW(WeightStreamer(model.file, model.specs, reader, streaming(0)), std::invalid_argument);
    EXPECT_THROW(WeightStreamer(model.file, std::span<const LayerSpec>{}, reader, streaming(2)), std::invalid_argument);

    StreamingConfig exact = streaming(2);
    {
        WeightStreamer probe_size(model.file, model.specs, reader, exact);
        exact.max_staging_bytes = 2 * probe_size.slot_bytes();
    }
    WeightStreamer fits(model.file, model.specs, reader, exact);  // Exactly at budget is fine.
    LayerLease lease;
    EXPECT_FALSE(fits.next(lease));
}

TEST(RuntimeWeightStreamer, HoldingEveryBufferIsReportedNotDeadlocked) {
    const Model model(4, 32);
    AsyncFileReader reader = AsyncFileReader::open(model.path(), {});
    WeightStreamer streamer(model.file, model.specs, reader, streaming(2));
    LayerLease a;
    LayerLease b;
    LayerLease c;
    ASSERT_FALSE(streamer.next(a));
    ASSERT_FALSE(streamer.next(b));
    EXPECT_EQ(streamer.next(c), make_error_code(StreamErrc::all_buffers_held));
    // Out-of-order release is fine; leases move.
    LayerLease moved = std::move(b);
    EXPECT_FALSE(b);  // NOLINT(bugprone-use-after-move)
    moved.release();
    ASSERT_FALSE(streamer.next(c));
    EXPECT_EQ(c.layer(), 2u);
    EXPECT_TRUE(intact(c, model.file));
    EXPECT_TRUE(intact(a, model.file));  // Layer 0 untouched while still held.
}

TEST(RuntimeWeightStreamer, InfiniteScheduleCyclesUntilStopped) {
    const Model model(3, 32);
    AsyncFileReader reader = AsyncFileReader::open(model.path(), {});
    WeightStreamer streamer(model.file, model.specs, reader, streaming(2, 0));
    LayerLease lease;
    for (std::uint64_t seq = 0; seq < 15; ++seq) {
        ASSERT_FALSE(streamer.next(lease));
        EXPECT_EQ(lease.layer(), seq % 3);
    }
    lease.release();
    streamer.stop();
    EXPECT_EQ(streamer.next(lease), make_error_code(StreamErrc::stopped));
}

TEST(RuntimeWeightStreamer, AFailedReadPoisonsTheStreamFromThatLayerOn) {
    const Model model(5, 32);
    AsyncFileReader file_reader = AsyncFileReader::open(model.path(), {});
    ProbeReader probe(file_reader);
    probe.fail_on_call(2);  // Layer 2's read.
    WeightStreamer streamer(model.file, model.specs, probe, streaming(2));
    LayerLease lease;
    ASSERT_FALSE(streamer.next(lease));
    EXPECT_TRUE(intact(lease, model.file));
    // Free layer 0's buffer and let layer 2's read fail *before* asking for layer 1, so the
    // stream is already poisoned when layer 1 is requested: it must still be delivered.
    lease.release();
    ASSERT_TRUE(probe.wait_for_calls(3));
    std::this_thread::sleep_for(50ms);
    ASSERT_FALSE(streamer.next(lease));
    EXPECT_EQ(lease.layer(), 1u);
    EXPECT_TRUE(intact(lease, model.file));
    EXPECT_EQ(streamer.next(lease), std::make_error_code(std::errc::io_error));
    EXPECT_FALSE(lease);
    EXPECT_EQ(streamer.next(lease), std::make_error_code(std::errc::io_error));
    EXPECT_EQ(streamer.stats().layers_loaded, 2u);
}

TEST(RuntimeWeightStreamer, StopWakesABlockedConsumer) {
    const Model model(3, 32);
    AsyncFileReader file_reader = AsyncFileReader::open(model.path(), {});
    ProbeReader probe(file_reader);
    probe.open_until(0);  // The very first read hangs at the gate.
    WeightStreamer streamer(model.file, model.specs, probe, streaming(2));
    std::error_code result;
    std::thread consumer([&] {
        LayerLease lease;
        result = streamer.next(lease);
    });
    ASSERT_TRUE(probe.wait_for_calls(1));
    std::this_thread::sleep_for(20ms);
    streamer.stop();
    consumer.join();
    EXPECT_EQ(result, make_error_code(StreamErrc::stopped));
    probe.open_until(UINT64_MAX);  // Let the loader finish its read so the destructor can join.
}

}  // namespace
