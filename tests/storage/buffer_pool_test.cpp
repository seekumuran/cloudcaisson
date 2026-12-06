#include "blackbox/storage/buffer_pool.hpp"

#include "buffer_pool_test_support.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <optional>
#include <stdexcept>
#include <thread>
#include <vector>

namespace blackbox::storage {
namespace {

using testing::consistent;
using testing::stamp;

PageId create(BufferPoolManager& pool, std::uint64_t version) {
    PageId id = kInvalidPageId;
    WritePageGuard guard;
    EXPECT_FALSE(pool.new_page(id, guard));
    stamp(guard.mutable_data(), id, version);
    return id;
}

std::uint64_t version_of(BufferPoolManager& pool, PageId id) {
    ReadPageGuard guard;
    EXPECT_FALSE(pool.fetch_read(id, guard));
    std::uint64_t version = 0;
    EXPECT_TRUE(consistent(guard.data(), id, version)) << "page " << id;
    return version;
}

std::uint64_t stored_version(const MemoryPageStore& store, PageId id) {
    PageBuffer buffer;
    EXPECT_FALSE(store.peek(id, buffer.bytes()));
    std::uint64_t version = 0;
    EXPECT_TRUE(consistent(std::as_const(buffer).bytes(), id, version)) << "page " << id;
    return version;
}

TEST(BufferPool, NewPageThenFetch) {
    MemoryPageStore store;
    BufferPoolManager pool(store, 4);
    EXPECT_EQ(pool.free_frames(), 4u);

    PageId id = kInvalidPageId;
    {
        WritePageGuard guard;
        ASSERT_FALSE(pool.new_page(id, guard));
        EXPECT_EQ(id, 0u);
        EXPECT_TRUE(guard.valid());
        EXPECT_TRUE(std::all_of(guard.data().begin(), guard.data().end(), [](std::byte b) { return b == std::byte{0}; }));
        stamp(guard.mutable_data(), id, 7);
        EXPECT_EQ(pool.pin_count(id), std::optional<std::uint32_t>{1});
    }
    EXPECT_EQ(pool.pin_count(id), std::optional<std::uint32_t>{0});
    EXPECT_TRUE(pool.is_dirty(id));
    EXPECT_EQ(version_of(pool, id), 7u);
    EXPECT_EQ(pool.stats().hits, 1u);
    EXPECT_EQ(pool.stats().misses, 0u);
    EXPECT_EQ(store.reads(), 0u);
    EXPECT_EQ(pool.free_frames(), 3u);
}

TEST(BufferPool, EvictionWritesBackDirtyPagesAndRefetches) {
    MemoryPageStore store;
    BufferPoolManager pool(store, 3);
    std::vector<PageId> pages;
    for (std::uint64_t v = 0; v < 6; ++v) {
        pages.push_back(create(pool, 100 + v));
    }
    const BufferPoolStats stats = pool.stats();
    EXPECT_EQ(stats.evictions, 3u);
    EXPECT_EQ(stats.dirty_writebacks, 3u);
    for (std::size_t i = 0; i < 3; ++i) {
        EXPECT_FALSE(pool.pin_count(pages[i]).has_value()) << "page " << pages[i] << " should be evicted";
        EXPECT_EQ(stored_version(store, pages[i]), 100 + i);
    }
    for (std::size_t i = 0; i < 6; ++i) {
        EXPECT_EQ(version_of(pool, pages[i]), 100 + i);
    }
    EXPECT_EQ(pool.stats().misses, 6u);
}

TEST(BufferPool, CleanPagesAreNotWrittenOnEviction) {
    MemoryPageStore store;
    std::vector<PageId> pages;
    {
        BufferPoolManager pool(store, 8);
        for (std::uint64_t v = 0; v < 6; ++v) {
            pages.push_back(create(pool, v));
        }
    }  // destructor flushes
    const std::uint64_t writes = store.writes();
    EXPECT_EQ(writes, 6u);

    BufferPoolManager pool(store, 2);
    for (int round = 0; round < 3; ++round) {
        for (const PageId page : pages) {
            version_of(pool, page);
        }
    }
    EXPECT_EQ(store.writes(), writes);
    EXPECT_GT(pool.stats().evictions, 10u);
    EXPECT_EQ(pool.stats().dirty_writebacks, 0u);

    {
        // A write guard that never asks for mutable bytes does not dirty the page.
        WritePageGuard guard;
        ASSERT_FALSE(pool.fetch_write(pages[0], guard));
    }
    EXPECT_FALSE(pool.is_dirty(pages[0]));
}

TEST(BufferPool, AllFramesPinned) {
    MemoryPageStore store;
    BufferPoolManager pool(store, 2);
    const PageId a = create(pool, 1);
    const PageId b = create(pool, 2);
    const PageId c = create(pool, 3);  // evicts a

    ReadPageGuard ga;
    ReadPageGuard gb;
    ASSERT_FALSE(pool.fetch_read(b, ga));
    ASSERT_FALSE(pool.fetch_read(c, gb));
    ReadPageGuard gc;
    EXPECT_EQ(pool.fetch_read(a, gc), StorageErrc::no_free_frames);
    EXPECT_FALSE(gc.valid());

    PageId id = kInvalidPageId;
    WritePageGuard gw;
    EXPECT_EQ(pool.new_page(id, gw), StorageErrc::no_free_frames);
    EXPECT_FALSE(store.contains(3)) << "the store allocation must be rolled back";

    gb.drop();
    EXPECT_FALSE(pool.fetch_read(a, gc));
    EXPECT_EQ(pool.pin_count(c), std::nullopt);
}

TEST(BufferPool, PinCountsAndGuardMoves) {
    MemoryPageStore store;
    BufferPoolManager pool(store, 2);
    const PageId id = create(pool, 1);
    ReadPageGuard a;
    ReadPageGuard b;
    ASSERT_FALSE(pool.fetch_read(id, a));
    ASSERT_FALSE(pool.fetch_read(id, b));
    EXPECT_EQ(pool.pin_count(id), std::optional<std::uint32_t>{2});

    ReadPageGuard moved(std::move(a));
    EXPECT_FALSE(a.valid());  // NOLINT(bugprone-use-after-move): checking moved-from state
    EXPECT_EQ(moved.page_id(), id);
    EXPECT_EQ(pool.pin_count(id), std::optional<std::uint32_t>{2});
    b = std::move(moved);
    EXPECT_EQ(pool.pin_count(id), std::optional<std::uint32_t>{1});
    b.drop();
    b.drop();
    EXPECT_EQ(pool.pin_count(id), std::optional<std::uint32_t>{0});

    // Fetching into a guard that holds something releases it first.
    const PageId other = create(pool, 2);
    WritePageGuard w;
    ASSERT_FALSE(pool.fetch_write(id, w));
    ASSERT_FALSE(pool.fetch_write(other, w));
    EXPECT_EQ(pool.pin_count(id), std::optional<std::uint32_t>{0});
    EXPECT_EQ(pool.pin_count(other), std::optional<std::uint32_t>{1});
}

TEST(BufferPool, WriteLatchExcludesReaders) {
    MemoryPageStore store;
    BufferPoolManager pool(store, 4);
    const PageId id = create(pool, 1);

    ReadPageGuard reader;
    ASSERT_FALSE(pool.fetch_read(id, reader));
    std::atomic<bool> writer_in{false};
    std::thread writer([&] {
        WritePageGuard guard;
        ASSERT_FALSE(pool.fetch_write(id, guard));
        writer_in = true;
        stamp(guard.mutable_data(), id, 2);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    EXPECT_FALSE(writer_in) << "writer got in while a reader held the latch";
    std::uint64_t version = 0;
    EXPECT_TRUE(consistent(reader.data(), id, version));
    EXPECT_EQ(version, 1u);
    reader.drop();
    writer.join();
    EXPECT_TRUE(writer_in);
    EXPECT_EQ(version_of(pool, id), 2u);
}

TEST(BufferPool, DeletePage) {
    MemoryPageStore store;
    BufferPoolManager pool(store, 2);
    const PageId id = create(pool, 1);
    {
        ReadPageGuard guard;
        ASSERT_FALSE(pool.fetch_read(id, guard));
        EXPECT_EQ(pool.delete_page(id), StorageErrc::page_pinned);
    }
    EXPECT_EQ(pool.free_frames(), 1u);
    ASSERT_FALSE(pool.delete_page(id));
    EXPECT_EQ(pool.free_frames(), 2u);
    EXPECT_FALSE(store.contains(id));
    EXPECT_EQ(pool.pin_count(id), std::nullopt);
    EXPECT_EQ(pool.delete_page(id), StorageErrc::page_not_allocated);
    ReadPageGuard guard;
    EXPECT_EQ(pool.fetch_read(id, guard), StorageErrc::page_not_allocated);
    EXPECT_EQ(pool.free_frames(), 2u);  // the failed load gave its frame back
}

TEST(BufferPool, FlushPageAndFlushAll) {
    MemoryPageStore store;
    BufferPoolManager pool(store, 4);
    const PageId a = create(pool, 1);
    const PageId b = create(pool, 2);
    EXPECT_EQ(store.writes(), 0u);

    ASSERT_FALSE(pool.flush_page(a));
    EXPECT_EQ(store.writes(), 1u);
    EXPECT_FALSE(pool.is_dirty(a));
    EXPECT_TRUE(pool.is_dirty(b));
    ASSERT_FALSE(pool.flush_page(a));  // clean: no write
    EXPECT_EQ(store.writes(), 1u);
    ASSERT_FALSE(pool.flush_page(12345));  // not cached: nothing to do

    {
        WritePageGuard guard;
        ASSERT_FALSE(pool.fetch_write(a, guard));
        stamp(guard.mutable_data(), a, 3);
    }
    ASSERT_FALSE(pool.flush_all());
    EXPECT_EQ(store.writes(), 3u);
    EXPECT_EQ(store.syncs(), 1u);
    EXPECT_EQ(stored_version(store, a), 3u);
    EXPECT_EQ(stored_version(store, b), 2u);
    EXPECT_EQ(pool.stats().flushes, 3u);
}

TEST(BufferPool, ReadFailureLeavesPoolConsistent) {
    MemoryPageStore store;
    BufferPoolManager pool(store, 2);
    const PageId a = create(pool, 1);
    create(pool, 2);
    create(pool, 3);  // a is evicted
    ASSERT_EQ(pool.pin_count(a), std::nullopt);

    store.set_read_failure(a, true);
    const std::size_t free_before = pool.free_frames();
    ReadPageGuard guard;
    EXPECT_EQ(pool.fetch_read(a, guard), StorageErrc::injected_io_error);
    EXPECT_FALSE(guard.valid());
    EXPECT_EQ(pool.pin_count(a), std::nullopt);
    EXPECT_EQ(pool.free_frames(), free_before + 1) << "the victim frame is returned as free";

    store.set_read_failure(a, false);
    EXPECT_EQ(version_of(pool, a), 1u);
}

TEST(BufferPool, WriteBackFailureKeepsTheDirtyPage) {
    MemoryPageStore store;
    BufferPoolManager pool(store, 1);
    const PageId a = create(pool, 5);

    store.set_write_failure(true);
    PageId id = kInvalidPageId;
    WritePageGuard guard;
    EXPECT_EQ(pool.new_page(id, guard), StorageErrc::injected_io_error);
    EXPECT_TRUE(pool.is_dirty(a));
    EXPECT_EQ(version_of(pool, a), 5u);  // still cached
    EXPECT_EQ(pool.flush_all(), StorageErrc::injected_io_error);
    EXPECT_TRUE(pool.is_dirty(a));

    store.set_write_failure(false);
    ASSERT_FALSE(pool.new_page(id, guard));
    guard.drop();
    EXPECT_EQ(stored_version(store, a), 5u);
}

TEST(BufferPool, LruKKeepsHotPagesThroughAScan) {
    MemoryPageStore store;
    std::vector<PageId> pages;
    {
        BufferPoolManager setup(store, 64);
        for (std::uint64_t v = 0; v < 40; ++v) {
            pages.push_back(create(setup, v));
        }
    }
    BufferPoolManager pool(store, 4, /*lru_k=*/2);
    const PageId hot = pages[0];
    version_of(pool, hot);
    version_of(pool, hot);
    for (std::size_t i = 1; i < pages.size(); ++i) {
        version_of(pool, pages[i]);
    }
    EXPECT_TRUE(pool.pin_count(hot).has_value()) << "a sequential scan evicted the hot page";

    BufferPoolManager lru(store, 4, /*lru_k=*/1);  // plain LRU loses it
    version_of(lru, hot);
    version_of(lru, hot);
    for (std::size_t i = 1; i < pages.size(); ++i) {
        version_of(lru, pages[i]);
    }
    EXPECT_FALSE(lru.pin_count(hot).has_value());
}

TEST(BufferPool, RejectsBadConfiguration) {
    MemoryPageStore store;
    EXPECT_THROW(BufferPoolManager(store, 0), std::invalid_argument);
    EXPECT_THROW(BufferPoolManager(store, 4, 0), std::invalid_argument);
}

}  // namespace
}  // namespace blackbox::storage
