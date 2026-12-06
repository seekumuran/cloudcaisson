// Concurrent stress tests for BufferPoolManager. Every test runs on MemoryPageStore, so they
// build on every platform and are meant to run under ThreadSanitizer
// (cmake --preset tsan && ctest --preset tsan) as well as under ASan/UBSan.
//
// Pools are deliberately smaller than the working set, so eviction, dirty write-back,
// concurrent misses on the same page, and no_free_frames all happen under contention. The
// store yields inside every I/O to widen race windows.

#include "blackbox/storage/buffer_pool.hpp"

#include "buffer_pool_test_support.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <barrier>
#include <memory>
#include <random>
#include <thread>
#include <vector>

namespace blackbox::storage {
namespace {

using testing::consistent;
using testing::stamp;

constexpr int kThreads = 8;

MemoryPageStore::Options yielding() {
    MemoryPageStore::Options options;
    options.yield_on_io = true;
    return options;
}

/// Retries while every frame is pinned by other threads; any other error fails the test.
template <typename Guard, typename Fetch>
bool fetch_retrying(Fetch&& fetch, Guard& guard) {
    for (;;) {
        const std::error_code ec = fetch(guard);
        if (!ec) {
            return true;
        }
        if (ec != StorageErrc::no_free_frames) {
            ADD_FAILURE() << "fetch failed: " << ec.message();
            return false;
        }
        std::this_thread::yield();
    }
}

std::vector<PageId> create_pages(BufferPoolManager& pool, std::size_t count) {
    std::vector<PageId> pages;
    for (std::size_t i = 0; i < count; ++i) {
        PageId id = kInvalidPageId;
        WritePageGuard guard;
        EXPECT_FALSE(pool.new_page(id, guard));
        stamp(guard.mutable_data(), id, 0);
        pages.push_back(id);
    }
    return pages;
}

TEST(BufferPoolStress, MixedReadersAndWritersKeepPagesConsistent) {
    MemoryPageStore store(yielding());
    BufferPoolManager pool(store, 6);  // fewer frames than threads: no_free_frames happens
    const std::vector<PageId> pages = create_pages(pool, 40);
    std::vector<std::atomic<std::uint64_t>> writes(pages.size());

    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t] {
            std::mt19937_64 rng(static_cast<std::uint64_t>(t) + 1);
            for (int op = 0; op < 1500; ++op) {
                // Skewed: half the operations hit the first 6 pages.
                const std::size_t index = rng() % 2 == 0 ? rng() % 6 : rng() % pages.size();
                const PageId page = pages[index];
                if (rng() % 3 == 0) {
                    WritePageGuard guard;
                    if (!fetch_retrying([&](WritePageGuard& g) { return pool.fetch_write(page, g); }, guard)) {
                        return;
                    }
                    std::uint64_t version = 0;
                    if (!consistent(guard.data(), page, version)) {
                        ADD_FAILURE() << "torn page " << page << " under write latch";
                        return;
                    }
                    stamp(guard.mutable_data(), page, version + 1);
                    writes[index].fetch_add(1, std::memory_order_relaxed);
                } else {
                    ReadPageGuard guard;
                    if (!fetch_retrying([&](ReadPageGuard& g) { return pool.fetch_read(page, g); }, guard)) {
                        return;
                    }
                    std::uint64_t version = 0;
                    if (!consistent(guard.data(), page, version)) {
                        ADD_FAILURE() << "torn page " << page << " under read latch";
                        return;
                    }
                }
            }
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }

    for (std::size_t i = 0; i < pages.size(); ++i) {
        ReadPageGuard guard;
        ASSERT_FALSE(pool.fetch_read(pages[i], guard));
        std::uint64_t version = 0;
        ASSERT_TRUE(consistent(guard.data(), pages[i], version));
        EXPECT_EQ(version, writes[i].load()) << "lost update on page " << pages[i];
    }
    ASSERT_FALSE(pool.flush_all());
    for (std::size_t i = 0; i < pages.size(); ++i) {
        PageBuffer buffer;
        ASSERT_FALSE(store.peek(pages[i], buffer.bytes()));
        std::uint64_t version = 0;
        ASSERT_TRUE(consistent(std::as_const(buffer).bytes(), pages[i], version));
        EXPECT_EQ(version, writes[i].load());
    }
    const BufferPoolStats stats = pool.stats();
    EXPECT_GT(stats.evictions, 100u);
    EXPECT_GT(stats.dirty_writebacks, 10u);
}

TEST(BufferPoolStress, HotPageIncrementsAreNotLost) {
    MemoryPageStore store(yielding());
    BufferPoolManager pool(store, 4);
    const std::vector<PageId> pages = create_pages(pool, 12);
    constexpr int kIncrements = 400;

    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t] {
            for (int i = 0; i < kIncrements; ++i) {
                {
                    WritePageGuard guard;
                    if (!fetch_retrying([&](WritePageGuard& g) { return pool.fetch_write(pages[0], g); }, guard)) {
                        return;
                    }
                    std::uint64_t version = 0;
                    ASSERT_TRUE(consistent(guard.data(), pages[0], version));
                    stamp(guard.mutable_data(), pages[0], version + 1);
                }
                // Churn other pages so the hot page competes for frames.
                ReadPageGuard churn;
                const PageId other = pages[1 + static_cast<std::size_t>(t + i) % (pages.size() - 1)];
                if (!fetch_retrying([&](ReadPageGuard& g) { return pool.fetch_read(other, g); }, churn)) {
                    return;
                }
            }
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }
    ReadPageGuard guard;
    ASSERT_FALSE(pool.fetch_read(pages[0], guard));
    std::uint64_t version = 0;
    ASSERT_TRUE(consistent(guard.data(), pages[0], version));
    EXPECT_EQ(version, static_cast<std::uint64_t>(kThreads * kIncrements));
}

TEST(BufferPoolStress, ReadersShareTheLatch) {
    MemoryPageStore store;
    BufferPoolManager pool(store, 2);
    const PageId page = create_pages(pool, 1).front();
    // Every reader holds its guard across the barrier. With an exclusive latch the second
    // reader could never reach it and the test would hang.
    std::barrier sync(kThreads);
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&] {
            for (int round = 0; round < 50; ++round) {
                ReadPageGuard guard;
                ASSERT_FALSE(pool.fetch_read(page, guard));
                sync.arrive_and_wait();
                std::uint64_t version = 0;
                EXPECT_TRUE(consistent(guard.data(), page, version));
                sync.arrive_and_wait();
            }
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }
    EXPECT_EQ(pool.pin_count(page), std::optional<std::uint32_t>{0});
}

TEST(BufferPoolStress, ConcurrentMissesOnTheSamePageLoadItOnce) {
    for (int round = 0; round < 30; ++round) {
        MemoryPageStore store(yielding());
        std::vector<PageId> pages;
        {
            BufferPoolManager setup(store, 4);
            pages = create_pages(setup, 4);
        }
        const std::uint64_t reads_before = store.reads();
        BufferPoolManager pool(store, 4);
        std::barrier start(kThreads);
        std::vector<std::thread> threads;
        for (int t = 0; t < kThreads; ++t) {
            threads.emplace_back([&, t] {
                start.arrive_and_wait();
                ReadPageGuard guard;
                ASSERT_FALSE(pool.fetch_read(pages[static_cast<std::size_t>(t) % 2], guard));
                std::uint64_t version = 0;
                EXPECT_TRUE(consistent(guard.data(), guard.page_id(), version));
            });
        }
        for (auto& thread : threads) {
            thread.join();
        }
        EXPECT_EQ(store.reads() - reads_before, 2u) << "a page was loaded into two frames";
        EXPECT_EQ(pool.free_frames(), 2u);
    }
}

TEST(BufferPoolStress, FailedLoadReachesEveryWaiter) {
    for (int round = 0; round < 30; ++round) {
        MemoryPageStore store(yielding());
        PageId page = kInvalidPageId;
        {
            BufferPoolManager setup(store, 1);
            page = create_pages(setup, 1).front();
        }
        store.set_read_failure(page, true);
        // One frame per thread: frames orphaned by a failed load stay pinned until their
        // waiters wake, so a smaller pool could answer late arrivals with no_free_frames.
        BufferPoolManager pool(store, kThreads);
        std::barrier start(kThreads);
        std::atomic<int> failures{0};
        std::vector<std::thread> threads;
        for (int t = 0; t < kThreads; ++t) {
            threads.emplace_back([&] {
                start.arrive_and_wait();
                WritePageGuard guard;
                const std::error_code ec = pool.fetch_write(page, guard);
                EXPECT_EQ(ec, StorageErrc::injected_io_error);
                EXPECT_FALSE(guard.valid());
                failures.fetch_add(ec ? 1 : 0);
            });
        }
        for (auto& thread : threads) {
            thread.join();
        }
        EXPECT_EQ(failures.load(), kThreads);
        EXPECT_EQ(pool.free_frames(), static_cast<std::size_t>(kThreads)) << "a frame leaked after a failed load";
        EXPECT_EQ(pool.pin_count(page), std::nullopt);
        store.set_read_failure(page, false);
        ReadPageGuard guard;
        ASSERT_FALSE(pool.fetch_read(page, guard));
    }
}

