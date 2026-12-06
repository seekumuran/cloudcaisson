#pragma once

// bb-runtime heterogeneous memory manager: tensors tiered across
//
//     NVMe SSD (read-only mmap of safetensors)  ->  pinned host RAM  ->  device VRAM
//
// Tiers
//   * nvme   — the checkpoint file, memory-mapped. Always holds a valid copy of every weight, so
//              weights are never written back; it costs no budget. Reading it pulls pages through
//              the OS page cache; with release_source_pages those pages are dropped from the
//              process working set right after a weight is staged into the host tier, so the
//              mapping does not quietly become a second, unbudgeted copy of the model in RAM.
//   * host   — one PinnedRegion of exactly host_budget_bytes (page-locked, pre-faulted, and
//              registered with the device for DMA). All NVMe->device traffic stages through it.
//   * device — one reservation of device_budget_bytes made through a DeviceBackend.
//
// Strict budgets
//   Each tier's bytes are handed out by a RangeAllocator whose capacity *is* the budget, so a
//   tier can never exceed it — not "is checked against it", but has no way to. When a tier is
//   full the manager evicts least-recently-used copies that are not leased and that can be
//   dropped safely: a weight's copy always can (NVMe still has it); a scratch tensor's last
//   device copy is written back to the host tier first; a scratch tensor's last host copy is
//   never evicted (there is no lower tier for it). When nothing more can be evicted the request
//   fails with MemoryErrc::budget_exhausted and nothing changes.
//
// Zero uncontrolled allocations
//   Everything is sized at construction: the pinned host region, the device reservation, the
//   tensor table (max_tensors) and the allocators' node pools (2 * max_tensors + 1 blocks, which
//   provably suffices). After the constructor returns, no operation of the manager — register,
//   acquire, release, prefetch, evict, trim, unregister — allocates heap memory: they are noexcept
//   and report failure as std::error_code (an exception would allocate). The constructor is the
//   only place that allocates or throws.
//
// Leases
//   acquire() makes a tensor resident in a tier and pins that copy for the Lease's lifetime, so
//   it cannot be evicted while in use. Write access is for scratch tensors (weights are
//   read-only): a write lease invalidates the tensor's copies in other tiers, and while any write
//   lease is outstanding the tensor cannot be acquired in another tier (that copy would go stale).
//
// Thread safety: all operations are serialized by one mutex (transfers included); Leases may be
// released from any thread. Leases must not outlive the manager.

#include "blackbox/runtime/device.hpp"
#include "blackbox/runtime/mapped_file.hpp"
#include "blackbox/runtime/memory_error.hpp"
#include "blackbox/runtime/pinned_memory.hpp"
#include "blackbox/runtime/range_allocator.hpp"
#include "blackbox/runtime/safetensors.hpp"

#include <array>
#include <cstdint>
#include <mutex>
#include <span>
#include <string_view>
#include <system_error>
#include <vector>

namespace blackbox::runtime {

enum class Tier : std::uint8_t { nvme = 0, host = 1, device = 2 };
inline constexpr std::size_t kTierCount = 3;
[[nodiscard]] std::string_view tier_name(Tier tier) noexcept;

enum class Access : std::uint8_t { read, write };

/// Index + generation: a released tensor's id goes stale instead of aliasing its successor.
struct TensorId {
    std::uint32_t index = 0xFFFF'FFFFu;
    std::uint32_t generation = 0;
    [[nodiscard]] bool valid() const noexcept { return index != 0xFFFF'FFFFu; }
    friend bool operator==(TensorId, TensorId) noexcept = default;
};

struct MemoryManagerConfig {
    std::uint64_t host_budget_bytes = 0;
    std::uint64_t device_budget_bytes = 0;  ///< 0: no device tier.
    std::uint32_t max_tensors = 4096;
    /// Allocation granularity in both tiers (power of two). Budgets are rounded *down* to it.
    std::uint64_t alignment = 256;
    PinPolicy host_pinning = PinPolicy::best_effort;
    /// Keep the host copy after promoting a tensor to the device (inclusive caching). When false
    /// the host copy of a weight staged only for the transfer is dropped right after it.
    bool inclusive = true;
    /// Drop a weight's mapped pages from the working set once it is staged into the host tier.
    bool release_source_pages = true;
};

struct TierStats {
    std::uint64_t budget = 0;
    std::uint64_t used = 0;
    std::uint64_t peak = 0;
    std::uint64_t resident = 0;    ///< Tensors with a copy in this tier.
    std::uint64_t hits = 0;
    std::uint64_t misses = 0;
    std::uint64_t evictions = 0;
    std::uint64_t evicted_bytes = 0;
};

struct MemoryStats {
    std::array<TierStats, kTierCount> tiers{};
    std::uint64_t nvme_to_host_bytes = 0;
    std::uint64_t host_to_device_bytes = 0;
    std::uint64_t device_to_host_bytes = 0;
    std::uint64_t writebacks = 0;          ///< Dirty device scratch copies saved to the host tier.
    std::uint32_t registered = 0;
    bool host_locked = false;

