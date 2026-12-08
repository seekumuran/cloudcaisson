// The heterogeneous memory manager over a real memory-mapped safetensors checkpoint and a
// strict-DMA emulated device: tier movement and data integrity, LRU eviction, lease pinning,
// hard budgets (never exceeded, failures leave no trace), scratch write-back, write
// invalidation, fault injection, id lifetime, and a randomized multi-threaded soak.

#include "blackbox/runtime/memory_manager.hpp"

#include "runtime_test_util.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>

namespace {

using namespace blackbox::runtime;
using bbrt_test::ScratchDir;

constexpr std::uint64_t kKiB = 1024;

std::byte pattern(std::size_t tensor, std::size_t i) { return static_cast<std::byte>((tensor * 31 + i * 7 + 1) & 0xFF); }

/// A checkpoint of `count` U8 tensors "w<i>" of `bytes` each, filled with pattern(i, j).
struct Model {
    ScratchDir dir{"hmm"};
    SafetensorsFile file;

    static SafetensorsFile build(const ScratchDir& dir, std::size_t count, std::size_t bytes) {
        std::vector<std::vector<std::byte>> buffers(count, std::vector<std::byte>(bytes));
        std::vector<TensorSource> sources;
        for (std::size_t i = 0; i < count; ++i) {
            for (std::size_t j = 0; j < bytes; ++j) {
                buffers[i][j] = pattern(i, j);
            }
            sources.push_back({"w" + std::to_string(i), DType::U8, {bytes}, buffers[i]});
        }
        save_safetensors(dir / "model.safetensors", sources);
        return SafetensorsFile::open(dir / "model.safetensors");
    }

    Model(std::size_t count, std::size_t bytes) : file(build(dir, count, bytes)) {}
};

/// Registers w0..w<n-1>.
std::vector<TensorId> register_all(MemoryManager& mm, const SafetensorsFile& file) {
    std::vector<TensorId> ids;
    for (std::size_t i = 0; i < file->size(); ++i) {
        TensorId id;
        EXPECT_FALSE(mm.register_weight(file, "w" + std::to_string(i), id));
        ids.push_back(id);
    }
    return ids;
}

/// Reads device memory back through a registered bounce buffer.
class DeviceReader {
public:
    explicit DeviceReader(EmulatedDevice& device, std::size_t capacity) : device_(device), buffer_(capacity) {
        EXPECT_FALSE(device_.register_host(buffer_.data(), buffer_.size()));
    }
    ~DeviceReader() { device_.unregister_host(buffer_.data()); }
    DeviceReader(const DeviceReader&) = delete;
    DeviceReader& operator=(const DeviceReader&) = delete;

