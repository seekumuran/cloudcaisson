#pragma once

// bb-runtime device backends: the GPU-VRAM tier behind an explicit-transfer interface.
//
// The memory manager never dereferences device memory. It reserves the whole device budget once
// (reserve), carves tensors out of it with its own RangeAllocator, and moves bytes only through
// copy_to_device / copy_to_host — the shape of every discrete-GPU API (CUDA driver, HIP, Level
// Zero, Vulkan). Host memory used as a DMA source/destination is registered first
// (register_host), mirroring cuMemHostRegister: the manager registers its pinned host tier once
// and stages every transfer through it.
//
// EmulatedDevice is a complete in-process implementation of that contract: a separately
// reserved block of memory with its own opaque address space (device addresses are not host
// pointers, so a host dereference of one faults instead of silently working), a strict capacity,
// a check that every transfer's host side lies in registered memory, transfer accounting, and
// fault injection. It is what the tier runs on when no discrete GPU is present. Like a real driver
// API it is thread-safe: every call is serialized by an internal mutex.

#include "blackbox/runtime/memory_error.hpp"
#include "blackbox/runtime/pinned_memory.hpp"

#include <array>
#include <mutex>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <system_error>

namespace blackbox::runtime {

/// An address in a device's memory. Not a host pointer.
struct DevicePtr {
    std::uint64_t address = 0;

    [[nodiscard]] explicit operator bool() const noexcept { return address != 0; }
    [[nodiscard]] DevicePtr operator+(std::uint64_t offset) const noexcept { return {address + offset}; }
    friend bool operator==(DevicePtr, DevicePtr) noexcept = default;
};

class DeviceBackend {
public:
    DeviceBackend() = default;
    DeviceBackend(const DeviceBackend&) = delete;
    DeviceBackend& operator=(const DeviceBackend&) = delete;
    virtual ~DeviceBackend() = default;

    [[nodiscard]] virtual std::string_view name() const noexcept = 0;
    /// Bytes of device memory still available for reserve().
    [[nodiscard]] virtual std::uint64_t available_memory() const noexcept = 0;

    /// Allocates one contiguous device range. Called once per memory manager.
    [[nodiscard]] virtual std::error_code reserve(std::uint64_t bytes, DevicePtr& base) noexcept = 0;
    virtual void release(DevicePtr base) noexcept = 0;

    /// Page-locks / maps host memory for DMA. Transfers must only touch registered memory.
    [[nodiscard]] virtual std::error_code register_host(const std::byte* data, std::size_t size) noexcept = 0;
    virtual void unregister_host(const std::byte* data) noexcept = 0;

    /// Synchronous transfers (complete when the call returns).
    [[nodiscard]] virtual std::error_code copy_to_device(DevicePtr dst, const std::byte* src, std::uint64_t bytes) noexcept = 0;
    [[nodiscard]] virtual std::error_code copy_to_host(std::byte* dst, DevicePtr src, std::uint64_t bytes) noexcept = 0;
};

class EmulatedDevice final : public DeviceBackend {
public:
    struct Stats {
        std::uint64_t h2d_bytes = 0;
        std::uint64_t d2h_bytes = 0;
        std::uint64_t h2d_copies = 0;
        std::uint64_t d2h_copies = 0;
        std::uint64_t reserved_bytes = 0;
    };

    static constexpr std::size_t kMaxRegions = 8;
    static constexpr std::size_t kMaxHostRegistrations = 8;

    /// A device with `memory_bytes` of VRAM. With strict_dma, a transfer whose host side is not
    /// inside a registered range fails with MemoryErrc::unpinned_transfer.
    explicit EmulatedDevice(std::uint64_t memory_bytes, bool strict_dma = true);
    ~EmulatedDevice() override;

    [[nodiscard]] std::string_view name() const noexcept override { return "emulated-device"; }
    [[nodiscard]] std::uint64_t available_memory() const noexcept override;

    [[nodiscard]] std::error_code reserve(std::uint64_t bytes, DevicePtr& base) noexcept override;
    void release(DevicePtr base) noexcept override;
    [[nodiscard]] std::error_code register_host(const std::byte* data, std::size_t size) noexcept override;
    void unregister_host(const std::byte* data) noexcept override;
    [[nodiscard]] std::error_code copy_to_device(DevicePtr dst, const std::byte* src, std::uint64_t bytes) noexcept override;
    [[nodiscard]] std::error_code copy_to_host(std::byte* dst, DevicePtr src, std::uint64_t bytes) noexcept override;

    [[nodiscard]] Stats stats() const noexcept;
    /// The next `count` transfers fail with MemoryErrc::device_failure.
    void inject_transfer_failures(std::uint32_t count) noexcept;
    [[nodiscard]] std::size_t registered_host_ranges() const noexcept;

private:
    struct Region {
        std::uint64_t base = 0;   ///< Device address.
        std::uint64_t size = 0;
        PinnedRegion storage;     ///< The "VRAM": committed host memory nobody else can see.
    };
    struct HostRange {
        const std::byte* data = nullptr;
        std::size_t size = 0;
    };

    /// Host storage backing [address, address + bytes), or nullptr if not inside one region.
    [[nodiscard]] std::byte* resolve(DevicePtr address, std::uint64_t bytes) const noexcept;
    [[nodiscard]] bool registered(const std::byte* data, std::uint64_t bytes) const noexcept;
    [[nodiscard]] bool consume_failure() noexcept;

    std::uint64_t memory_bytes_;
    bool strict_dma_;
    std::uint64_t reserved_ = 0;
    /// Device addresses start at a non-canonical x86-64 / AArch64 address, so dereferencing one
    /// on the host traps instead of reading some unrelated host mapping.
    std::uint64_t next_address_ = 0x0001'0000'0000'0000ull;
    std::array<Region, kMaxRegions> regions_{};
    std::array<HostRange, kMaxHostRegistrations> host_{};
    std::uint32_t failures_ = 0;
    Stats stats_;
    mutable std::mutex mutex_;  ///< Device APIs are thread-safe; so is the emulation.
};

}  // namespace blackbox::runtime