    [[nodiscard]] const TierStats& tier(Tier t) const noexcept { return tiers[static_cast<std::size_t>(t)]; }
};

class MemoryManager;

/// A pinned, resident copy of one tensor in one tier. Move-only; unpins on destruction.
class Lease {
public:
    Lease() noexcept = default;
    Lease(Lease&& other) noexcept;
    Lease& operator=(Lease&& other) noexcept;
    Lease(const Lease&) = delete;
    Lease& operator=(const Lease&) = delete;
    ~Lease() { release(); }

    [[nodiscard]] explicit operator bool() const noexcept { return manager_ != nullptr; }
    [[nodiscard]] Tier tier() const noexcept { return tier_; }
    [[nodiscard]] Access access() const noexcept { return access_; }
    [[nodiscard]] TensorId tensor() const noexcept { return id_; }
    [[nodiscard]] std::uint64_t size() const noexcept { return size_; }

    /// Host-addressable bytes (nvme or host tier); empty for a device lease.
    [[nodiscard]] std::span<const std::byte> bytes() const noexcept {
        return {host_, host_ != nullptr ? static_cast<std::size_t>(size_) : 0};
    }
    /// Writable bytes: host tier with Access::write only, else empty.
    [[nodiscard]] std::span<std::byte> mutable_bytes() const noexcept;
    /// The device address (device tier only).
    [[nodiscard]] DevicePtr device_ptr() const noexcept { return device_; }

    void release() noexcept;

private:
    friend class MemoryManager;

    MemoryManager* manager_ = nullptr;
    TensorId id_{};
    Tier tier_ = Tier::nvme;
    Access access_ = Access::read;
    const std::byte* host_ = nullptr;
    std::byte* host_mutable_ = nullptr;
    DevicePtr device_{};
    std::uint64_t size_ = 0;
};

class MemoryManager {
public:
    /// Reserves every resource the manager will ever use. `device` may be null (no device tier)
    /// and must outlive the manager. Throws std::system_error / std::invalid_argument.
    MemoryManager(const MemoryManagerConfig& config, DeviceBackend* device);
    MemoryManager(const MemoryManager&) = delete;
    MemoryManager& operator=(const MemoryManager&) = delete;
    ~MemoryManager();

    // ----------------------------------------------------------------------------- tensors

    /// Registers a weight backed by `mapping` (which must outlive its registration). Its bytes
    /// are `tensor.bytes`, which must lie inside the mapping.
    [[nodiscard]] std::error_code register_weight(const MappedFile& mapping, const TensorDescriptor& tensor,
                                                  TensorId& out) noexcept;
    /// Registers the named weight of an open safetensors file.
    [[nodiscard]] std::error_code register_weight(const SafetensorsFile& file, std::string_view name,
                                                  TensorId& out) noexcept;
    /// Creates a writable scratch tensor (activations, KV cache) resident in `home` (host or
    /// device). Host scratch is zero-filled; device scratch contents are unspecified.
    [[nodiscard]] std::error_code create_scratch(std::uint64_t bytes, Tier home, TensorId& out) noexcept;
    /// Frees every copy and retires the id. Fails with busy while any lease is outstanding.
    [[nodiscard]] std::error_code unregister(TensorId id) noexcept;

    // ---------------------------------------------------------------------------- movement

    [[nodiscard]] std::error_code acquire(TensorId id, Tier tier, Access access, Lease& out) noexcept;
    /// Makes the tensor resident in `tier` without pinning it (NVMe: asks the OS to read ahead).
    [[nodiscard]] std::error_code prefetch(TensorId id, Tier tier) noexcept;
    /// Drops the tensor's copy in `tier` (host or device), writing back a last device copy.
    [[nodiscard]] std::error_code evict(TensorId id, Tier tier) noexcept;
    /// Evicts LRU copies until the tier uses at most `max_used` bytes.
    [[nodiscard]] std::error_code trim(Tier tier, std::uint64_t max_used) noexcept;

