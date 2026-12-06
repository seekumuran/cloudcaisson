#pragma once

// bb-runtime PinnedRegion: one page-locked, pre-faulted block of host RAM.
//
// The host tier of the memory manager is a single PinnedRegion reserved at construction:
// VirtualAlloc + VirtualLock on Windows (after growing the process's minimum working set so the
// lock can succeed), anonymous mmap + mlock elsewhere. Every page is touched once up front, so
// the region is committed and resident before the first tensor arrives — later use never page
// faults, never asks the OS for memory, and cannot be paged out to the swap file (DMA engines
// need exactly that guarantee to read it).
//
// Locking can be refused by policy (RLIMIT_MEMLOCK, working-set quotas). PinPolicy decides what
// happens then: `require` throws, `best_effort` keeps the committed-but-unlocked region and
// reports locked() == false, `none` never tries.

#include <cstddef>
#include <cstdint>

namespace blackbox::runtime {

enum class PinPolicy : std::uint8_t { require, best_effort, none };

class PinnedRegion {
public:
    PinnedRegion() noexcept = default;

    /// Reserves, commits, pre-faults and (per policy) locks `bytes` (rounded up to whole pages).
    /// Throws std::system_error when the memory cannot be obtained, or cannot be locked under
    /// PinPolicy::require. With prefault = false (only valid with PinPolicy::none) pages are
    /// committed but become resident on first touch - for pools used sparsely, such as a KV
    /// cache whose resident footprint should track the blocks actually in use.
    [[nodiscard]] static PinnedRegion reserve(std::size_t bytes, PinPolicy policy, bool prefault = true);

    PinnedRegion(PinnedRegion&& other) noexcept;
    PinnedRegion& operator=(PinnedRegion&& other) noexcept;
    PinnedRegion(const PinnedRegion&) = delete;
    PinnedRegion& operator=(const PinnedRegion&) = delete;
    ~PinnedRegion();

    [[nodiscard]] std::byte* data() const noexcept { return data_; }
    [[nodiscard]] std::size_t size() const noexcept { return size_; }
    [[nodiscard]] bool locked() const noexcept { return locked_; }

    void release() noexcept;

    [[nodiscard]] static std::size_t page_size() noexcept;

private:
    std::byte* data_ = nullptr;
    std::size_t size_ = 0;
    bool locked_ = false;
};

}  // namespace blackbox::runtime
