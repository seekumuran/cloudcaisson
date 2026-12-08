#include "blackbox/storage/disk_manager.hpp"

#include "storage_test_support.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstring>
#include <iterator>
#include <map>
#include <random>
#include <set>
#include <thread>
#include <vector>

namespace blackbox::storage {
namespace {

using testing::patterned_page;
using testing::TempFile;

std::unique_ptr<DiskManager> open_ok(const std::filesystem::path& path, const DiskManagerOptions& options = {}) {
    std::error_code ec;
    auto manager = DiskManager::open(path, options, ec);
    EXPECT_FALSE(ec) << ec.message();
    EXPECT_NE(manager, nullptr);
    return manager;
}

std::error_code open_error(const std::filesystem::path& path, const DiskManagerOptions& options = {}) {
    std::error_code ec;
    auto manager = DiskManager::open(path, options, ec);
    EXPECT_EQ(manager == nullptr, static_cast<bool>(ec));
    return ec;
}

PageId allocate(DiskManager& disk) {
    PageId page = kInvalidPageId;
    const std::error_code ec = disk.allocate_page(page);
    EXPECT_FALSE(ec) << ec.message();
    return page;
}

bool equal(ConstPageSpan a, ConstPageSpan b) { return std::equal(a.begin(), a.end(), b.begin()); }

TEST(DiskManager, CreatesAnEmptyFile) {
    TempFile file;
    auto disk = open_ok(file.path());
    EXPECT_EQ(disk->page_count(), 2u);
    EXPECT_EQ(disk->allocated_pages(), 0u);
    EXPECT_EQ(disk->free_pages(), 0u);
    EXPECT_TRUE(disk->is_metadata_page(0));
    EXPECT_TRUE(disk->is_metadata_page(1));
    EXPECT_FALSE(disk->is_metadata_page(2));
    EXPECT_FALSE(disk->close());
    EXPECT_EQ(std::filesystem::file_size(file.path()), 2 * kPageSize);

    const auto bytes = testing::read_file(file.path());
    EXPECT_EQ(std::memcmp(bytes.data(), "BBXDISK", 8), 0);
}

TEST(DiskManager, DirectIoOnLocalVolume) {
    TempFile file;
    DiskManagerOptions options;
    options.direct_io = DirectIo::required;
    auto disk = open_ok(file.path(), options);
    EXPECT_TRUE(disk->direct_io_active());

    TempFile buffered;
    options.direct_io = DirectIo::disabled;
    EXPECT_FALSE(open_ok(buffered.path(), options)->direct_io_active());
}

TEST(DiskManager, AllocatesSequentiallyAndRoundTrips) {
    TempFile file;
    DiskManagerOptions options;
    options.growth_pages = 4;
    auto disk = open_ok(file.path(), options);

    std::vector<PageId> pages;
    for (int i = 0; i < 10; ++i) {
        pages.push_back(allocate(*disk));
    }
    EXPECT_EQ(pages, (std::vector<PageId>{2, 3, 4, 5, 6, 7, 8, 9, 10, 11}));
    EXPECT_EQ(disk->page_count(), 2u + 12u);  // three growth steps of 4
    EXPECT_EQ(disk->stats().file_extensions, 3u);
    EXPECT_EQ(disk->free_pages(), 2u);

    for (const PageId page : pages) {
        ASSERT_FALSE(disk->write_page(page, patterned_page(page).bytes()));
    }
    PageBuffer read;
    for (const PageId page : pages) {
        ASSERT_FALSE(disk->read_page(page, read.bytes()));
        EXPECT_TRUE(equal(read.bytes(), patterned_page(page).bytes())) << page;
    }
    EXPECT_EQ(disk->stats().page_writes, 10u);
    EXPECT_EQ(disk->stats().page_reads, 10u);
}

TEST(DiskManager, PersistsDataAndAllocationAcrossReopen) {
    TempFile file;
    {
        auto disk = open_ok(file.path());
        for (int i = 0; i < 5; ++i) {
            const PageId page = allocate(*disk);
            ASSERT_FALSE(disk->write_page(page, patterned_page(page).bytes()));
        }
        ASSERT_FALSE(disk->deallocate_page(4));
        ASSERT_FALSE(disk->close());
        EXPECT_EQ(disk->sync(), StorageErrc::closed);
        EXPECT_FALSE(disk->close());  // idempotent
    }
    DiskManagerOptions options;
    options.create_if_missing = false;
    auto disk = open_ok(file.path(), options);
    EXPECT_EQ(disk->allocated_pages(), 4u);
    EXPECT_FALSE(disk->is_allocated(4));
    PageBuffer read;
    for (const PageId page : {PageId{2}, PageId{3}, PageId{5}, PageId{6}}) {
        EXPECT_TRUE(disk->is_allocated(page));
        ASSERT_FALSE(disk->read_page(page, read.bytes()));
        EXPECT_TRUE(equal(read.bytes(), patterned_page(page).bytes()));
    }
    EXPECT_EQ(allocate(*disk), 4u);  // lowest free page is reused
}

TEST(DiskManager, DestructorSyncs) {
    TempFile file;
    {
        auto disk = open_ok(file.path());
        allocate(*disk);
        allocate(*disk);
    }
    auto disk = open_ok(file.path());
    EXPECT_EQ(disk->allocated_pages(), 2u);
}

TEST(DiskManager, RejectsInvalidPageOperations) {
    TempFile file;
    auto disk = open_ok(file.path());
    const PageId page = allocate(*disk);
    PageBuffer buffer;

    EXPECT_EQ(disk->read_page(0, buffer.bytes()), StorageErrc::reserved_page);
    EXPECT_EQ(disk->write_page(1, buffer.bytes()), StorageErrc::reserved_page);
    EXPECT_EQ(disk->deallocate_page(0), StorageErrc::reserved_page);
    EXPECT_EQ(disk->read_page(page + 1, buffer.bytes()), StorageErrc::page_not_allocated);
    EXPECT_EQ(disk->read_page(disk->page_count(), buffer.bytes()), StorageErrc::page_out_of_range);
    EXPECT_EQ(disk->write_page(kInvalidPageId, buffer.bytes()), StorageErrc::page_out_of_range);
    EXPECT_FALSE(disk->is_allocated(kInvalidPageId));
    EXPECT_FALSE(disk->is_allocated(0));

    ASSERT_FALSE(disk->deallocate_page(page));
    EXPECT_EQ(disk->deallocate_page(page), StorageErrc::page_not_allocated);
    EXPECT_EQ(disk->write_page(page, buffer.bytes()), StorageErrc::page_not_allocated);
}

TEST(DiskManager, OpenOptions) {
    TempFile file;
    DiskManagerOptions options;
    options.create_if_missing = false;
    EXPECT_EQ(open_error(file.path(), options), StorageErrc::not_found);
    EXPECT_FALSE(std::filesystem::exists(file.path()));

    options.create_if_missing = true;
    options.error_if_exists = true;
    open_ok(file.path(), options);
    EXPECT_EQ(open_error(file.path(), options), StorageErrc::already_exists);
    options.create_if_missing = false;
    EXPECT_EQ(open_error(file.path(), options), StorageErrc::already_exists);

    DiskManagerOptions bad;
    bad.growth_pages = 0;
    EXPECT_EQ(open_error(file.path(), bad), StorageErrc::invalid_argument);
    bad = {};
    bad.pages_per_group = kMaxPagesPerGroup + 1;
    EXPECT_EQ(open_error(file.path(), bad), StorageErrc::invalid_argument);
}

TEST(DiskManager, FileIsExclusivelyLocked) {
    TempFile file;
    auto first = open_ok(file.path());
    EXPECT_EQ(open_error(file.path()), StorageErrc::file_locked);
    ASSERT_FALSE(first->close());
    open_ok(file.path());
}

TEST(DiskManager, EmptyExistingFileIsFormatted) {
    TempFile file;
    { std::ofstream create(file.path()); }
    ASSERT_EQ(std::filesystem::file_size(file.path()), 0u);
    DiskManagerOptions options;
    options.create_if_missing = false;
    EXPECT_EQ(open_error(file.path(), options), StorageErrc::not_a_database);
    options.create_if_missing = true;
    EXPECT_EQ(open_ok(file.path(), options)->page_count(), 2u);
}

TEST(DiskManager, DetectsForeignAndCorruptFiles) {
    TempFile file;
    {
        std::ofstream out(file.path(), std::ios::binary);
        const std::string text(3 * kPageSize, 'x');
        out << text;
    }
    EXPECT_EQ(open_error(file.path()), StorageErrc::not_a_database);
    std::filesystem::remove(file.path());

    {
        auto disk = open_ok(file.path());
        allocate(*disk);
    }
    testing::poke_byte(file.path(), 100, std::byte{0x5A});  // header body
    EXPECT_EQ(open_error(file.path()), StorageErrc::metadata_corrupt);
    testing::poke_byte(file.path(), 100, std::byte{0});
    open_ok(file.path());

    testing::poke_byte(file.path(), kPageSize + 3000, std::byte{0x01});  // bitmap body
    EXPECT_EQ(open_error(file.path()), StorageErrc::metadata_corrupt);
    testing::poke_byte(file.path(), kPageSize + 3000, std::byte{0});
    open_ok(file.path());

    std::filesystem::resize_file(file.path(), 3 * kPageSize);
    EXPECT_EQ(open_error(file.path()), StorageErrc::file_truncated);
    std::filesystem::resize_file(file.path(), kPageSize / 2);
    EXPECT_EQ(open_error(file.path()), StorageErrc::not_a_database);
}

TEST(DiskManager, UnalignedBuffersAreBounced) {
    TempFile file;
    DiskManagerOptions options;
    options.direct_io = DirectIo::required;
    auto disk = open_ok(file.path(), options);
    const PageId page = allocate(*disk);

    std::vector<std::byte> raw(kPageSize + 1);
    const PageBuffer pattern = patterned_page(9);
    std::memcpy(raw.data() + 1, pattern.data(), kPageSize);
    ASSERT_FALSE(disk->write_page(page, ConstPageSpan(raw.data() + 1, kPageSize)));
    std::fill(raw.begin(), raw.end(), std::byte{0});
    ASSERT_FALSE(disk->read_page(page, PageSpan(raw.data() + 1, kPageSize)));
    EXPECT_EQ(std::memcmp(raw.data() + 1, pattern.data(), kPageSize), 0);
    EXPECT_EQ(disk->stats().bounced_ios, 2u);
}

TEST(DiskManager, SpansMultipleBitmapGroups) {
    TempFile file;
    DiskManagerOptions options;
    options.pages_per_group = 10;  // group g: bitmap at 1 + 11 g, data at 2 + 11 g .. 11 + 11 g
    options.growth_pages = 7;
    std::vector<PageId> pages;
    {
        auto disk = open_ok(file.path(), options);
        EXPECT_EQ(disk->pages_per_group(), 10u);
        for (int i = 0; i < 35; ++i) {
            pages.push_back(allocate(*disk));
        }
        for (const PageId page : pages) {
            EXPECT_FALSE(disk->is_metadata_page(page)) << page;
            ASSERT_FALSE(disk->write_page(page, patterned_page(page).bytes()));
        }
        EXPECT_TRUE(disk->is_metadata_page(12));
        EXPECT_TRUE(disk->is_metadata_page(23));
        EXPECT_EQ(pages.front(), 2u);
        EXPECT_EQ(pages[10], 13u);  // first data page of group 1
        EXPECT_EQ(pages[20], 24u);
        ASSERT_FALSE(disk->deallocate_page(15));
        ASSERT_FALSE(disk->deallocate_page(26));
    }
    options.pages_per_group = 500;  // ignored for an existing file
    auto disk = open_ok(file.path(), options);
    EXPECT_EQ(disk->pages_per_group(), 10u);
    EXPECT_EQ(disk->allocated_pages(), 33u);
    PageBuffer read;
    for (const PageId page : pages) {
        if (page == 15 || page == 26) {
            EXPECT_FALSE(disk->is_allocated(page));
            continue;
        }
        ASSERT_FALSE(disk->read_page(page, read.bytes())) << page;
        EXPECT_TRUE(equal(read.bytes(), patterned_page(page).bytes())) << page;
    }
    EXPECT_EQ(allocate(*disk), 15u);
    EXPECT_EQ(allocate(*disk), 26u);
}

TEST(DiskManager, GrowthOfOnePageSkipsBitmapPages) {
    TempFile file;
    DiskManagerOptions options;
    options.pages_per_group = 2;  // stride 3: bitmaps at 1, 4, 7, …
    options.growth_pages = 1;
    auto disk = open_ok(file.path(), options);
    std::vector<PageId> pages;
    for (int i = 0; i < 6; ++i) {
        pages.push_back(allocate(*disk));
    }
    EXPECT_EQ(pages, (std::vector<PageId>{2, 3, 5, 6, 8, 9}));
    EXPECT_EQ(disk->page_count(), 10u);
}

TEST(DiskManager, RandomisedAllocationMatchesModel) {
    TempFile file;
    DiskManagerOptions options;
    options.pages_per_group = 70;  // groups straddle 64-bit words
    options.growth_pages = 13;
    std::mt19937_64 rng(1234);
    std::set<PageId> model;
    std::map<PageId, std::uint64_t> contents;

    for (int round = 0; round < 5; ++round) {
        auto disk = open_ok(file.path(), options);
        ASSERT_EQ(disk->allocated_pages(), model.size());
        PageBuffer read;
        for (const auto& [page, tag] : contents) {
            ASSERT_FALSE(disk->read_page(page, read.bytes()));
            ASSERT_TRUE(equal(read.bytes(), patterned_page(tag).bytes())) << page;
        }
        for (int op = 0; op < 400; ++op) {
            if (model.empty() || rng() % 3 != 0) {
                const PageId page = allocate(*disk);
                const PageId expected_lowest = [&] {
                    for (PageId p = 2;; ++p) {
                        if (!disk->is_metadata_page(p) && !model.contains(p)) {
                            return p;
                        }
                    }
                }();
                ASSERT_EQ(page, expected_lowest);
                model.insert(page);
                const std::uint64_t tag = rng();
                ASSERT_FALSE(disk->write_page(page, patterned_page(tag).bytes()));
                contents[page] = tag;
            } else {
                auto it = model.begin();
                std::advance(it, static_cast<std::ptrdiff_t>(rng() % model.size()));
                ASSERT_FALSE(disk->deallocate_page(*it));
                contents.erase(*it);
                model.erase(it);
            }
        }
        EXPECT_EQ(disk->allocated_pages(), model.size());
        std::uint64_t metadata = 0;
        for (PageId p = 0; p < disk->page_count(); ++p) {
            metadata += disk->is_metadata_page(p) ? 1u : 0u;
        }
        EXPECT_EQ(disk->allocated_pages() + disk->free_pages() + metadata, disk->page_count());
        ASSERT_FALSE(disk->close());
    }
}

TEST(DiskManager, ConcurrentAllocationAndIo) {
    TempFile file;
    DiskManagerOptions options;
    options.pages_per_group = 100;
    options.growth_pages = 16;
    auto disk = open_ok(file.path(), options);

    constexpr int kThreads = 4;
    constexpr int kPerThread = 60;
    std::vector<std::vector<PageId>> owned(kThreads);
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t] {
            PageBuffer read;
            for (int i = 0; i < kPerThread; ++i) {
                PageId page = kInvalidPageId;
                if (disk->allocate_page(page)) {
                    ADD_FAILURE() << "allocate failed";
                    return;
                }
                owned[static_cast<std::size_t>(t)].push_back(page);
                if (disk->write_page(page, patterned_page(page).bytes()) || disk->read_page(page, read.bytes()) ||
                    !equal(read.bytes(), patterned_page(page).bytes())) {
                    ADD_FAILURE() << "I/O mismatch on page " << page;
                    return;
                }
                if (i % 5 == 4) {
                    const PageId victim = owned[static_cast<std::size_t>(t)].front();
                    owned[static_cast<std::size_t>(t)].erase(owned[static_cast<std::size_t>(t)].begin());
                    if (disk->deallocate_page(victim)) {
                        ADD_FAILURE() << "deallocate failed";
                        return;
                    }
                }
                if (i % 20 == 0 && disk->sync()) {
                    ADD_FAILURE() << "sync failed";
                    return;
                }
            }
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }
    std::set<PageId> all;
    for (const auto& pages : owned) {
        for (const PageId page : pages) {
            EXPECT_TRUE(all.insert(page).second) << "page handed out twice: " << page;
            EXPECT_TRUE(disk->is_allocated(page));
        }
    }
    EXPECT_EQ(disk->allocated_pages(), all.size());
}

}  // namespace
}  // namespace blackbox::storage
