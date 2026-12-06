#pragma once

// bb-runtime WeightStreamer: overlapped, double-buffered streaming of transformer layers.
//
// A model too large for memory runs layer by layer. The streamer keeps N >= 2 staging buffers
// ("slots") in pinned host memory. While the compute thread holds layer i in one slot, a loader
// thread is already reading layer i+1 (and with N > 2, i+2, ...) from the SSD into the others
// with asynchronous I/O (BlockReader), and optionally uploading it to a matching device slot.
// When compute releases layer i, its slot is refilled with layer i+N. In steady state a layer's
// I/O hides entirely behind the previous layer's compute; compute only stalls when a layer's
// load takes longer than a layer's compute.
//
//     loader:   [read L0][read L1]  [read L2]     [read L3] ...
//     compute:           [ L0 ....][ L1 .....][ L2 .....][ L3 ...
//                         slot A    slot B     slot A     slot B
//
// Plan (computed once, at construction)
//   For every layer, its tensors' file ranges are sorted, widened to the reader's alignment
//   (direct I/O needs sector-aligned offsets and lengths), and merged into extents when the gap
//   between them is at most merge_gap_bytes (one larger read beats two seeks). Extents are laid
//   out back to back in the slot at aligned offsets, so each tensor's bytes sit at a fixed offset
//   inside whatever slot holds its layer. slot_bytes is the largest layer's footprint.
//
// Budget: buffers x slot_bytes of pinned host memory (and the same of device memory with a
//   device), all reserved at construction; construction fails if that exceeds
//   max_staging_bytes. Nothing is allocated afterwards: next(), release, the loader loop and the
//   reads are allocation-free.
//
// Schedule: layers in the given order, repeated `passes` times (0 = forever, e.g. one pass per
//   generated token). next() hands out layers strictly in schedule order; leases may be released
//   in any order and from any thread.
//
// Errors: a failed read or upload poisons the stream — next() returns that error for the layer
//   that failed and every call after it. stop() wakes every waiter with StreamErrc::stopped.

#include "blackbox/runtime/async_reader.hpp"
#include "blackbox/runtime/device.hpp"
#include "blackbox/runtime/pinned_memory.hpp"
#include "blackbox/runtime/safetensors.hpp"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

namespace blackbox::runtime {

struct LayerSpec {
    std::string name;
    std::vector<std::string> tensors;
};

struct StreamingConfig {
    /// Staging slots: 2 = double buffering, more = deeper prefetch, 1 = no overlap (a serial
    /// baseline: the next layer is only read after the current one is released).
    std::uint32_t buffers = 2;
    std::uint64_t max_staging_bytes = 0;      ///< Cap on buffers x slot_bytes (0 = no cap).
    std::uint32_t passes = 1;                 ///< Schedule repetitions; 0 = forever.
    std::uint64_t merge_gap_bytes = 64 * 1024;
    PinPolicy pinning = PinPolicy::best_effort;
    DeviceBackend* device = nullptr;          ///< Optional: also upload each layer to VRAM.
};

/// One tensor of a streamed layer.
struct StreamedTensor {
    const TensorDescriptor* source = nullptr;   ///< Name, dtype, shape (from the checkpoint).
    std::span<const std::byte> bytes;           ///< Inside the pinned staging slot.
    DevicePtr device{};                         ///< Inside the device slot (with a device).

    [[nodiscard]] std::string_view name() const noexcept { return source->name; }
};

struct StreamingStats {
    std::uint64_t layers_loaded = 0;
    std::uint64_t layers_consumed = 0;
    std::uint64_t bytes_read = 0;         ///< Including alignment padding and merged gaps.
    std::uint64_t payload_bytes = 0;      ///< Tensor bytes delivered.
    std::chrono::nanoseconds io_time{0};          ///< Loader time spent reading (+ uploading).
    std::chrono::nanoseconds stall_time{0};       ///< Compute time spent waiting in next().
    std::chrono::nanoseconds first_stall{0};      ///< The unavoidable cold-start wait.
    std::chrono::nanoseconds first_io{0};         ///< The first layer's load time.
    std::chrono::nanoseconds max_stall{0};
    /// Fraction of loader I/O time hidden behind compute, after the cold start: 1 = fully
    /// overlapped, 0 = fully serialized.
    [[nodiscard]] double overlap_efficiency() const noexcept;
};

class WeightStreamer;

/// A loaded layer, pinned in its slot until released. Move-only.
class LayerLease {
public:
    LayerLease() noexcept = default;
    LayerLease(LayerLease&& other) noexcept;
    LayerLease& operator=(LayerLease&& other) noexcept;
    LayerLease(const LayerLease&) = delete;
    LayerLease& operator=(const LayerLease&) = delete;
    ~LayerLease() { release(); }

