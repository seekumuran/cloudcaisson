// EmulatedDevice and PinnedRegion: the VRAM tier's contract (capacity, opaque addresses, bounds,
// DMA only through registered host memory, fault injection) and page-locked host memory.

#include "blackbox/runtime/device.hpp"
#include "blackbox/runtime/pinned_memory.hpp"

#include <gtest/gtest.h>

#include <utility>
#include <vector>

namespace {

using namespace blackbox::runtime;

TEST(RuntimePinnedRegion, IsPageRoundedWritableAndReportsLocking) {
    PinnedRegion region = PinnedRegion::reserve(10'000, PinPolicy::best_effort);
    const std::size_t page = PinnedRegion::page_size();
    ASSERT_NE(region.data(), nullptr);
    EXPECT_EQ(region.size() % page, 0u);
    EXPECT_GE(region.size(), 10'000u);
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(region.data()) % page, 0u);
    region.data()[0] = std::byte{1};
    region.data()[region.size() - 1] = std::byte{2};
    EXPECT_EQ(region.data()[region.size() - 1], std::byte{2});
    // A modest region must be lockable on any sane system (Windows grows the working set first).
    EXPECT_TRUE(region.locked());

    PinnedRegion moved = std::move(region);
    EXPECT_EQ(region.data(), nullptr);  // NOLINT(bugprone-use-after-move)
    EXPECT_EQ(moved.data()[0], std::byte{1});

    const PinnedRegion unpinned = PinnedRegion::reserve(100, PinPolicy::none);
    EXPECT_FALSE(unpinned.locked());
    EXPECT_EQ(PinnedRegion::reserve(0, PinPolicy::require).data(), nullptr);
}

TEST(RuntimeEmulatedDevice, ReservationsRespectCapacityAndUseOpaqueAddresses) {
    EmulatedDevice device(1 << 20);
    DevicePtr a;
    DevicePtr b;
    ASSERT_FALSE(device.reserve(600 << 10, a));
    EXPECT_EQ(device.available_memory(), (1u << 20) - (600u << 10));
    EXPECT_EQ(device.reserve(600 << 10, b), make_error_code(MemoryErrc::device_out_of_memory));
    EXPECT_FALSE(b);
    ASSERT_FALSE(device.reserve(100 << 10, b));
    EXPECT_NE(a, b);
    // Device addresses are not host pointers: they sit at non-canonical x86-64 addresses.
    EXPECT_GE(a.address, 0x0001'0000'0000'0000ull);
    device.release(a);
    EXPECT_EQ(device.available_memory(), (1u << 20) - (100u << 10));
    EXPECT_EQ(device.stats().reserved_bytes, 100u << 10);
}

TEST(RuntimeEmulatedDevice, TransfersRoundTripOnlyThroughRegisteredMemory) {
    EmulatedDevice device(1 << 16);
    DevicePtr base;
    ASSERT_FALSE(device.reserve(4096, base));
    std::vector<std::byte> staging(256);
    for (std::size_t i = 0; i < staging.size(); ++i) {
        staging[i] = static_cast<std::byte>(i);
    }
    // Unregistered host memory: refused, as a real DMA engine would need it pinned.
    EXPECT_EQ(device.copy_to_device(base, staging.data(), 256), make_error_code(MemoryErrc::unpinned_transfer));
    ASSERT_FALSE(device.register_host(staging.data(), staging.size()));
    EXPECT_EQ(device.registered_host_ranges(), 1u);
    ASSERT_FALSE(device.copy_to_device(base + 1000, staging.data(), 256));
    // A sub-range of a registered range is fine; a range poking out of it is not.
    EXPECT_FALSE(device.copy_to_device(base, staging.data() + 10, 246));
    EXPECT_EQ(device.copy_to_device(base, staging.data() + 10, 247), make_error_code(MemoryErrc::unpinned_transfer));

    std::vector<std::byte> back(256);
    ASSERT_FALSE(device.register_host(back.data(), back.size()));
    ASSERT_FALSE(device.copy_to_host(back.data(), base + 1000, 256));
    EXPECT_EQ(back, staging);
    EXPECT_EQ(device.stats().h2d_bytes, 256u + 246u);
    EXPECT_EQ(device.stats().d2h_bytes, 256u);

    // Out of the reservation.
    EXPECT_EQ(device.copy_to_device(base + 4000, staging.data(), 256), make_error_code(MemoryErrc::device_failure));
    EXPECT_EQ(device.copy_to_host(back.data(), DevicePtr{0x1234}, 4), make_error_code(MemoryErrc::device_failure));

    // Injected faults.
    device.inject_transfer_failures(1);
    EXPECT_EQ(device.copy_to_device(base, staging.data(), 4), make_error_code(MemoryErrc::device_failure));
    EXPECT_FALSE(device.copy_to_device(base, staging.data(), 4));

    device.unregister_host(staging.data());
    EXPECT_EQ(device.registered_host_ranges(), 1u);
    EXPECT_EQ(device.copy_to_device(base, staging.data(), 4), make_error_code(MemoryErrc::unpinned_transfer));

    EmulatedDevice lax(1 << 16, /*strict_dma=*/false);
    DevicePtr lax_base;
    ASSERT_FALSE(lax.reserve(64, lax_base));
    EXPECT_FALSE(lax.copy_to_device(lax_base, staging.data(), 64));
}

}  // namespace
