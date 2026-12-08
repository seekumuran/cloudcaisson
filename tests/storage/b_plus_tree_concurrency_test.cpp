// Concurrent B+ tree tests. Tiny fanouts (3-5 entries per node) make nearly every insert or
// erase restructure the tree, and pools smaller than the tree keep eviction going. Portable
// (MemoryPageStore), so they also run under ThreadSanitizer with the tsan preset.

#include "blackbox/storage/b_plus_tree.hpp"

#include "blackbox/storage/page_store.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <random>
#include <set>
#include <thread>
#include <vector>

namespace blackbox::storage {
namespace {

constexpr int kThreads = 8;

std::array<std::byte, 8> k(std::uint64_t v) { return encode_key_u64(v); }

std::unique_ptr<BPlusTree> make_tree(BufferPoolManager& pool, std::uint16_t leaf, std::uint16_t internal) {
    BPlusTreeOptions options;
    options.leaf_max = leaf;
    options.internal_max = internal;
    PageId meta = kInvalidPageId;
    EXPECT_FALSE(BPlusTree::create(pool, options, meta));
    std::unique_ptr<BPlusTree> tree;
    EXPECT_FALSE(BPlusTree::open(pool, meta, tree));
    return tree;
}

MemoryPageStore::Options yielding() {
    MemoryPageStore::Options options;
    options.yield_on_io = true;
    return options;
}

TEST(BPlusTreeConcurrency, ParallelInsertsOfInterleavedKeys) {
    MemoryPageStore store(yielding());
    BufferPoolManager pool(store, 200);  // the tree grows to ~1500 pages
    auto tree = make_tree(pool, 4, 4);
    constexpr std::uint64_t kPerThread = 600;
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t] {
            for (std::uint64_t i = 0; i < kPerThread; ++i) {
                const std::uint64_t key = i * kThreads + static_cast<std::uint64_t>(t);  // neighbours collide
                ASSERT_FALSE(tree->insert(k(key), key + 1)) << key;
            }
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }
    BPlusTreeStats stats;
    ASSERT_FALSE(tree->validate(stats));
    EXPECT_EQ(stats.entries, kPerThread * kThreads);
    for (std::uint64_t key = 0; key < kPerThread * kThreads; ++key) {
        std::uint64_t value = 0;
        ASSERT_FALSE(tree->find(k(key), value)) << key;
        EXPECT_EQ(value, key + 1);
    }
    EXPECT_GT(pool.stats().evictions, 0u);
}

TEST(BPlusTreeConcurrency, InsertEraseFindWithPerThreadModels) {
    MemoryPageStore store(yielding());
    BufferPoolManager pool(store, 400);  // 8 threads x (2 x height + 2) pins in the worst case
    auto tree = make_tree(pool, 3, 3);
    std::vector<std::set<std::uint64_t>> models(kThreads);
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t] {
            std::mt19937_64 rng(static_cast<std::uint64_t>(t) * 977 + 1);
            auto& mine = models[static_cast<std::size_t>(t)];
            for (int op = 0; op < 3000; ++op) {
                // Thread t owns keys congruent to t mod kThreads, spread over one shared range.
                const std::uint64_t key = (rng() % 400) * kThreads + static_cast<std::uint64_t>(t);
                const std::uint64_t roll = rng() % 10;
                if (roll < 5) {
                    const std::error_code ec = tree->insert(k(key), key);
                    ASSERT_EQ(ec == StorageErrc::duplicate_key, mine.contains(key)) << ec.message();
                    ASSERT_TRUE(!ec || ec == StorageErrc::duplicate_key) << ec.message();
                    mine.insert(key);
                } else if (roll < 9) {
                    const std::error_code ec = tree->erase(k(key));
                    ASSERT_EQ(!ec, mine.erase(key) == 1) << ec.message();
                } else {
                    std::uint64_t value = 0;
                    const std::error_code ec = tree->find(k(key), value);
                    ASSERT_EQ(!ec, mine.contains(key));
                }
            }
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }
    BPlusTreeStats stats;
    ASSERT_FALSE(tree->validate(stats));
    std::set<std::uint64_t> expected;
    for (const auto& model : models) {
        expected.insert(model.begin(), model.end());
    }
    EXPECT_EQ(stats.entries, expected.size());
    std::set<std::uint64_t> actual;
    BPlusTreeIterator it;
    ASSERT_FALSE(tree->begin(it));
    while (it.valid()) {
        actual.insert(decode_key_u64(it.key()));
        ASSERT_FALSE(it.next());
    }
    EXPECT_EQ(actual, expected);
    EXPECT_GT(tree->pessimistic_passes(), 1000u) << "the test should force many splits and merges";
}

