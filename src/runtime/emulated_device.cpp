#include "blackbox/runtime/device.hpp"

#include <cstring>
#include <exception>
#include <string>

namespace blackbox::runtime {

// -------------------------------------------------------------------------------- error category

namespace {

class MemoryCategory final : public std::error_category {
public:
    [[nodiscard]] const char* name() const noexcept override { return "bb-memory"; }
    [[nodiscard]] std::string message(int value) const override {
        switch (static_cast<MemoryErrc>(value)) {
            case MemoryErrc::budget_exhausted: return "tier budget exhausted by pinned or non-evictable tensors";
            case MemoryErrc::tensor_too_large: return "tensor larger than the tier budget";
            case MemoryErrc::table_full: return "tensor table full";
            case MemoryErrc::invalid_tensor: return "invalid or stale tensor id";
            case MemoryErrc::invalid_tier: return "tier unavailable for this tensor";
            case MemoryErrc::read_only: return "tensor is read-only";
            case MemoryErrc::busy: return "tensor copy is leased";
            case MemoryErrc::no_valid_copy: return "eviction would destroy the only valid copy";
            case MemoryErrc::device_out_of_memory: return "device out of memory";
            case MemoryErrc::device_failure: return "device transfer failed";
            case MemoryErrc::unpinned_transfer: return "DMA transfer touches unregistered host memory";
        }
        return "unknown memory error";
    }
};

}  // namespace

const std::error_category& memory_category() noexcept {
    static const MemoryCategory category;
    return category;
}

std::error_code make_error_code(MemoryErrc errc) noexcept { return {static_cast<int>(errc), memory_category()}; }

// ------------------------------------------------------------------------------- EmulatedDevice

EmulatedDevice::EmulatedDevice(std::uint64_t memory_bytes, bool strict_dma)
    : memory_bytes_(memory_bytes), strict_dma_(strict_dma) {}

EmulatedDevice::~EmulatedDevice() = default;

std::uint64_t EmulatedDevice::available_memory() const noexcept {
    const std::lock_guard lock(mutex_);
    return memory_bytes_ - reserved_;
}

EmulatedDevice::Stats EmulatedDevice::stats() const noexcept {
    const std::lock_guard lock(mutex_);
    return stats_;
}

void EmulatedDevice::inject_transfer_failures(std::uint32_t count) noexcept {
    const std::lock_guard lock(mutex_);
    failures_ = count;
}

std::error_code EmulatedDevice::reserve(std::uint64_t bytes, DevicePtr& base) noexcept {
    const std::lock_guard lock(mutex_);
    base = {};
    if (bytes == 0 || bytes > memory_bytes_ - reserved_) {
        return MemoryErrc::device_out_of_memory;
    }
    for (Region& region : regions_) {
        if (region.size != 0) {
            continue;
        }
        try {
            region.storage = PinnedRegion::reserve(static_cast<std::size_t>(bytes), PinPolicy::none);
        } catch (const std::exception&) {
            return MemoryErrc::device_out_of_memory;
        }
        region.base = next_address_;
        region.size = bytes;
        // Leave an unmapped guard gap between regions so an overrun cannot reach a neighbour.
        next_address_ += (bytes + 0xFFFF'FFFFull) & ~0xFFFF'FFFFull;
        next_address_ += 0x1'0000'0000ull;
        reserved_ += bytes;
        stats_.reserved_bytes = reserved_;
        base = {region.base};
        return {};
    }
    return MemoryErrc::device_out_of_memory;
}

void EmulatedDevice::release(DevicePtr base) noexcept {
    const std::lock_guard lock(mutex_);
    for (Region& region : regions_) {
        if (region.size != 0 && region.base == base.address) {
            reserved_ -= region.size;
            stats_.reserved_bytes = reserved_;
            region.storage.release();
            region = Region{};
            return;
        }
    }
}

std::error_code EmulatedDevice::register_host(const std::byte* data, std::size_t size) noexcept {
    const std::lock_guard lock(mutex_);
    if (data == nullptr || size == 0) {
        return std::make_error_code(std::errc::invalid_argument);
    }
    for (HostRange& range : host_) {
        if (range.data == nullptr) {
            range = {data, size};
            return {};
        }
    }
    return MemoryErrc::device_out_of_memory;
}

void EmulatedDevice::unregister_host(const std::byte* data) noexcept {
    const std::lock_guard lock(mutex_);
    for (HostRange& range : host_) {
        if (range.data == data) {
            range = {};
        }
    }
}

std::size_t EmulatedDevice::registered_host_ranges() const noexcept {
    const std::lock_guard lock(mutex_);
    std::size_t count = 0;
    for (const HostRange& range : host_) {
        count += range.data != nullptr ? 1 : 0;
    }
    return count;
}

std::byte* EmulatedDevice::resolve(DevicePtr address, std::uint64_t bytes) const noexcept {
    for (const Region& region : regions_) {
        if (region.size != 0 && address.address >= region.base && address.address - region.base <= region.size &&
            bytes <= region.size - (address.address - region.base)) {
            return region.storage.data() + (address.address - region.base);
        }
    }
    return nullptr;
}

bool EmulatedDevice::registered(const std::byte* data, std::uint64_t bytes) const noexcept {
    if (!strict_dma_) {
        return true;
    }
    const auto p = reinterpret_cast<std::uintptr_t>(data);
    for (const HostRange& range : host_) {
        const auto begin = reinterpret_cast<std::uintptr_t>(range.data);
        if (range.data != nullptr && p >= begin && p - begin <= range.size && bytes <= range.size - (p - begin)) {
            return true;
        }
    }
    return false;
}

bool EmulatedDevice::consume_failure() noexcept {
    if (failures_ == 0) {
        return false;
    }
    --failures_;
    return true;
}

std::error_code EmulatedDevice::copy_to_device(DevicePtr dst, const std::byte* src, std::uint64_t bytes) noexcept {
    const std::lock_guard lock(mutex_);
    std::byte* target = resolve(dst, bytes);
    if (target == nullptr) {
        return MemoryErrc::device_failure;
    }
    if (!registered(src, bytes)) {
        return MemoryErrc::unpinned_transfer;
    }
    if (consume_failure()) {
        return MemoryErrc::device_failure;
    }
    if (bytes != 0) {
        std::memcpy(target, src, static_cast<std::size_t>(bytes));
    }
    stats_.h2d_bytes += bytes;
    ++stats_.h2d_copies;
    return {};
}

std::error_code EmulatedDevice::copy_to_host(std::byte* dst, DevicePtr src, std::uint64_t bytes) noexcept {
    const std::lock_guard lock(mutex_);
    const std::byte* source = resolve(src, bytes);
    if (source == nullptr) {
        return MemoryErrc::device_failure;
    }
    if (!registered(dst, bytes)) {
        return MemoryErrc::unpinned_transfer;
    }
    if (consume_failure()) {
        return MemoryErrc::device_failure;
    }
    if (bytes != 0) {
        std::memcpy(dst, source, static_cast<std::size_t>(bytes));
    }
    stats_.d2h_bytes += bytes;
    ++stats_.d2h_copies;
    return {};
}

}  // namespace blackbox::runtime