    [[nodiscard]] explicit operator bool() const noexcept { return streamer_ != nullptr; }
    [[nodiscard]] std::uint32_t layer() const noexcept { return layer_; }
    /// Position in the schedule (layer + pass * layer_count).
    [[nodiscard]] std::uint64_t sequence() const noexcept { return sequence_; }
    [[nodiscard]] std::string_view name() const noexcept { return name_; }
    [[nodiscard]] std::span<const StreamedTensor> tensors() const noexcept { return tensors_; }
    /// Linear lookup by tensor name; nullptr when the layer has no such tensor.
    [[nodiscard]] const StreamedTensor* find(std::string_view tensor) const noexcept;

    void release() noexcept;

private:
    friend class WeightStreamer;

    WeightStreamer* streamer_ = nullptr;
    std::uint32_t slot_ = 0;
    std::uint32_t layer_ = 0;
    std::uint64_t sequence_ = 0;
    std::string_view name_;
    std::span<const StreamedTensor> tensors_;
};

class WeightStreamer {
public:
    /// Plans the layers, reserves the slots and starts the loader. `file` and `reader` (reading
    /// the same file) must outlive the streamer. Throws std::invalid_argument for an unknown
    /// tensor or an over-budget plan, std::system_error for reservation failures.
    WeightStreamer(const SafetensorsFile& file, std::span<const LayerSpec> layers, BlockReader& reader,
                   const StreamingConfig& config);
    WeightStreamer(const WeightStreamer&) = delete;
    WeightStreamer& operator=(const WeightStreamer&) = delete;
    /// Stops and joins the loader. Leases must be released first.
    ~WeightStreamer();

    /// Blocks until the next layer in the schedule is loaded, then leases it.
    [[nodiscard]] std::error_code next(LayerLease& out) noexcept;
    /// Wakes all waiters with StreamErrc::stopped; the loader finishes its current read and exits.
    void stop() noexcept;

    [[nodiscard]] StreamingStats stats() const noexcept;
    [[nodiscard]] std::uint64_t slot_bytes() const noexcept { return slot_bytes_; }
    [[nodiscard]] std::uint32_t buffers() const noexcept { return static_cast<std::uint32_t>(slots_.size()); }
    [[nodiscard]] std::size_t layer_count() const noexcept { return layers_.size(); }
    [[nodiscard]] bool host_locked() const noexcept { return staging_.locked(); }
    /// Number of read batches (one per layer extent list) issued for each layer.
    [[nodiscard]] std::size_t extent_count(std::size_t layer) const noexcept { return layers_[layer].extents.size(); }

private:
    friend class LayerLease;

    struct Extent {
        std::uint64_t file_offset = 0;   ///< Aligned.
        std::uint64_t length = 0;        ///< Aligned.
        std::uint64_t required = 0;      ///< Bytes before end-of-file.
        std::uint64_t slot_offset = 0;   ///< Aligned.
    };
    struct PlannedTensor {
        const TensorDescriptor* source = nullptr;
        std::uint64_t slot_offset = 0;
    };
    struct Layer {
        std::string name;
        std::vector<PlannedTensor> tensors;
        std::vector<Extent> extents;
        std::uint64_t footprint = 0;     ///< Bytes of the slot this layer occupies.
        std::uint64_t payload = 0;
    };
    enum class SlotState : std::uint8_t { free, loading, ready, held };
    struct Slot {
        SlotState state = SlotState::free;
        std::uint64_t sequence = 0;
        std::error_code result;
        std::byte* host = nullptr;
        DevicePtr device{};
        std::vector<StreamedTensor> views;   ///< Sized to the largest layer at construction.
        std::vector<ReadRequest> requests;   ///< Sized to the most extents at construction.
    };

    void loader() noexcept;
    void release_slot(std::uint32_t slot) noexcept;
    [[nodiscard]] bool finite_end(std::uint64_t sequence) const noexcept {
        return config_.passes != 0 && sequence >= static_cast<std::uint64_t>(config_.passes) * layers_.size();
    }

    BlockReader& reader_;
    StreamingConfig config_;
    std::vector<Layer> layers_;
    std::uint64_t slot_bytes_ = 0;
    PinnedRegion staging_;
    DevicePtr device_base_{};
    bool device_registered_ = false;
    std::vector<Slot> slots_;

    mutable std::mutex mutex_;
    std::condition_variable loaded_;     ///< Loader -> consumers: a slot became ready.
    std::condition_variable freed_;      ///< Consumers -> loader: a slot became free.
    bool stopping_ = false;
    std::error_code poisoned_;
    std::uint64_t failed_sequence_ = 0;  ///< Valid when poisoned_: the load that failed.
    std::uint64_t next_load_ = 0;        ///< Next sequence the loader will load.
    std::uint64_t next_consume_ = 0;     ///< Next sequence next() will hand out.
    std::uint32_t held_ = 0;
    StreamingStats stats_{};
    std::thread thread_;                 ///< Started last, joined first.
};

}  // namespace blackbox::runtime
