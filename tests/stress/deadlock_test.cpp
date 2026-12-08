// Deadlock and livelock hunting. Each test drives one engine's most lock-order-sensitive
// paths from many threads at once, under a Watchdog that aborts with a progress report if
// the phase stops making progress. A watchdog firing means a deadlock (threads waiting on
// each other) or a livelock (retries that never succeed). Under the tsan preset, TSan's
// lock-order checker (detect_deadlocks=1) also reports potential inversions that never
// actually deadlocked during the run.
//
//   * B+ tree: inserts, erases, finds and range scans on ONE shared key space. Splits and
//     merges latch top-down, merges also latch a left sibling, and scans walk left to right.
//   * WAL transactions: page latch → transaction table → log append, while the buffer pool's
//     eviction write barrier (pool mutex → log flush) and checkpoints (transaction table →
//     pool mutex) cut across, with a pool barely bigger than the thread count.
//   * LSM: writers forced into write stalls, explicit flush() and wait_for_compactions()
//     callers, and readers and scanners, all on one background thread.
//   * MVCC: transactions that write overlapping hot keys in random order and retry until
//     they commit, next to serializable scanners.

#include "blackbox/storage/b_plus_tree.hpp"
#include "blackbox/storage/buffer_pool.hpp"
#include "blackbox/storage/log_manager.hpp"
#include "blackbox/storage/lsm/lsm_tree.hpp"
#include "blackbox/storage/mvcc.hpp"
#include "blackbox/storage/page_store.hpp"
#include "blackbox/storage/recovery.hpp"
#include "blackbox/storage/slotted_page.hpp"
#include "blackbox/storage/transaction_manager.hpp"

#include "stress_support.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <iterator>
#include <map>
#include <random>