    std::vector<std::byte> read(DevicePtr p, std::size_t n) {
        EXPECT_FALSE(device_.copy_to_host(buffer_.data(), p, n));
        return {buffer_.begin(), buffer_.begin() + static_cast<std::ptrdiff_t>(n)};
    }
    void write(DevicePtr p, std::byte value, std::size_t n) {
        std::fill(buffer_.begin(), buffer_.begin() + static_cast<std::ptrdiff_t>(n), value);
        EXPECT_FALSE(device_.copy_to_device(p, buffer_.data(), n));
    }

private:
    EmulatedDevice& device_;
    std::vector<std::byte> buffer_;
};

bool matches(std::span<const std::byte> bytes, std::size_t tensor) {
    for (std::size_t j = 0; j < bytes.size(); ++j) {
        if (bytes[j] != pattern(tensor, j)) {
            return false;
        }
    }
    return true;
}

MemoryManagerConfig config(std::uint64_t host, std::uint64_t device) {
    MemoryManagerConfig c;
    c.host_budget_bytes = host;
    c.device_budget_bytes = device;
    c.max_tensors = 64;
    c.alignment = 256;
    return c;
}

// ------------------------------------------------------------------------------- construction

TEST(RuntimeMemoryManager, ReservesEverythingUpFrontAndReleasesItAll) {
    EmulatedDevice device(1 << 20);
    {
        MemoryManager mm(config(64 * kKiB + 100, 32 * kKiB), &device);
        const MemoryStats s = mm.stats();
        EXPECT_EQ(s.tier(Tier::host).budget, 64 * kKiB);  // Rounded down to the alignment.
        EXPECT_EQ(s.tier(Tier::device).budget, 32 * kKiB);
        EXPECT_EQ(s.tier(Tier::host).used, 0u);
        EXPECT_TRUE(s.host_locked);
        EXPECT_EQ(device.stats().reserved_bytes, 32 * kKiB);
        EXPECT_EQ(device.registered_host_ranges(), 1u);  // The pinned host tier, for DMA.
        EXPECT_TRUE(mm.has_device());
        EXPECT_TRUE(mm.check_invariants());
    }
    EXPECT_EQ(device.stats().reserved_bytes, 0u);
    EXPECT_EQ(device.registered_host_ranges(), 0u);

    EXPECT_THROW(MemoryManager(config(64 * kKiB, 2 << 20), &device), std::system_error);  // VRAM too small.
    EXPECT_THROW(MemoryManager(config(0, 32 * kKiB), &device), std::invalid_argument);    // No staging tier.
    MemoryManagerConfig bad = config(kKiB, 0);
    bad.max_tensors = 0;
    EXPECT_THROW(MemoryManager(bad, nullptr), std::invalid_argument);
}

// --------------------------------------------------------------------------------- the tiers

TEST(RuntimeMemoryManager, NvmeLeasesAliasTheMappingAndAreReadOnly) {
    const Model model(2, 1000);
    MemoryManager mm(config(16 * kKiB, 0), nullptr);
    const auto ids = register_all(mm, model.file);

    Lease lease;
    ASSERT_FALSE(mm.acquire(ids[1], Tier::nvme, Access::read, lease));
    EXPECT_EQ(lease.bytes().data(), model.file->at("w1").bytes.data());  // Zero copy.
    EXPECT_TRUE(matches(lease.bytes(), 1));
    EXPECT_TRUE(lease.mutable_bytes().empty());
    EXPECT_EQ(mm.stats().tier(Tier::host).used, 0u);

    Lease w;
    EXPECT_EQ(mm.acquire(ids[0], Tier::nvme, Access::write, w), make_error_code(MemoryErrc::read_only));
    EXPECT_EQ(mm.acquire(ids[0], Tier::host, Access::write, w), make_error_code(MemoryErrc::read_only));
    EXPECT_EQ(mm.acquire(ids[0], Tier::device, Access::read, w), make_error_code(MemoryErrc::invalid_tier));
    EXPECT_FALSE(w);
}

TEST(RuntimeMemoryManager, WeightsMoveNvmeToHostToDeviceIntact) {
    const Model model(3, 5000);
    EmulatedDevice device(1 << 20);  // strict DMA: every transfer must come from the pinned tier.
    MemoryManager mm(config(64 * kKiB, 64 * kKiB), &device);
    const auto ids = register_all(mm, model.file);
    DeviceReader reader(device, 8 * kKiB);

    {
        Lease host;
        ASSERT_FALSE(mm.acquire(ids[2], Tier::host, Access::read, host));
        EXPECT_TRUE(matches(host.bytes(), 2));
        // The copy lives inside the pinned host region, not in the mapping.
        const auto region = mm.host_region();
        EXPECT_GE(host.bytes().data(), region.data());
        EXPECT_LE(host.bytes().data() + host.size(), region.data() + region.size());
        EXPECT_NE(host.bytes().data(), model.file->at("w2").bytes.data());
    }
    Lease dev;
    ASSERT_FALSE(mm.acquire(ids[2], Tier::device, Access::read, dev));
    EXPECT_TRUE(dev.bytes().empty());
    EXPECT_TRUE(matches(reader.read(dev.device_ptr(), 5000), 2));
    Lease dev0;
    ASSERT_FALSE(mm.acquire(ids[0], Tier::device, Access::read, dev0));  // Staged through host.
    EXPECT_TRUE(matches(reader.read(dev0.device_ptr(), 5000), 0));

    const MemoryStats s = mm.stats();
    EXPECT_EQ(s.nvme_to_host_bytes, 10'000u);
    EXPECT_EQ(s.host_to_device_bytes, 10'000u);
    EXPECT_EQ(s.tier(Tier::host).misses, 2u);
    EXPECT_EQ(s.tier(Tier::host).hits, 1u);  // w2 was already on the host when promoted.
    EXPECT_EQ(s.tier(Tier::device).misses, 2u);
    EXPECT_TRUE(mm.is_resident(ids[0], Tier::host));  // Inclusive by default.
    Lease again;
    ASSERT_FALSE(mm.acquire(ids[0], Tier::device, Access::read, again));
    EXPECT_EQ(again.device_ptr(), dev0.device_ptr());
    EXPECT_EQ(mm.stats().tier(Tier::device).hits, 1u);
    EXPECT_TRUE(mm.check_invariants());
}

TEST(RuntimeMemoryManager, ExclusiveModeDropsStagingCopies) {
    const Model model(2, 4000);
    EmulatedDevice device(1 << 20);
    MemoryManagerConfig c = config(16 * kKiB, 16 * kKiB);
    c.inclusive = false;
    MemoryManager mm(c, &device);
    const auto ids = register_all(mm, model.file);
    {
        Lease dev;
        ASSERT_FALSE(mm.acquire(ids[0], Tier::device, Access::read, dev));
    }
    EXPECT_TRUE(mm.is_resident(ids[0], Tier::device));
    EXPECT_FALSE(mm.is_resident(ids[0], Tier::host));
    EXPECT_EQ(mm.stats().tier(Tier::host).used, 0u);
    // A weight already on the host before promotion stays there.
    ASSERT_FALSE(mm.prefetch(ids[1], Tier::host));
    ASSERT_FALSE(mm.prefetch(ids[1], Tier::device));
    EXPECT_TRUE(mm.is_resident(ids[1], Tier::host));
    EXPECT_TRUE(mm.check_invariants());
}

// -------------------------------------------------------------------------- budgets & eviction

TEST(RuntimeMemoryManager, EvictsLeastRecentlyUsedToStayWithinBudget) {
    const Model model(5, 4 * kKiB);
    MemoryManager mm(config(12 * kKiB, 0), nullptr);  // Room for exactly three.
    const auto ids = register_all(mm, model.file);
    for (int i = 0; i < 3; ++i) {
        ASSERT_FALSE(mm.prefetch(ids[static_cast<std::size_t>(i)], Tier::host));
    }
    // Touch w0 so w1 becomes least recently used.
    ASSERT_FALSE(mm.prefetch(ids[0], Tier::host));
    ASSERT_FALSE(mm.prefetch(ids[3], Tier::host));
    EXPECT_TRUE(mm.is_resident(ids[0], Tier::host));
    EXPECT_FALSE(mm.is_resident(ids[1], Tier::host));
    EXPECT_TRUE(mm.is_resident(ids[2], Tier::host));
    EXPECT_TRUE(mm.is_resident(ids[3], Tier::host));
    const MemoryStats s = mm.stats();
    EXPECT_EQ(s.tier(Tier::host).used, 12 * kKiB);
    EXPECT_EQ(s.tier(Tier::host).peak, 12 * kKiB);
    EXPECT_EQ(s.tier(Tier::host).evictions, 1u);
    // Evicted weights come back intact from NVMe.
    Lease back;
    ASSERT_FALSE(mm.acquire(ids[1], Tier::host, Access::read, back));
    EXPECT_TRUE(matches(back.bytes(), 1));
    EXPECT_TRUE(mm.check_invariants());
}

TEST(RuntimeMemoryManager, LeasedCopiesAreNeverEvictedAndExhaustionChangesNothing) {
    const Model model(4, 4 * kKiB);
    MemoryManager mm(config(12 * kKiB, 0), nullptr);
    const auto ids = register_all(mm, model.file);
    std::array<Lease, 3> held;
    for (std::size_t i = 0; i < 3; ++i) {
        ASSERT_FALSE(mm.acquire(ids[i], Tier::host, Access::read, held[i]));
    }
    const MemoryStats before = mm.stats();
    Lease fourth;
    EXPECT_EQ(mm.acquire(ids[3], Tier::host, Access::read, fourth), make_error_code(MemoryErrc::budget_exhausted));
    EXPECT_FALSE(fourth);
    const MemoryStats after = mm.stats();
    EXPECT_EQ(after.tier(Tier::host).used, before.tier(Tier::host).used);
    EXPECT_EQ(after.tier(Tier::host).evictions, 0u);
    for (std::size_t i = 0; i < 3; ++i) {
        EXPECT_TRUE(matches(held[i].bytes(), i)) << "a leased copy was overwritten";
    }
    EXPECT_EQ(mm.evict(ids[0], Tier::host), make_error_code(MemoryErrc::busy));
    EXPECT_EQ(mm.trim(Tier::host, 0), make_error_code(MemoryErrc::budget_exhausted));

    held[1].release();
    ASSERT_FALSE(mm.acquire(ids[3], Tier::host, Access::read, fourth));
    EXPECT_FALSE(mm.is_resident(ids[1], Tier::host));
    EXPECT_TRUE(matches(fourth.bytes(), 3));
    EXPECT_TRUE(mm.check_invariants());
}

TEST(RuntimeMemoryManager, OversizedTensorsAndFullTablesAreRefused) {
    const Model model(1, 20 * kKiB);
    EmulatedDevice device(1 << 20);
    MemoryManagerConfig c = config(16 * kKiB, 32 * kKiB);
    c.max_tensors = 2;
    MemoryManager mm(c, &device);
    TensorId w;
    ASSERT_FALSE(mm.register_weight(model.file, "w0", w));
    Lease lease;
    EXPECT_EQ(mm.acquire(w, Tier::host, Access::read, lease), make_error_code(MemoryErrc::tensor_too_large));
    // The device could hold it, but it must be staged through a host tier that cannot.
    EXPECT_EQ(mm.acquire(w, Tier::device, Access::read, lease), make_error_code(MemoryErrc::tensor_too_large));
    ASSERT_FALSE(mm.acquire(w, Tier::nvme, Access::read, lease));  // Still readable in place.

    TensorId s;
    EXPECT_EQ(mm.create_scratch(64 * kKiB, Tier::device, s), make_error_code(MemoryErrc::tensor_too_large));
    ASSERT_FALSE(mm.create_scratch(kKiB, Tier::host, s));
    TensorId t;
    EXPECT_EQ(mm.create_scratch(kKiB, Tier::host, t), make_error_code(MemoryErrc::table_full));
    EXPECT_EQ(mm.register_weight(model.file, "w0", t), make_error_code(MemoryErrc::table_full));
    EXPECT_EQ(mm.register_weight(model.file, "nope", t), make_error_code(MemoryErrc::invalid_tensor));
    EXPECT_TRUE(mm.check_invariants());
}

// --------------------------------------------------------------------------------- scratch

TEST(RuntimeMemoryManager, DirtyDeviceScratchIsWrittenBackNotLost) {
    EmulatedDevice device(1 << 20);
    MemoryManager mm(config(16 * kKiB, 8 * kKiB), &device);
    DeviceReader io(device, 8 * kKiB);

    TensorId kv;
    ASSERT_FALSE(mm.create_scratch(4 * kKiB, Tier::device, kv));
    EXPECT_FALSE(mm.is_resident(kv, Tier::host));
    {
        Lease w;
        ASSERT_FALSE(mm.acquire(kv, Tier::device, Access::write, w));
        io.write(w.device_ptr(), std::byte{0xAB}, 4 * kKiB);
    }
    // Fill the device with another scratch tensor: kv's only copy must be written back.
    TensorId other;
    ASSERT_FALSE(mm.create_scratch(8 * kKiB, Tier::device, other));
    EXPECT_FALSE(mm.is_resident(kv, Tier::device));
    ASSERT_TRUE(mm.is_resident(kv, Tier::host));
    EXPECT_EQ(mm.stats().writebacks, 1u);
    Lease r;
    ASSERT_FALSE(mm.acquire(kv, Tier::host, Access::read, r));
    for (const std::byte b : r.bytes()) {
        ASSERT_EQ(b, std::byte{0xAB});
    }
    r.release();
    // Its host copy is now the only copy: it cannot be evicted.
    EXPECT_EQ(mm.evict(kv, Tier::host), make_error_code(MemoryErrc::no_valid_copy));
    EXPECT_EQ(mm.trim(Tier::host, 0), make_error_code(MemoryErrc::budget_exhausted));
    EXPECT_TRUE(mm.is_resident(kv, Tier::host));
    EXPECT_TRUE(mm.check_invariants());
}

TEST(RuntimeMemoryManager, WriteBackNeedsHostRoomOrTheDeviceVictimIsKept) {
    EmulatedDevice device(1 << 20);
    MemoryManager mm(config(4 * kKiB, 4 * kKiB), &device);
    TensorId a;
    ASSERT_FALSE(mm.create_scratch(4 * kKiB, Tier::device, a));
    TensorId h;
    ASSERT_FALSE(mm.create_scratch(4 * kKiB, Tier::host, h));  // Host tier now full and unevictable.
    TensorId b;
    EXPECT_EQ(mm.create_scratch(4 * kKiB, Tier::device, b), make_error_code(MemoryErrc::budget_exhausted));
    EXPECT_TRUE(mm.is_resident(a, Tier::device));  // Not dropped without a write-back.
    EXPECT_EQ(mm.stats().writebacks, 0u);
    EXPECT_EQ(mm.stats().registered, 2u);          // The failed create left nothing behind.
    EXPECT_TRUE(mm.check_invariants());
}

TEST(RuntimeMemoryManager, StagingCopyCannotBeEvictedByTheWriteBackItTriggers) {
    // Host and device hold one 4 KiB tensor each. Promoting weight W stages it into the only
    // host slot; making device room means writing dirty scratch D back into... that same slot.
    // The staging copy must win: the promotion fails cleanly instead of shipping D's bytes to
    // the device as W.
    const Model model(1, 4 * kKiB);
    EmulatedDevice device(1 << 20);
    MemoryManager mm(config(4 * kKiB, 4 * kKiB), &device);
    const auto ids = register_all(mm, model.file);
    DeviceReader io(device, 4 * kKiB);
    TensorId d;
    ASSERT_FALSE(mm.create_scratch(4 * kKiB, Tier::device, d));
    {
        Lease w;
        ASSERT_FALSE(mm.acquire(d, Tier::device, Access::write, w));
        io.write(w.device_ptr(), std::byte{0xEE}, 4 * kKiB);
    }
    Lease lease;
    EXPECT_EQ(mm.acquire(ids[0], Tier::device, Access::read, lease), make_error_code(MemoryErrc::budget_exhausted));
    EXPECT_FALSE(lease);
    EXPECT_TRUE(mm.is_resident(d, Tier::device));
    EXPECT_EQ(mm.stats().writebacks, 0u);
    Lease host;
    ASSERT_FALSE(mm.acquire(ids[0], Tier::host, Access::read, host));
    EXPECT_TRUE(matches(host.bytes(), 0));
    host.release();
    Lease scratch;
    ASSERT_FALSE(mm.acquire(d, Tier::device, Access::read, scratch));
    for (const std::byte b : io.read(scratch.device_ptr(), 4 * kKiB)) {
        ASSERT_EQ(b, std::byte{0xEE});
    }
    EXPECT_TRUE(mm.check_invariants());
}

TEST(RuntimeMemoryManager, WritesInvalidateOtherTiersAndBlockStaleReads) {
    EmulatedDevice device(1 << 20);
    MemoryManager mm(config(16 * kKiB, 16 * kKiB), &device);
    DeviceReader io(device, 4 * kKiB);
    TensorId t;
    ASSERT_FALSE(mm.create_scratch(2 * kKiB, Tier::host, t));
    {
        Lease zero;
        ASSERT_FALSE(mm.acquire(t, Tier::host, Access::read, zero));
        for (const std::byte b : zero.bytes()) {
            ASSERT_EQ(b, std::byte{0});  // Host scratch starts zeroed.
        }
    }
    ASSERT_FALSE(mm.prefetch(t, Tier::device));
    ASSERT_TRUE(mm.is_resident(t, Tier::device));

    Lease w;
    ASSERT_FALSE(mm.acquire(t, Tier::host, Access::write, w));
    EXPECT_FALSE(mm.is_resident(t, Tier::device));  // The device copy is now stale: gone.
    std::fill(w.mutable_bytes().begin(), w.mutable_bytes().end(), std::byte{0x5C});
    Lease r;
    EXPECT_EQ(mm.acquire(t, Tier::device, Access::read, r), make_error_code(MemoryErrc::busy));
    EXPECT_EQ(mm.prefetch(t, Tier::device), make_error_code(MemoryErrc::busy));
    w.release();

    ASSERT_FALSE(mm.acquire(t, Tier::device, Access::read, r));
    const auto on_device = io.read(r.device_ptr(), 2 * kKiB);
    for (const std::byte b : on_device) {
        ASSERT_EQ(b, std::byte{0x5C});
    }
    // Writing on the host while the device copy is being read would invalidate it under a reader.
    Lease w2;
    EXPECT_EQ(mm.acquire(t, Tier::host, Access::write, w2), make_error_code(MemoryErrc::busy));
    EXPECT_TRUE(mm.check_invariants());
}

// ------------------------------------------------------------------------- failures & lifetime

TEST(RuntimeMemoryManager, FailedTransfersLeakNothingAndCanBeRetried) {
    const Model model(1, 3000);
    EmulatedDevice device(1 << 20);
    MemoryManager mm(config(16 * kKiB, 16 * kKiB), &device);
    const auto ids = register_all(mm, model.file);
    DeviceReader io(device, 4 * kKiB);

    device.inject_transfer_failures(1);
    Lease lease;
    EXPECT_EQ(mm.acquire(ids[0], Tier::device, Access::read, lease), make_error_code(MemoryErrc::device_failure));
    EXPECT_FALSE(lease);
    EXPECT_EQ(mm.stats().tier(Tier::device).used, 0u);
    EXPECT_TRUE(mm.is_resident(ids[0], Tier::host));  // The staged copy is a valid cache entry.
    EXPECT_TRUE(mm.check_invariants());

    ASSERT_FALSE(mm.acquire(ids[0], Tier::device, Access::read, lease));
    EXPECT_TRUE(matches(io.read(lease.device_ptr(), 3000), 0));
}

TEST(RuntimeMemoryManager, IdsGoStaleAfterUnregisterAndLeasesBlockIt) {
    const Model model(1, 1000);
    MemoryManager mm(config(16 * kKiB, 0), nullptr);
    const auto ids = register_all(mm, model.file);
    Lease lease;
    ASSERT_FALSE(mm.acquire(ids[0], Tier::host, Access::read, lease));
    EXPECT_EQ(mm.unregister(ids[0]), make_error_code(MemoryErrc::busy));
    lease.release();
    ASSERT_FALSE(mm.unregister(ids[0]));
    EXPECT_EQ(mm.stats().tier(Tier::host).used, 0u);
    EXPECT_EQ(mm.acquire(ids[0], Tier::host, Access::read, lease), make_error_code(MemoryErrc::invalid_tensor));
    EXPECT_EQ(mm.unregister(ids[0]), make_error_code(MemoryErrc::invalid_tensor));

    TensorId reused;
    ASSERT_FALSE(mm.create_scratch(100, Tier::host, reused));
    EXPECT_EQ(reused.index, ids[0].index);  // Same slot...
    EXPECT_NE(reused, ids[0]);              // ...new generation: the old id cannot reach it.
    EXPECT_FALSE(mm.is_resident(ids[0], Tier::host));
    EXPECT_EQ(mm.evict(TensorId{}, Tier::host), make_error_code(MemoryErrc::invalid_tensor));
}

TEST(RuntimeMemoryManager, LeasesMoveAndReleaseOnce) {
    const Model model(1, 1000);
    MemoryManager mm(config(16 * kKiB, 0), nullptr);
    const auto ids = register_all(mm, model.file);
    Lease a;
    ASSERT_FALSE(mm.acquire(ids[0], Tier::host, Access::read, a));
    Lease b = std::move(a);
    EXPECT_FALSE(a);  // NOLINT(bugprone-use-after-move)
    Lease c;
    c = std::move(b);
    EXPECT_EQ(mm.evict(ids[0], Tier::host), make_error_code(MemoryErrc::busy));
    // Re-acquiring into a held lease releases the old pin first.
    ASSERT_FALSE(mm.acquire(ids[0], Tier::host, Access::read, c));
    c.release();
    c.release();
    EXPECT_FALSE(mm.evict(ids[0], Tier::host));
    EXPECT_TRUE(mm.check_invariants());
}

// -------------------------------------------------------------------------------------- soak

TEST(RuntimeMemoryManager, RandomizedWorkloadNeverExceedsBudgetsOrCorruptsData) {
    const Model model(24, 3 * kKiB + 17);
    EmulatedDevice device(1 << 20);
    MemoryManager mm(config(40 * kKiB, 24 * kKiB), &device);
    const auto weights = register_all(mm, model.file);
    DeviceReader io(device, 8 * kKiB);
    std::vector<TensorId> scratch;
    std::vector<std::byte> scratch_value;
    std::mt19937_64 rng(3636);
    std::vector<Lease> held;
    std::size_t exhausted = 0;

    for (int step = 0; step < 6000; ++step) {
        const auto op = rng() % 10;
        if (op < 5) {
            const std::size_t w = rng() % weights.size();
            const Tier tier = static_cast<Tier>(rng() % 3);
            Lease lease;
            const std::error_code ec = mm.acquire(weights[w], tier, Access::read, lease);
            if (ec) {
                ASSERT_EQ(ec, make_error_code(MemoryErrc::budget_exhausted)) << ec.message();
                ++exhausted;
            } else if (tier == Tier::device) {
                ASSERT_TRUE(matches(io.read(lease.device_ptr(), lease.size()), w)) << "step " << step;
            } else {
                ASSERT_TRUE(matches(lease.bytes(), w)) << "step " << step;
            }
            if (lease && rng() % 4 == 0 && held.size() < 6) {
                held.push_back(std::move(lease));
            }
        } else if (op < 7 && !held.empty()) {
            held.erase(held.begin() + static_cast<std::ptrdiff_t>(rng() % held.size()));
        } else if (op == 7 && scratch.size() < 6) {
            TensorId id;
            const Tier home = rng() % 2 == 0 ? Tier::host : Tier::device;
            if (!mm.create_scratch(2 * kKiB, home, id)) {
                // Stamp it with a value so write-backs can be verified.
                const auto value = static_cast<std::byte>(rng() % 255 + 1);
                Lease w;
                if (!mm.acquire(id, home, Access::write, w)) {
                    if (home == Tier::host) {
                        std::fill(w.mutable_bytes().begin(), w.mutable_bytes().end(), value);
                    } else {
                        io.write(w.device_ptr(), value, 2 * kKiB);
                    }
                    scratch.push_back(id);
                    scratch_value.push_back(value);
                } else {
                    ASSERT_FALSE(mm.unregister(id));
                }
            }
        } else if (op == 8 && !scratch.empty()) {
            const std::size_t s = rng() % scratch.size();
            const Tier tier = rng() % 2 == 0 ? Tier::host : Tier::device;
            Lease r;
            if (!mm.acquire(scratch[s], tier, Access::read, r)) {
                const auto bytes = tier == Tier::host ? std::vector<std::byte>(r.bytes().begin(), r.bytes().end())
                                                      : io.read(r.device_ptr(), r.size());
                for (const std::byte b : bytes) {
                    ASSERT_EQ(b, scratch_value[s]) << "scratch lost data at step " << step;
                }
            }
        } else {
            const Tier tier = rng() % 2 == 0 ? Tier::host : Tier::device;
            const std::size_t w = rng() % weights.size();
            const std::error_code ec = mm.evict(weights[w], tier);
            ASSERT_TRUE(!ec || ec == make_error_code(MemoryErrc::busy)) << ec.message();
        }
        const MemoryStats s = mm.stats();
        ASSERT_LE(s.tier(Tier::host).used, 40 * kKiB);
        ASSERT_LE(s.tier(Tier::device).used, 24 * kKiB);
        if (step % 50 == 0) {
            ASSERT_TRUE(mm.check_invariants()) << "step " << step;
        }
    }
    held.clear();
    const MemoryStats s = mm.stats();
    EXPECT_LE(s.tier(Tier::host).peak, 40 * kKiB);
    EXPECT_LE(s.tier(Tier::device).peak, 24 * kKiB);
    EXPECT_GT(s.tier(Tier::host).evictions, 100u);
    EXPECT_GT(s.tier(Tier::device).evictions, 100u);
    EXPECT_LT(exhausted, 300u);  // Only a handful of leases are held, so exhaustion is rare.
    EXPECT_TRUE(mm.check_invariants());
}

TEST(RuntimeMemoryManager, ConcurrentLeasesStayConsistent) {
    const Model model(16, 2 * kKiB);
    EmulatedDevice device(1 << 20);
    MemoryManager mm(config(20 * kKiB, 12 * kKiB), &device);
    const auto ids = register_all(mm, model.file);
    std::atomic<int> corrupt{0};
    std::atomic<int> other_errors{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&, t] {
            std::mt19937_64 rng(static_cast<std::uint64_t>(t) + 1);
            for (int i = 0; i < 1500; ++i) {
                const std::size_t w = rng() % ids.size();
                const Tier tier = rng() % 3 == 0 ? Tier::device : Tier::host;
                Lease lease;
                const std::error_code ec = mm.acquire(ids[w], tier, Access::read, lease);
                if (ec) {
                    if (ec != make_error_code(MemoryErrc::budget_exhausted)) {
                        ++other_errors;
                    }
                    continue;
                }
                if (tier == Tier::host && !matches(lease.bytes(), w)) {
                    ++corrupt;
                }
            }
        });
    }
    for (std::thread& th : threads) {
        th.join();
    }
    EXPECT_EQ(corrupt.load(), 0);
    EXPECT_EQ(other_errors.load(), 0);
    EXPECT_TRUE(mm.check_invariants());
    const MemoryStats s = mm.stats();
    EXPECT_LE(s.tier(Tier::host).peak, 20 * kKiB);
    EXPECT_LE(s.tier(Tier::device).peak, 12 * kKiB);
}

}  // namespace