TEST(BufferPoolStress, CreateDeleteAndFetchConcurrently) {
    MemoryPageStore store(yielding());
    BufferPoolManager pool(store, 10);
    const std::vector<PageId> shared = create_pages(pool, 8);

    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t] {
            std::mt19937_64 rng(static_cast<std::uint64_t>(t) * 31 + 7);
            std::vector<std::pair<PageId, std::uint64_t>> mine;
            for (int op = 0; op < 400; ++op) {
                const std::uint64_t choice = rng() % 4;
                if (choice == 0 || mine.empty()) {
                    PageId id = kInvalidPageId;
                    WritePageGuard guard;
                    if (!fetch_retrying([&](WritePageGuard& g) { return pool.new_page(id, g); }, guard)) {
                        return;
                    }
                    const std::uint64_t tag = (static_cast<std::uint64_t>(t) << 32) | static_cast<std::uint64_t>(op);
                    stamp(guard.mutable_data(), id, tag);
                    mine.emplace_back(id, tag);
                } else if (choice == 1) {
                    const std::size_t victim = rng() % mine.size();
                    for (;;) {  // a flusher may hold a transient pin
                        const std::error_code ec = pool.delete_page(mine[victim].first);
                        if (ec != StorageErrc::page_pinned) {
                            ASSERT_FALSE(ec) << ec.message();
                            break;
                        }
                        std::this_thread::yield();
                    }
                    mine.erase(mine.begin() + static_cast<std::ptrdiff_t>(victim));
                } else if (choice == 2) {
                    const auto& [id, tag] = mine[rng() % mine.size()];
                    ReadPageGuard guard;
                    if (!fetch_retrying([&](ReadPageGuard& g) { return pool.fetch_read(id, g); }, guard)) {
                        return;
                    }
                    std::uint64_t version = 0;
                    ASSERT_TRUE(consistent(guard.data(), id, version)) << "page " << id;
                    ASSERT_EQ(version, tag) << "page " << id << " holds another owner's data";
                } else {
                    const PageId id = shared[rng() % shared.size()];
                    ReadPageGuard guard;
                    if (!fetch_retrying([&](ReadPageGuard& g) { return pool.fetch_read(id, g); }, guard)) {
                        return;
                    }
                    std::uint64_t version = 0;
                    ASSERT_TRUE(consistent(guard.data(), id, version));
                }
                if (op % 50 == 0) {
                    ASSERT_FALSE(pool.flush_all());
                }
            }
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }
}

TEST(BufferPoolStress, FlushRacingWritersLosesNothing) {
    MemoryPageStore store(yielding());
    BufferPoolManager pool(store, 12);
    const std::vector<PageId> pages = create_pages(pool, 16);
    std::vector<std::atomic<std::uint64_t>> writes(pages.size());
    std::atomic<bool> done{false};

    std::thread flusher([&] {
        while (!done.load()) {
            const std::error_code ec = pool.flush_all();
            ASSERT_FALSE(ec) << ec.message();
            for (const PageId page : pages) {
                ASSERT_FALSE(pool.flush_page(page));
            }
        }
    });
    std::vector<std::thread> writers;
    for (int t = 0; t < kThreads - 1; ++t) {
        writers.emplace_back([&, t] {
            std::mt19937_64 rng(static_cast<std::uint64_t>(t) + 100);
            for (int op = 0; op < 800; ++op) {
                const std::size_t index = rng() % pages.size();
                WritePageGuard guard;
                if (!fetch_retrying([&](WritePageGuard& g) { return pool.fetch_write(pages[index], g); }, guard)) {
                    return;
                }
                std::uint64_t version = 0;
                ASSERT_TRUE(consistent(guard.data(), pages[index], version));
                stamp(guard.mutable_data(), pages[index], version + 1);
                writes[index].fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    for (auto& writer : writers) {
        writer.join();
    }
    done = true;
    flusher.join();

    ASSERT_FALSE(pool.flush_all());
    for (std::size_t i = 0; i < pages.size(); ++i) {
        EXPECT_FALSE(pool.is_dirty(pages[i]));
        PageBuffer buffer;
        ASSERT_FALSE(store.peek(pages[i], buffer.bytes()));
        std::uint64_t version = 0;
        ASSERT_TRUE(consistent(std::as_const(buffer).bytes(), pages[i], version));
        EXPECT_EQ(version, writes[i].load()) << "the store missed an update to page " << pages[i];
    }
    EXPECT_GT(pool.stats().flushes, pages.size());
}

}  // namespace
}  // namespace blackbox::storage
