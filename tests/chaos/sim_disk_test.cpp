#include "blackbox/chaos/fail_point.hpp"
#include "blackbox/chaos/sim_disk.hpp"
#include "blackbox/storage/storage_error.hpp"

#include <gtest/gtest.h>

#include <string>
#include <vector>

namespace blackbox::chaos {
namespace {

using storage::StorageErrc;

std::vector<std::byte> bytes(const std::string& s) {
    std::vector<std::byte> out;
    for (const char c : s) {
        out.push_back(static_cast<std::byte>(c));
    }
    return out;
}

std::string text(const std::vector<std::byte>& b) { return {reinterpret_cast<const char*>(b.data()), b.size()}; }

TEST(SimDisk, CleanPowerLossKeepsOnlySyncedBytes) {
    SimDisk disk(1);
    std::shared_ptr<storage::LogStorage> f;
    ASSERT_FALSE(disk.open("a", true, f));
    ASSERT_FALSE(f->write_at(0, bytes("durable")));
    ASSERT_FALSE(f->sync());
    ASSERT_FALSE(f->write_at(7, bytes("+volatile")));
    EXPECT_EQ(disk.unsynced_bytes("a"), 9u);
    disk.power_loss(PowerLoss::clean);
    EXPECT_EQ(text(disk.current_image("a")), "durable");
    EXPECT_EQ(disk.stats().lost_bytes, 9u);
}

TEST(SimDisk, HandlesDieWithThePower) {
    SimDisk disk(1);
    std::shared_ptr<storage::LogStorage> f;
    ASSERT_FALSE(disk.open("a", true, f));
    disk.power_loss(PowerLoss::clean);
    EXPECT_EQ(f->write_at(0, bytes("x")), make_error_code(StorageErrc::simulated_crash));
    EXPECT_EQ(f->sync(), make_error_code(StorageErrc::simulated_crash));
    std::shared_ptr<storage::LogStorage> again;
    EXPECT_FALSE(disk.open("a", false, again));  // the dead handle no longer locks the file
    f.reset();                                    // and destroying it does not unlock the new one
    std::shared_ptr<storage::LogStorage> third;
    EXPECT_EQ(disk.open("a", false, third), make_error_code(StorageErrc::file_locked));
}

TEST(SimDisk, TornPowerLossKeepsAPrefixOfTheUnsyncedTail) {
    bool saw_partial = false;
    for (std::uint64_t seed = 1; seed < 64; ++seed) {
        SimDisk disk(seed);
        std::shared_ptr<storage::LogStorage> f;
        ASSERT_FALSE(disk.open("a", true, f));
        ASSERT_FALSE(f->write_at(0, bytes("HEAD")));
        ASSERT_FALSE(f->sync());
        ASSERT_FALSE(f->write_at(4, bytes("0123456789")));
        disk.power_loss(PowerLoss::torn);
        const std::string after = text(disk.current_image("a"));
        ASSERT_GE(after.size(), 4u);
        ASSERT_LE(after.size(), 14u);
        EXPECT_EQ(after.substr(0, 4), "HEAD") << "synced bytes are never lost";
        if (after.size() > 5) {
            // every kept byte but the last (which may be torn) is what was written
            EXPECT_EQ(after.substr(4, after.size() - 5), std::string("0123456789").substr(0, after.size() - 5));
        }
        saw_partial = saw_partial || (after.size() > 4 && after.size() < 14);
        EXPECT_EQ(disk.durable_image("a"), disk.current_image("a"));
    }
    EXPECT_TRUE(saw_partial);
}

TEST(SimDisk, OverwritesInsideTheDurableRegionAreNeverHalfKept) {
    SimDisk disk(3);
    std::shared_ptr<storage::LogStorage> f;
    ASSERT_FALSE(disk.open("a", true, f));
    ASSERT_FALSE(f->write_at(0, bytes("aaaa")));
    ASSERT_FALSE(f->sync());
    ASSERT_FALSE(f->write_at(1, bytes("bbbbbb")));
    disk.power_loss(PowerLoss::torn);
    EXPECT_EQ(text(disk.current_image("a")), "aaaa");
}

TEST(SimDisk, RenameAndRemoveAreDurable) {
    SimDisk disk(1);
    std::shared_ptr<storage::LogStorage> f;
    ASSERT_FALSE(disk.open("tmp", true, f));
    ASSERT_FALSE(f->write_at(0, bytes("data")));
    ASSERT_FALSE(f->sync());
    EXPECT_EQ(disk.rename("tmp", "final"), make_error_code(StorageErrc::file_locked));
    f.reset();
    ASSERT_FALSE(disk.rename("tmp", "final"));
    ASSERT_FALSE(disk.open("gone", true, f));
    f.reset();
    ASSERT_FALSE(disk.remove("gone"));
    disk.power_loss(PowerLoss::clean);
    std::vector<std::string> names;
    ASSERT_FALSE(disk.list(names));
    EXPECT_EQ(names, std::vector<std::string>{"final"});
    EXPECT_EQ(text(disk.current_image("final")), "data");
}

TEST(SimDisk, InjectedDeviceFaults) {
    SimDisk disk(9);
    disk.set_faults({.write_error_ppm = 1'000'000, .sync_error_ppm = 0, .torn_write_ppm = 0, .lying_fsync = false});
    std::shared_ptr<storage::LogStorage> f;
    ASSERT_FALSE(disk.open("a", true, f));
    EXPECT_EQ(f->write_at(0, bytes("x")), make_error_code(StorageErrc::injected_io_error));
    std::uint64_t size = 99;
    ASSERT_FALSE(f->size(size));
    EXPECT_EQ(size, 0u);
    disk.set_faults({.write_error_ppm = 0, .sync_error_ppm = 1'000'000, .torn_write_ppm = 0, .lying_fsync = false});
    ASSERT_FALSE(f->write_at(0, bytes("abc")));
    EXPECT_EQ(f->sync(), make_error_code(StorageErrc::injected_io_error));
    disk.power_loss(PowerLoss::clean);
    EXPECT_TRUE(disk.current_image("a").empty()) << "a failed fsync makes nothing durable";
    EXPECT_EQ(disk.stats().write_errors, 1u);
    EXPECT_EQ(disk.stats().sync_errors, 1u);
}

TEST(SimDisk, ShortWritesLandAPrefix) {
    SimDisk disk(4);
    disk.set_faults({.write_error_ppm = 1'000'000, .sync_error_ppm = 0, .torn_write_ppm = 1'000'000,
                     .lying_fsync = false});
    std::shared_ptr<storage::LogStorage> f;
    ASSERT_FALSE(disk.open("a", true, f));
    EXPECT_TRUE(f->write_at(0, bytes("0123456789")));
    const std::string landed = text(disk.current_image("a"));
    EXPECT_LT(landed.size(), 10u);
    EXPECT_EQ(landed, std::string("0123456789").substr(0, landed.size()));
    EXPECT_EQ(disk.stats().short_writes, 1u);
}

TEST(SimDisk, LyingFsyncLosesEverything) {
    SimDisk disk(1);
    disk.set_faults({.write_error_ppm = 0, .sync_error_ppm = 0, .torn_write_ppm = 0, .lying_fsync = true});
    std::shared_ptr<storage::LogStorage> f;
    ASSERT_FALSE(disk.open("a", true, f));
    ASSERT_FALSE(f->write_at(0, bytes("acknowledged")));
    ASSERT_FALSE(f->sync());
    disk.power_loss(PowerLoss::clean);
    EXPECT_TRUE(disk.current_image("a").empty());
}

TEST(SimDisk, FailPointsReachTheDevice) {
    SimDisk disk(1);
    FailPointSet set;
    set.arm("disk.sync", {FailAction::error, 1, 1, 1'000'000});
    set.arm("disk.write", {FailAction::crash, 2, 1, 1'000'000});
    const FailPointScope scope(&set);
    std::shared_ptr<storage::LogStorage> f;
    ASSERT_FALSE(disk.open("a", true, f));
    ASSERT_FALSE(f->write_at(0, bytes("1")));
    ASSERT_FALSE(f->sync());
    ASSERT_FALSE(f->write_at(1, bytes("2")));
    EXPECT_EQ(f->sync(), make_error_code(StorageErrc::injected_io_error));  // second sync
    EXPECT_THROW(static_cast<void>(f->write_at(2, bytes("3"))), SimulatedCrash);  // third write
}

}  // namespace
}  // namespace blackbox::chaos