TEST(BPlusTreeConcurrency, ScansSeeEveryStableKeyInOrderDuringSplitsAndMerges) {
    MemoryPageStore store(yielding());
    BufferPoolManager pool(store, 256);
    auto tree = make_tree(pool, 4, 3);
    constexpr std::uint64_t kRange = 3000;
    // Even keys are stable: inserted up front, never touched again. Writers churn odd keys,
    // which splits and merges the very leaves the scanners are walking.
    for (std::uint64_t key = 0; key < kRange; key += 2) {
        ASSERT_FALSE(tree->insert(k(key), key));
    }
    std::atomic<bool> done{false};
    std::atomic<int> scans{0};

    std::vector<std::thread> writers;
    for (int t = 0; t < 4; ++t) {
        writers.emplace_back([&, t] {
            std::mt19937_64 rng(static_cast<std::uint64_t>(t) + 50);
            for (int op = 0; op < 4000; ++op) {
                const std::uint64_t key = ((rng() % (kRange / 2)) * 2 + 1);
                const std::error_code ec = rng() % 2 == 0 ? tree->insert(k(key), key) : tree->erase(k(key));
                ASSERT_TRUE(!ec || ec == StorageErrc::duplicate_key || ec == StorageErrc::key_not_found)
                    << ec.message();
            }
        });
    }
    std::vector<std::thread> scanners;
    for (int s = 0; s < 4; ++s) {
        scanners.emplace_back([&, s] {
            std::mt19937_64 rng(static_cast<std::uint64_t>(s) + 900);
            while (!done.load()) {
                const std::uint64_t from = rng() % kRange;
                const std::uint64_t to = from + rng() % 800;
                std::uint64_t expect_even = from % 2 == 0 ? from : from + 1;
                std::uint64_t previous = 0;
                bool first = true;
                ASSERT_FALSE(tree->scan(k(from), k(to), [&](std::span<const std::byte> key, std::uint64_t value) {
                    const std::uint64_t v = decode_key_u64(key);
                    EXPECT_EQ(value, v);
                    EXPECT_TRUE(first || v > previous) << "scan went backwards or repeated: " << previous << " -> " << v;
                    if (v % 2 == 0) {
                        EXPECT_EQ(v, expect_even) << "scan skipped the stable key " << expect_even;
                        expect_even = v + 2;
                    }
                    previous = v;
                    first = false;
                    return true;
                }));
                const std::uint64_t last_even = std::min(to, kRange - 1) - (std::min(to, kRange - 1) % 2);
                if (expect_even <= last_even) {
                    ADD_FAILURE() << "scan [" << from << ", " << to << "] stopped before stable key " << expect_even;
                }
                scans.fetch_add(1);
            }
        });
    }
    for (auto& writer : writers) {
        writer.join();
    }
    done = true;
    for (auto& scanner : scanners) {
        scanner.join();
    }
    BPlusTreeStats stats;
    ASSERT_FALSE(tree->validate(stats));
    EXPECT_GT(scans.load(), 20);
    for (std::uint64_t key = 0; key < kRange; key += 2) {
        std::uint64_t value = 0;
        ASSERT_FALSE(tree->find(k(key), value)) << key;
    }
}

TEST(BPlusTreeConcurrency, PointReadersNeverMissStableKeysDuringRootChanges) {
    MemoryPageStore store(yielding());
    BufferPoolManager pool(store, 128);
    auto tree = make_tree(pool, 3, 3);
    // A few stable keys; writers repeatedly grow the tree to several levels and shrink it
    // back, so the root splits and collapses over and over under the readers.
    const std::vector<std::uint64_t> stable = {1'000'000, 2'000'000, 3'000'000};
    for (const std::uint64_t key : stable) {
        ASSERT_FALSE(tree->insert(k(key), key));
    }
    std::atomic<bool> done{false};
    std::vector<std::thread> writers;
    for (int t = 0; t < 3; ++t) {
        writers.emplace_back([&, t] {
            for (int round = 0; round < 6; ++round) {
                for (std::uint64_t i = 0; i < 150; ++i) {
                    ASSERT_FALSE(tree->insert(k(i * 3 + static_cast<std::uint64_t>(t) + 1), i));
                }
                for (std::uint64_t i = 0; i < 150; ++i) {
                    ASSERT_FALSE(tree->erase(k(i * 3 + static_cast<std::uint64_t>(t) + 1)));
                }
            }
        });
    }
    std::atomic<std::uint64_t> lookups{0};
    std::vector<std::thread> readers;
    for (int r = 0; r < 4; ++r) {
        readers.emplace_back([&] {
            while (!done.load()) {
                for (const std::uint64_t key : stable) {
                    std::uint64_t value = 0;
                    ASSERT_FALSE(tree->find(k(key), value)) << "stable key " << key << " vanished";
                    ASSERT_EQ(value, key);
                    lookups.fetch_add(1);
                }
            }
        });
    }
    for (auto& writer : writers) {
        writer.join();
    }
    done = true;
    for (auto& reader : readers) {
        reader.join();
    }
    BPlusTreeStats stats;
    ASSERT_FALSE(tree->validate(stats));
    EXPECT_EQ(stats.entries, stable.size());
    EXPECT_GT(lookups.load(), 100u);
}

}  // namespace
}  // namespace blackbox::storage