namespace blackbox::stress {
namespace {

using namespace blackbox::storage;

TEST(Deadlock, BPlusTreeSharedKeySpaceWithScans) {
    MemoryPageStore store(MemoryPageStore::Options{true});
    BufferPoolManager pool(store, 512);
    BPlusTreeOptions options;
    options.leaf_max = 4;
    options.internal_max = 3;
    PageId meta = kInvalidPageId;
    ASSERT_FALSE(BPlusTree::create(pool, options, meta));
    std::unique_ptr<BPlusTree> tree;
    ASSERT_FALSE(BPlusTree::open(pool, meta, tree));

    std::atomic<std::uint64_t> operations{0};  // every attempt, so duplicate inserts count as progress
    std::atomic<std::uint64_t> inserted{0};
    std::atomic<std::uint64_t> erased{0};
    std::atomic<std::uint64_t> scans{0};
    std::atomic<std::uint64_t> finds{0};
    std::atomic<bool> writers_done{false};
    {
        const Watchdog watchdog("B+ tree shared key space", {{"operations", &operations}, {"inserted", &inserted}, {"erased", &erased}, {"scans", &scans}, {"finds", &finds}});
        std::vector<std::thread> readers;
        for (int r = 0; r < 4; ++r) {
            readers.emplace_back([&, r] {
                std::mt19937_64 rng(static_cast<std::uint64_t>(r) + 100);
                while (!writers_done.load()) {
                    if (rng() % 2 == 0) {
                        const std::uint64_t from = rng() % 2000;
                        std::uint64_t previous = 0;
                        bool first = true;
                        ASSERT_FALSE(tree->scan(encode_key_u64(from), encode_key_u64(from + 300),
                                                [&](std::span<const std::byte> key, std::uint64_t) {
                                                    const std::uint64_t k = decode_key_u64(key);
                                                    EXPECT_TRUE(first || k > previous);
                                                    previous = k;
                                                    first = false;
                                                    return true;
                                                }));
                        scans.fetch_add(1);
                    } else {
                        std::uint64_t value = 0;
                        const std::error_code ec = tree->find(encode_key_u64(rng() % 2000), value);
                        ASSERT_TRUE(!ec || ec == StorageErrc::key_not_found) << ec.message();
                        finds.fetch_add(1);
                    }
                }
            });
        }
        run_threads(6, [&](int t) {
            std::mt19937_64 rng(static_cast<std::uint64_t>(t) + 1);
            for (int n = 0; n < 2500 * scale(); ++n) {
                const auto key = encode_key_u64(rng() % 2000);  // all writers share every key
                if (rng() % 2 == 0) {
                    const std::error_code ec = tree->insert(key, 1);
                    ASSERT_TRUE(!ec || ec == StorageErrc::duplicate_key) << ec.message();
                    inserted.fetch_add(ec ? 0 : 1);
                } else {
                    const std::error_code ec = tree->erase(key);
                    ASSERT_TRUE(!ec || ec == StorageErrc::key_not_found) << ec.message();
                    erased.fetch_add(ec ? 0 : 1);
                }
                operations.fetch_add(1);
            }
        });
        writers_done = true;
        for (auto& reader : readers) {
            reader.join();
        }
    }
    BPlusTreeStats stats;
    ASSERT_FALSE(tree->validate(stats));
    EXPECT_EQ(stats.entries, inserted.load() - erased.load()) << "every successful insert/erase counted once";
    EXPECT_GT(tree->pessimistic_passes(), 500u);
}

TEST(Deadlock, WalTransactionsWithEvictionsCheckpointsAndFlushes) {
    constexpr int kThreads = 6;
    MemoryPageStore store(MemoryPageStore::Options{true});
    MemoryLogStorage log_storage;
    std::error_code ec;
    LogManagerOptions log_options;
    log_options.buffer_size = 1024;  // appends flush often, sometimes from under page latches
    auto log = LogManager::open(log_storage, log_options, ec);
    ASSERT_FALSE(ec);
    BufferPoolManager pool(store, kThreads + 2);  // every miss evicts, through the WAL barrier
    RecoveryReport startup;
    ASSERT_FALSE(recover(*log, pool, startup));
    TransactionManager txns(*log, pool, store, startup.next_txn_id);
    std::vector<std::vector<PageId>> pages(kThreads);
    for (auto& mine : pages) {
        for (int p = 0; p < 3; ++p) {
            PageId id = kInvalidPageId;
            ASSERT_FALSE(txns.create_page(id));
            mine.push_back(id);
        }
    }
    std::vector<std::map<PageId, std::map<SlotId, std::string>>> committed(kThreads);
    std::atomic<std::uint64_t> commits{0};
    std::atomic<std::uint64_t> aborts{0};
    std::atomic<std::uint64_t> maintenance{0};
    std::atomic<bool> done{false};
    {
        const Watchdog watchdog("WAL transactions", {{"commits", &commits}, {"aborts", &aborts}, {"maintenance", &maintenance}});
        std::thread maintainer([&] {
            for (int i = 0; !done.load(); ++i) {
                if (i % 2 == 0) {
                    ASSERT_FALSE(txns.checkpoint());
                } else {
                    const std::error_code flushed = pool.flush_all();
                    ASSERT_TRUE(!flushed || flushed == StorageErrc::no_free_frames) << flushed.message();
                }
                maintenance.fetch_add(1);
            }
        });
        run_threads(kThreads, [&](int t) {
            std::mt19937_64 rng(static_cast<std::uint64_t>(t) + 7);
            auto& mine = committed[static_cast<std::size_t>(t)];
            for (int n = 0; n < 150 * scale(); ++n) {
                auto working = mine;
                TxnId txn = 0;
                ASSERT_FALSE(txns.begin(txn));
                for (int op = 0; op < 4; ++op) {
                    const PageId page = pages[static_cast<std::size_t>(t)][rng() % 3];
                    auto& tuples = working[page];
                    if (tuples.empty() || rng() % 2 == 0) {
                        const std::string value = std::to_string(t) + ":" + std::to_string(n) + std::string(rng() % 60, '.');
                        SlotId slot = 0;
                        const std::error_code insert = txns.insert(txn, page, bytes(value), slot);
                        if (insert == StorageErrc::out_of_space) {
                            continue;
                        }
                        ASSERT_FALSE(insert) << insert.message();
                        tuples[slot] = value;
                    } else {
                        auto it = tuples.begin();
                        std::advance(it, static_cast<std::ptrdiff_t>(rng() % tuples.size()));
                        ASSERT_FALSE(txns.erase(txn, page, it->first));
                        tuples.erase(it);
                    }
                }
                if (rng() % 4 == 0) {
                    ASSERT_FALSE(txns.abort(txn));
                    aborts.fetch_add(1);
                } else {
                    ASSERT_FALSE(txns.commit(txn));
                    mine = std::move(working);
                    commits.fetch_add(1);
                }
            }
        });
        done = true;
        maintainer.join();
    }
    for (int t = 0; t < kThreads; ++t) {
        for (const PageId page : pages[static_cast<std::size_t>(t)]) {
            ReadPageGuard guard;
            ASSERT_FALSE(pool.fetch_read(page, guard));
            PageBuffer copy;
            std::memcpy(copy.data(), guard.data().data(), kPageSize);
            const SlottedPage view(copy.bytes());
            std::map<SlotId, std::string> actual;
            for (SlotId s = 0; s < view.slot_count(); ++s) {
                std::span<const std::byte> payload;
                if (!view.read(s, payload)) {
                    actual.emplace(s, text(payload));
                }
            }
            EXPECT_EQ(actual, committed[static_cast<std::size_t>(t)][page]) << "thread " << t << " page " << page;
        }
    }
    EXPECT_GT(pool.stats().dirty_writebacks, 100u) << "the pool should have been stealing constantly";
}

TEST(Deadlock, LsmWriteStallsFlushesAndCompactionsWithReaders) {
    using namespace blackbox::storage::lsm;
    MemoryFileSystem fs;
    LsmOptions options;
    options.memtable_bytes = 4 * 1024;  // a flush every few dozen writes
    options.block_size = 512;
    options.l0_compaction_trigger = 2;
    options.l0_stop_writes = 3;  // writers stall almost constantly
    options.level1_bytes = 24 * 1024;
    options.level_multiplier = 3;
    options.target_file_bytes = 8 * 1024;
    options.max_levels = 5;
    std::unique_ptr<LsmTree> db;
    ASSERT_FALSE(LsmTree::open(fs, options, db));
    constexpr int kWriters = 4;
    std::vector<std::map<std::string, std::string>> models(kWriters);
    std::atomic<std::uint64_t> writes{0};
    std::atomic<std::uint64_t> reads{0};
    std::atomic<std::uint64_t> flushes{0};
    std::atomic<bool> done{false};
    {
        const Watchdog watchdog("LSM write stalls", {{"writes", &writes}, {"reads", &reads}, {"flushes", &flushes}});
        std::vector<std::thread> others;
        others.emplace_back([&] {
            for (int i = 0; !done.load(); ++i) {
                ASSERT_FALSE(i % 2 == 0 ? db->flush() : db->wait_for_compactions());
                flushes.fetch_add(1);
            }
        });
        for (int r = 0; r < 2; ++r) {
            others.emplace_back([&, r] {
                std::mt19937_64 rng(static_cast<std::uint64_t>(r) + 50);
                while (!done.load()) {
                    std::vector<std::byte> value;
                    const std::error_code ec =
                        db->get(bytes("w" + std::to_string(rng() % kWriters) + ":" + std::to_string(rng() % 500)), value);
                    ASSERT_TRUE(!ec || ec == StorageErrc::key_not_found);
                    ASSERT_FALSE(db->scan(bytes("w"), bytes("w~"), [&](auto, auto) { return rng() % 50 != 0; }));
                    reads.fetch_add(1);
                }
            });
        }
        run_threads(kWriters, [&](int w) {
            std::mt19937_64 rng(static_cast<std::uint64_t>(w) + 9);
            auto& model = models[static_cast<std::size_t>(w)];
            for (int n = 0; n < 1500 * scale(); ++n) {
                const std::string key = "w" + std::to_string(w) + ":" + std::to_string(rng() % 500);
                if (rng() % 5 == 0) {
                    ASSERT_FALSE(db->erase(bytes(key)));
                    model.erase(key);
                } else {
                    const std::string value = std::to_string(n) + std::string(rng() % 50, '#');
                    ASSERT_FALSE(db->put(bytes(key), bytes(value)));
                    model[key] = value;
                }
                writes.fetch_add(1);
            }
        });
        done = true;
        for (auto& thread : others) {
            thread.join();
        }
    }
    const LsmStats stats = db->stats();
    EXPECT_GT(stats.write_stalls, 0u) << "the configuration should force stalls";
    EXPECT_GT(stats.compactions, 5u);
    std::map<std::string, std::string> expected;
    for (const auto& model : models) {
        expected.insert(model.begin(), model.end());
    }
    std::map<std::string, std::string> actual;
    ASSERT_FALSE(db->scan(bytes("w"), bytes("w~"), [&](auto k, auto v) {
        actual.emplace(text(k), text(v));
        return true;
    }));
    EXPECT_EQ(actual, expected);
}

TEST(Deadlock, MvccHotKeysCommitEventuallyWithoutLivelock) {
    MvccOptions options;
    options.gc_interval = std::chrono::milliseconds(1);
    std::unique_ptr<MvccStore> store;
    ASSERT_FALSE(MvccStore::open(options, store));
    {
        auto seed = store->begin();
        for (const char* key : {"a", "b", "c"}) {
            ASSERT_FALSE(seed->put(bytes(key), bytes("0")));
        }
        ASSERT_FALSE(seed->commit());
    }
    constexpr int kThreads = 8;
    const int per_thread = 100 * scale();
    std::atomic<std::uint64_t> commits{0};
    std::atomic<std::uint64_t> retries{0};
    std::atomic<std::uint64_t> scans{0};
    std::atomic<bool> done{false};
    {
        const Watchdog watchdog("MVCC hot keys", {{"commits", &commits}, {"retries", &retries}, {"scans", &scans}});
        std::thread scanner([&] {
            while (!done.load()) {
                auto txn = store->begin(IsolationLevel::serializable);
                int sum = 0;
                ASSERT_FALSE(txn->scan(bytes("a"), bytes("c"), [&](auto, auto v) {
                    sum += std::stoi(text(v));
                    return true;
                }));
                ASSERT_FALSE(txn->commit());  // read-only: never aborts
                scans.fetch_add(1);
            }
        });
        run_threads(kThreads, [&](int t) {
            std::mt19937_64 rng(static_cast<std::uint64_t>(t) + 3);
            for (int n = 0; n < per_thread; ++n) {
                for (;;) {
                    // Increment two of the three hot keys, in a random order each time.
                    std::vector<std::string> keys = {"a", "b", "c"};
                    std::shuffle(keys.begin(), keys.end(), rng);
                    keys.pop_back();
                    auto txn = store->begin();
                    std::error_code ec;
                    for (const std::string& key : keys) {
                        std::vector<std::byte> value;
                        if (!ec) {
                            ec = txn->get(bytes(key), value);
                        }
                        if (!ec) {
                            ec = txn->put(bytes(key), bytes(std::to_string(std::stoi(text(value)) + 1)));
                        }
                    }
                    if (!ec) {
                        ec = txn->commit();
                    }
                    if (!ec) {
                        commits.fetch_add(1);
                        break;
                    }
                    ASSERT_EQ(ec, StorageErrc::write_conflict);
                    retries.fetch_add(1);
                }
            }
        });
        done = true;
        scanner.join();
    }
    auto check = store->begin();
    int total = 0;
    ASSERT_FALSE(check->scan(bytes("a"), bytes("c"), [&](auto, auto v) {
        total += std::stoi(text(v));
        return true;
    }));
    EXPECT_EQ(total, 2 * kThreads * per_thread) << "each commit added exactly 2";
    EXPECT_GT(retries.load(), 0u);
}

}  // namespace
}  // namespace blackbox::stress
