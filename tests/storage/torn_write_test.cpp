// DiskManager under injected faults: torn data pages, torn metadata, failed writes, crashes
// at sync, and seed-for-seed reproducibility of the resulting file bytes.

#include "blackbox/storage/disk_manager.hpp"
#include "blackbox/storage/slotted_page.hpp"

#include "storage_test_support.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <memory>
#include <vector>

namespace blackbox::storage {
namespace {

using testing::patterned_page;
using testing::same_sector;
using testing::TempFile;

std::unique_ptr<DiskManager> open_ok(const std::filesystem::path& path, const DiskManagerOptions& options = {}) {
    std::error_code ec;
    auto manager = DiskManager::open(path, options, ec);
    EXPECT_FALSE(ec) << ec.message();
    return manager;
}

/// A file with `count` allocated, synced pages, each holding patterned_page(page).
void prepare(const std::filesystem::path& path, int count) {
    auto disk = open_ok(path);
    for (int i = 0; i < count; ++i) {
        PageId page = kInvalidPageId;
        ASSERT_FALSE(disk->allocate_page(page));
        ASSERT_FALSE(disk->write_page(page, patterned_page(page).bytes()));
    }
    ASSERT_FALSE(disk->close());
}

TEST(TornWrite, PrefixTearThenCrashLeavesMixedPage) {
    TempFile file;
    prepare(file.path(), 3);
    const PageId page = 3;
    const PageBuffer old_contents = patterned_page(page);
    const PageBuffer new_contents = patterned_page(1000);

    {
        auto injector = std::make_shared<ScriptedFaultInjector>();
        injector->on_page(page, FaultDecision::torn_prefix(5));
        DiskManagerOptions options;
        options.fault_injector = injector;
        auto disk = open_ok(file.path(), options);

        ASSERT_FALSE(disk->write_page(2, patterned_page(2).bytes()));
        EXPECT_EQ(disk->write_page(page, new_contents.bytes()), StorageErrc::simulated_crash);
        EXPECT_TRUE(disk->crashed());
        EXPECT_EQ(disk->stats().torn_writes, 1u);

        // Power is gone: nothing else happens, not even on close.
        PageBuffer buffer;
        PageId fresh = kInvalidPageId;
        EXPECT_EQ(disk->read_page(2, buffer.bytes()), StorageErrc::simulated_crash);
        EXPECT_EQ(disk->write_page(2, buffer.bytes()), StorageErrc::simulated_crash);
        EXPECT_EQ(disk->allocate_page(fresh), StorageErrc::simulated_crash);
        EXPECT_EQ(disk->deallocate_page(2), StorageErrc::simulated_crash);
        EXPECT_EQ(disk->sync(), StorageErrc::simulated_crash);
        EXPECT_EQ(disk->close(), StorageErrc::simulated_crash);

        const auto history = injector->history();
        ASSERT_EQ(history.size(), 2u);
        EXPECT_EQ(history[0].event, (WriteEvent{0, 2, WriteKind::data}));
        EXPECT_EQ(history[1].event, (WriteEvent{1, page, WriteKind::data}));
    }

    auto disk = open_ok(file.path());
    PageBuffer after;
    ASSERT_FALSE(disk->read_page(page, after.bytes()));
    for (std::size_t sector = 0; sector < kSectorsPerPage; ++sector) {
        const PageBuffer& expected = sector < 5 ? new_contents : old_contents;
        EXPECT_TRUE(same_sector(after.bytes(), expected.bytes(), sector)) << "sector " << sector;
    }
}

TEST(TornWrite, ArbitrarySectorMaskSilentTear) {
    TempFile file;
    prepare(file.path(), 1);
    const PageId page = 2;
    const PageBuffer old_contents = patterned_page(page);
    const PageBuffer new_contents = patterned_page(77);
    constexpr std::uint16_t kMask = 0b1010'0000'1100'0101;

    auto injector = std::make_shared<ScriptedFaultInjector>();
    injector->on_page(page, FaultDecision::torn(kMask, /*crash_after=*/false));
    DiskManagerOptions options;
    options.fault_injector = injector;
    options.direct_io = DirectIo::required;
    auto disk = open_ok(file.path(), options);

    // A lying device: the write reports success.
    ASSERT_FALSE(disk->write_page(page, new_contents.bytes()));
    EXPECT_FALSE(disk->crashed());
    PageBuffer after;
    ASSERT_FALSE(disk->read_page(page, after.bytes()));
    for (std::size_t sector = 0; sector < kSectorsPerPage; ++sector) {
        const PageBuffer& expected = (kMask >> sector) & 1u ? new_contents : old_contents;
        EXPECT_TRUE(same_sector(after.bytes(), expected.bytes(), sector)) << "sector " << sector;
    }

    // The rule is spent; the next write is whole.
    ASSERT_FALSE(disk->write_page(page, new_contents.bytes()));
    ASSERT_FALSE(disk->read_page(page, after.bytes()));
    EXPECT_TRUE(std::equal(after.bytes().begin(), after.bytes().end(), new_contents.bytes().begin()));
}

TEST(TornWrite, FailedWriteLeavesPageUntouched) {
    TempFile file;
    prepare(file.path(), 2);
    auto injector = std::make_shared<ScriptedFaultInjector>();
    injector->at_write(0, FaultDecision::fail());
    DiskManagerOptions options;
    options.fault_injector = injector;
    auto disk = open_ok(file.path(), options);

    EXPECT_EQ(disk->write_page(3, patterned_page(5).bytes()), StorageErrc::injected_io_error);
    EXPECT_FALSE(disk->crashed());
    EXPECT_EQ(disk->stats().failed_writes, 1u);
    EXPECT_EQ(disk->stats().page_writes, 0u);
    PageBuffer after;
    ASSERT_FALSE(disk->read_page(3, after.bytes()));
    EXPECT_TRUE(std::equal(after.bytes().begin(), after.bytes().end(), patterned_page(3).bytes().begin()));

    ASSERT_FALSE(disk->write_page(3, patterned_page(5).bytes()));  // retry succeeds
    ASSERT_FALSE(disk->read_page(3, after.bytes()));
    EXPECT_TRUE(std::equal(after.bytes().begin(), after.bytes().end(), patterned_page(5).bytes().begin()));
}

TEST(TornWrite, LostWriteWithCrash) {
    TempFile file;
    prepare(file.path(), 1);
    {
        auto injector = std::make_shared<ScriptedFaultInjector>();
        injector->at_write(0, FaultDecision::fail(/*crash_after=*/true));
        DiskManagerOptions options;
        options.fault_injector = injector;
        auto disk = open_ok(file.path(), options);
        EXPECT_EQ(disk->write_page(2, patterned_page(9).bytes()), StorageErrc::simulated_crash);
    }
    auto disk = open_ok(file.path());
    PageBuffer after;
    ASSERT_FALSE(disk->read_page(2, after.bytes()));
    EXPECT_TRUE(std::equal(after.bytes().begin(), after.bytes().end(), patterned_page(2).bytes().begin()));
}

TEST(TornWrite, CrashAfterCompleteWrite) {
    TempFile file;
    prepare(file.path(), 1);
    {
        auto injector = std::make_shared<ScriptedFaultInjector>();
        injector->at_write(0, FaultDecision::crash_after_write());
        DiskManagerOptions options;
        options.fault_injector = injector;
        auto disk = open_ok(file.path(), options);
        EXPECT_EQ(disk->write_page(2, patterned_page(9).bytes()), StorageErrc::simulated_crash);
    }
    auto disk = open_ok(file.path());
    PageBuffer after;
    ASSERT_FALSE(disk->read_page(2, after.bytes()));
    EXPECT_TRUE(std::equal(after.bytes().begin(), after.bytes().end(), patterned_page(9).bytes().begin()));
}

TEST(TornWrite, TornBitmapIsDetectedOnOpen) {
    TempFile file;
    prepare(file.path(), 1);
    {
        auto injector = std::make_shared<ScriptedFaultInjector>();
        injector->on_kind(WriteKind::bitmap, FaultDecision::torn_prefix(1));
        DiskManagerOptions options;
        options.fault_injector = injector;
        auto disk = open_ok(file.path(), options);
        PageId page = kInvalidPageId;
        ASSERT_FALSE(disk->allocate_page(page));
        EXPECT_EQ(disk->sync(), StorageErrc::simulated_crash);
    }
    std::error_code ec;
    EXPECT_EQ(DiskManager::open(file.path(), {}, ec), nullptr);
    EXPECT_EQ(ec, StorageErrc::metadata_corrupt);
}

TEST(TornWrite, TornHeaderIsDetectedOnOpen) {
    TempFile file;
    prepare(file.path(), 1);
    {
        auto injector = std::make_shared<ScriptedFaultInjector>();
        injector->on_kind(WriteKind::header, FaultDecision::torn_prefix(0));
        DiskManagerOptions options;
        options.fault_injector = injector;
        options.growth_pages = 1;
        auto disk = open_ok(file.path(), options);
        // Exhaust the free pages so the file must grow, which dirties the header.
        PageId page = kInvalidPageId;
        while (disk->free_pages() > 0) {
            ASSERT_FALSE(disk->allocate_page(page));
        }
        ASSERT_FALSE(disk->allocate_page(page));
        // Tearing with zero sectors keeps the old header, which is still valid…
        EXPECT_EQ(disk->sync(), StorageErrc::simulated_crash);
    }
    {
        // …so the file opens at its old size, and bits past that size are dropped.
        auto disk = open_ok(file.path());
        EXPECT_EQ(disk->page_count(), 2u + 64u);
        EXPECT_EQ(disk->allocated_pages(), 64u);
        ASSERT_FALSE(disk->close());
    }
    {
        auto injector = std::make_shared<ScriptedFaultInjector>();
        injector->on_kind(WriteKind::header, FaultDecision::torn(0x0001));  // only sector 0 lands
        DiskManagerOptions options;
        options.fault_injector = injector;
        auto disk = open_ok(file.path(), options);
        PageId page = kInvalidPageId;
        ASSERT_FALSE(disk->allocate_page(page));  // grows: page_count changes in sector 0
        EXPECT_EQ(disk->sync(), StorageErrc::simulated_crash);
    }
    std::error_code ec;
    EXPECT_EQ(DiskManager::open(file.path(), {}, ec), nullptr);
    EXPECT_EQ(ec, StorageErrc::metadata_corrupt);
}

TEST(TornWrite, CrashAtSyncForgetsUnsyncedAllocations) {
    TempFile file;
    prepare(file.path(), 2);
    {
        auto injector = std::make_shared<ScriptedFaultInjector>();
        injector->at_sync(1, SyncFault::crash);
        DiskManagerOptions options;
        options.fault_injector = injector;
        auto disk = open_ok(file.path(), options);
        PageId page = kInvalidPageId;
        ASSERT_FALSE(disk->allocate_page(page));
        EXPECT_EQ(page, 4u);
        ASSERT_FALSE(disk->sync());  // sync 0 persists page 4
        ASSERT_FALSE(disk->allocate_page(page));
        EXPECT_EQ(page, 5u);
        ASSERT_FALSE(disk->deallocate_page(2));
        EXPECT_EQ(disk->sync(), StorageErrc::simulated_crash);  // sync 1
        EXPECT_EQ(disk->stats().syncs, 1u);
    }
    auto disk = open_ok(file.path());
    EXPECT_TRUE(disk->is_allocated(4));
    EXPECT_FALSE(disk->is_allocated(5));  // never synced
    EXPECT_TRUE(disk->is_allocated(2));   // the free was never synced either
}

TEST(TornWrite, FailedSyncKeepsStateDirtyForRetry) {
    TempFile file;
    prepare(file.path(), 1);
    {
        auto injector = std::make_shared<ScriptedFaultInjector>();
        injector->at_sync(0, SyncFault::fail);
        injector->on_kind(WriteKind::bitmap, FaultDecision::fail());
        DiskManagerOptions options;
        options.fault_injector = injector;
        auto disk = open_ok(file.path(), options);
        PageId page = kInvalidPageId;
        ASSERT_FALSE(disk->allocate_page(page));
        EXPECT_EQ(disk->sync(), StorageErrc::injected_io_error);  // sync fault
        EXPECT_EQ(disk->sync(), StorageErrc::injected_io_error);  // bitmap write fault
        EXPECT_FALSE(disk->sync());
        EXPECT_EQ(disk->stats().metadata_writes, 1u);
    }
    auto disk = open_ok(file.path());
    EXPECT_EQ(disk->allocated_pages(), 2u);
}

TEST(TornWrite, InjectorSeesMetadataWritesInOrder) {
    TempFile file;
    auto injector = std::make_shared<ScriptedFaultInjector>();
    DiskManagerOptions options;
    options.fault_injector = injector;
    options.pages_per_group = 3;
    options.growth_pages = 5;
    auto disk = open_ok(file.path(), options);
    EXPECT_TRUE(injector->history().empty());  // formatting is not injected

    PageId page = kInvalidPageId;
    ASSERT_FALSE(disk->allocate_page(page));  // grows to 7 pages: bitmaps at 1 and 5
    ASSERT_FALSE(disk->write_page(page, patterned_page(1).bytes()));
    ASSERT_FALSE(disk->sync());
    const auto history = injector->history();
    ASSERT_EQ(history.size(), 4u);
    EXPECT_EQ(history[0].event, (WriteEvent{0, 2, WriteKind::data}));
    EXPECT_EQ(history[1].event, (WriteEvent{1, 1, WriteKind::bitmap}));
    EXPECT_EQ(history[2].event, (WriteEvent{2, 5, WriteKind::bitmap}));
    EXPECT_EQ(history[3].event, (WriteEvent{3, 0, WriteKind::header}));

    disk->set_fault_injector(injector);  // sequence numbers restart
    ASSERT_FALSE(disk->write_page(page, patterned_page(2).bytes()));
    EXPECT_EQ(injector->history().back().event, (WriteEvent{0, 2, WriteKind::data}));
}

/// Runs a fixed single-threaded workload under a seeded injector and returns the file bytes.
std::vector<std::byte> seeded_run(std::uint64_t seed, std::uint64_t& tears_out) {
    TempFile file;
    auto injector = std::make_shared<SeededFaultInjector>(SeededFaultInjector::Config{
        .seed = seed,
        .tear_per_million = 150'000,
        .fail_per_million = 50'000,
        .pattern = SeededFaultInjector::TearPattern::random,
        .crash_on_tear = false,
        .data_pages_only = true,
    });
    {
        DiskManagerOptions options;
        options.fault_injector = injector;
        options.pages_per_group = 40;
        options.growth_pages = 9;
        auto disk = open_ok(file.path(), options);
        std::vector<PageId> pages;
        for (std::uint64_t step = 0; step < 300; ++step) {
            if (step % 7 == 6 && !pages.empty()) {
                EXPECT_FALSE(disk->deallocate_page(pages[step % pages.size()]));
                pages.erase(pages.begin() + static_cast<std::ptrdiff_t>(step % pages.size()));
            }
            PageId page = kInvalidPageId;
            EXPECT_FALSE(disk->allocate_page(page));
            pages.push_back(page);
            const std::error_code ec = disk->write_page(page, patterned_page(seed ^ step).bytes());
            EXPECT_TRUE(!ec || ec == StorageErrc::injected_io_error) << ec.message();
            if (step % 50 == 49) {
                EXPECT_FALSE(disk->sync());
            }
        }
        EXPECT_FALSE(disk->close());
        tears_out = injector->tears();
        EXPECT_EQ(disk->stats().torn_writes, injector->tears());
        EXPECT_EQ(disk->stats().failed_writes, injector->failures());
    }
    return testing::read_file(file.path());
}

TEST(TornWrite, SeededRunsAreByteForByteReproducible) {
    std::uint64_t tears_a = 0;
    std::uint64_t tears_b = 0;
    std::uint64_t tears_c = 0;
    const auto a = seeded_run(0xDEC0DE, tears_a);
    const auto b = seeded_run(0xDEC0DE, tears_b);
    const auto c = seeded_run(0xDEC0DF, tears_c);
    ASSERT_FALSE(a.empty());
    EXPECT_GT(tears_a, 10u);
    EXPECT_EQ(tears_a, tears_b);
    EXPECT_TRUE(a == b) << "same seed produced different files";
    EXPECT_FALSE(a == c) << "different seeds produced identical files";
}

TEST(TornWrite, SeededCrashRecoveryInvariant) {
    // For many seeds: crash at a random torn write, reopen, and check that every page is
    // either the last fully-written version or a sector-wise mix of it with the torn write.
    for (std::uint64_t seed = 1; seed <= 12; ++seed) {
        TempFile file;
        prepare(file.path(), 8);
        std::vector<std::uint64_t> durable(10, 0);  // tag of the last intact version per page
        for (PageId p = 2; p < 10; ++p) {
            durable[p] = p;
        }
        PageId torn_page = kInvalidPageId;
        std::uint64_t torn_tag = 0;
        {
            auto injector = std::make_shared<SeededFaultInjector>(SeededFaultInjector::Config{
                .seed = seed, .tear_per_million = 100'000, .crash_on_tear = true});
            DiskManagerOptions options;
            options.fault_injector = injector;
            auto disk = open_ok(file.path(), options);
            for (std::uint64_t step = 0; step < 1000; ++step) {
                const PageId page = 2 + step % 8;
                const std::uint64_t tag = 1000 * seed + step;
                const std::error_code ec = disk->write_page(page, patterned_page(tag).bytes());
                if (ec == StorageErrc::simulated_crash) {
                    torn_page = page;
                    torn_tag = tag;
                    break;
                }
                ASSERT_FALSE(ec);
                durable[page] = tag;
            }
            ASSERT_NE(torn_page, kInvalidPageId) << "seed " << seed << " never tore";
        }
        auto disk = open_ok(file.path());
        PageBuffer read;
        for (PageId p = 2; p < 10; ++p) {
            ASSERT_FALSE(disk->read_page(p, read.bytes()));
            const PageBuffer old_version = patterned_page(durable[p]);
            if (p != torn_page) {
                EXPECT_TRUE(std::equal(read.bytes().begin(), read.bytes().end(), old_version.bytes().begin()));
                continue;
            }
            const PageBuffer new_version = patterned_page(torn_tag);
            bool seen_old = false;
            for (std::size_t s = 0; s < kSectorsPerPage; ++s) {
                const bool is_new = same_sector(read.bytes(), new_version.bytes(), s);
                const bool is_old = same_sector(read.bytes(), old_version.bytes(), s);
                EXPECT_TRUE(is_new || is_old) << "seed " << seed << " sector " << s;
                // Prefix pattern: once an old sector appears, no new sector follows.
                EXPECT_FALSE(seen_old && is_new && !is_old) << "seed " << seed << " sector " << s;
                seen_old = seen_old || (is_old && !is_new);
            }
        }
    }
}

TEST(TornWrite, SlottedPageChecksumCatchesTornPage) {
    TempFile file;
    PageId id = kInvalidPageId;
    {
        auto disk = open_ok(file.path());
        ASSERT_FALSE(disk->allocate_page(id));
        PageBuffer buffer;
        SlottedPage page = SlottedPage::format(buffer.bytes(), id);
        SlotId slot = 0;
        for (int i = 0; i < 40; ++i) {
            ASSERT_FALSE(page.insert(patterned_page(static_cast<std::uint64_t>(i)).bytes().first(150), slot));
        }
        page.set_lsn(100);
        page.seal();
        ASSERT_FALSE(disk->write_page(id, std::as_const(buffer).bytes()));
        ASSERT_FALSE(disk->close());
    }
    {
        // Version 2 is torn: only its first 4 sectors (header, directory, no tuple data) land.
        auto injector = std::make_shared<ScriptedFaultInjector>();
        injector->on_page(id, FaultDecision::torn_prefix(4));
        DiskManagerOptions options;
        options.fault_injector = injector;
        auto disk = open_ok(file.path(), options);
        PageBuffer buffer;
        ASSERT_FALSE(disk->read_page(id, buffer.bytes()));
        SlottedPage page(buffer.bytes());
        ASSERT_FALSE(page.validate());
        ASSERT_TRUE(page.checksum_ok());
        for (SlotId s = 0; s < 40; s += 2) {
            ASSERT_FALSE(page.erase(s));
        }
        SlotId slot = 0;
        ASSERT_FALSE(page.insert(patterned_page(999).bytes().first(2000), slot));  // compacts
        page.set_lsn(101);
        page.seal();
        EXPECT_EQ(disk->write_page(id, std::as_const(buffer).bytes()), StorageErrc::simulated_crash);
    }
    auto disk = open_ok(file.path());
    PageBuffer buffer;
    ASSERT_FALSE(disk->read_page(id, buffer.bytes()));
    const SlottedPage page(buffer.bytes());
    EXPECT_EQ(page.lsn(), 101u);  // the header sector is new…
    EXPECT_FALSE(page.checksum_ok());  // …but the page as a whole is not
}

}  // namespace
}  // namespace blackbox::storage