    // ---------------------------------------------------------------------------- queries

    [[nodiscard]] bool is_resident(TensorId id, Tier tier) const noexcept;
    [[nodiscard]] std::uint64_t tensor_size(TensorId id) const noexcept;
    [[nodiscard]] MemoryStats stats() const noexcept;
    [[nodiscard]] bool has_device() const noexcept { return device_ != nullptr; }
    [[nodiscard]] std::span<const std::byte> host_region() const noexcept {
        return {host_region_.data(), host_region_.size()};
    }
    /// Checks budgets, allocator structure, LRU lists and per-tensor accounting.
    [[nodiscard]] bool check_invariants() const noexcept;

private:
    friend class Lease;

    static constexpr std::uint32_t kNone = 0xFFFF'FFFFu;

    struct Copy {
        RangeAllocator::Block block{};
        bool resident = false;
        std::uint32_t pins = 0;
        std::uint32_t prev = kNone;   ///< LRU links (towards MRU / LRU end).
        std::uint32_t next = kNone;
    };
    struct Entry {
        bool live = false;
        bool weight = false;
        std::uint32_t generation = 0;
        std::uint32_t next_free = kNone;
        std::uint64_t size = 0;
        const std::byte* source = nullptr;      ///< Weights: the bytes inside the mapping.
        const MappedFile* mapping = nullptr;
        std::uint32_t nvme_pins = 0;
        std::uint32_t writers = 0;
        Tier write_tier = Tier::host;
        std::array<Copy, 2> copies{};           ///< [0] host, [1] device.
    };
    struct Lru {
        std::uint32_t head = kNone;  ///< Most recently used.
        std::uint32_t tail = kNone;  ///< Least recently used.
        std::uint64_t count = 0;
    };

    [[nodiscard]] static std::size_t slot(Tier tier) noexcept { return static_cast<std::size_t>(tier) - 1; }
    [[nodiscard]] Entry* lookup(TensorId id) noexcept;
    [[nodiscard]] const Entry* lookup(TensorId id) const noexcept;
    [[nodiscard]] RangeAllocator& allocator(Tier tier) noexcept { return tier == Tier::host ? host_alloc_ : device_alloc_; }
    [[nodiscard]] std::byte* host_address(const Copy& copy) const noexcept { return host_region_.data() + copy.block.offset; }
    [[nodiscard]] DevicePtr device_address(const Copy& copy) const noexcept { return device_base_ + copy.block.offset; }
    [[nodiscard]] TierStats& tier_stats(Tier tier) noexcept { return stats_.tiers[static_cast<std::size_t>(tier)]; }

    std::error_code take_entry(std::uint32_t& index) noexcept;
    void lru_unlink(Tier tier, std::uint32_t index) noexcept;
    void lru_push_front(Tier tier, std::uint32_t index) noexcept;
    void install(Tier tier, std::uint32_t index, const RangeAllocator::Block& block) noexcept;
    void drop(Tier tier, std::uint32_t index) noexcept;

    [[nodiscard]] bool evictable(Tier tier, std::uint32_t index) const noexcept;
    std::error_code make_room(Tier tier, std::uint64_t bytes, std::uint32_t requester, RangeAllocator::Block& out) noexcept;
    std::error_code evict_copy(Tier tier, std::uint32_t index, std::uint32_t requester) noexcept;
    std::error_code ensure_host(std::uint32_t index) noexcept;
    std::error_code ensure_device(std::uint32_t index) noexcept;
    std::error_code ensure(Tier tier, std::uint32_t index) noexcept;
    void release_lease(const Lease& lease) noexcept;

    MemoryManagerConfig config_;
    DeviceBackend* device_;
    PinnedRegion host_region_;
    bool host_registered_ = false;
    DevicePtr device_base_{};
    RangeAllocator host_alloc_;
    RangeAllocator device_alloc_;
    std::vector<Entry> entries_;
    std::uint32_t free_head_ = kNone;
    std::array<Lru, 2> lru_{};
    MemoryStats stats_{};
    mutable std::mutex mutex_;
};

}  // namespace blackbox::runtime
