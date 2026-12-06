// Crash recovery under concurrency: while worker threads commit as fast as they can, the test
// repeatedly freezes a point-in-time crash image of the stores. That is what a process killed
// at that instant would leave behind. Each image is then recovered and checked:
//
//   durability: everything acknowledged before the image was taken is present;
//   atomicity:  every transaction is either wholly present or wholly absent;
//   prefix:     the recovered state is the committed state after some prefix of the commits,
//               no later than the image (nothing "from the future", nothing torn).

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
#include <map>
#include <shared_mutex>
#include <optional>
#include <random>

namespace blackbox::stress {
namespace {

using namespace blackbox::storage;

constexpr int kImages = 12;

/// Blocks until `counter` reaches the next of kImages evenly spaced marks (of `total`), or
/// the run ends. Returns false when the run is over. Spreads crash images across the
/// workload instead of bunching them at the start.
bool wait_for_mark(const std::atomic<std::uint64_t>& counter, std::uint64_t total, int taken,
                   const std::atomic<bool>& done) {
    if (taken >= kImages) {
        return false;
    }
    const std::uint64_t mark = total * static_cast<std::uint64_t>(taken + 1) / (kImages + 1);
    while (counter.load() < mark) {
        if (done.load()) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
    return !done.load();
}

// ----------------------------------------------------------------------------------------------
// ARIES heap (TransactionManager + BufferPoolManager + LogManager)
// ----------------------------------------------------------------------------------------------

/// One gate in front of both the page store and the log. Every write holds it shared, and a
/// crash image holds it exclusively while copying both. That gives a single instant across
/// both devices, which is what a crash produces. (Copying pages and then the log a moment
/// later would be lenient: flushes in between would hide a page that was written before its
/// log records, i.e. a WAL-rule violation.)
class IoGate {
public:
    std::shared_mutex mutex;
};

class GatedPageStore final : public PageStore {
public:
    GatedPageStore(MemoryPageStore& inner, IoGate& gate) : inner_(inner), gate_(gate) {}
    std::error_code allocate_page(PageId& out) override {
        const std::shared_lock lock(gate_.mutex);
        return inner_.allocate_page(out);
    }
    std::error_code deallocate_page(PageId page) override {
        const std::shared_lock lock(gate_.mutex);
        return inner_.deallocate_page(page);
    }
    std::error_code read_page(PageId page, PageSpan out) override { return inner_.read_page(page, out); }
    std::error_code write_page(PageId page, ConstPageSpan data) override {
        const std::shared_lock lock(gate_.mutex);
        return inner_.write_page(page, data);
    }
    std::error_code sync() override { return inner_.sync(); }

private:
    MemoryPageStore& inner_;
    IoGate& gate_;
};

class GatedLogStorage final : public LogStorage {
public:
    GatedLogStorage(MemoryLogStorage& inner, IoGate& gate) : inner_(inner), gate_(gate) {}
    std::error_code read_at(std::uint64_t offset, std::span<std::byte> out, std::size_t& read) override {
        return inner_.read_at(offset, out, read);
    }
    std::error_code write_at(std::uint64_t offset, std::span<const std::byte> data) override {
        const std::shared_lock lock(gate_.mutex);
        return inner_.write_at(offset, data);
    }
    std::error_code size(std::uint64_t& out) override { return inner_.size(out); }
    std::error_code truncate(std::uint64_t size) override {
        const std::shared_lock lock(gate_.mutex);
        return inner_.truncate(size);
    }
    std::error_code sync() override { return inner_.sync(); }

private:
    MemoryLogStorage& inner_;
    IoGate& gate_;
};

using Tuples = std::map<SlotId, std::string>;
using PageState = std::map<PageId, Tuples>;

Tuples read_page(BufferPoolManager& pool, PageId page) {
    ReadPageGuard guard;
    EXPECT_FALSE(pool.fetch_read(page, guard));
    PageBuffer copy;
    std::memcpy(copy.data(), guard.data().data(), kPageSize);
    const SlottedPage view(copy.bytes());
    EXPECT_FALSE(view.validate());
    Tuples out;
    for (SlotId s = 0; s < view.slot_count(); ++s) {
        std::span<const std::byte> payload;
        if (!view.read(s, payload)) {
            out.emplace(s, text(payload));
        }
    }
    return out;
}

TEST(CrashRecovery, AriesImagesTakenDuringConcurrentTransactions) {
    constexpr int kThreads = 4;
    MemoryPageStore raw_store;
    MemoryLogStorage raw_log;
    IoGate gate;
    GatedPageStore store(raw_store, gate);
    GatedLogStorage log_storage(raw_log, gate);
    std::error_code ec;
    LogManagerOptions log_options;
    log_options.buffer_size = 64 * 1024;  // records stay buffered until someone commits
    auto log = LogManager::open(log_storage, log_options, ec);
    ASSERT_FALSE(ec);
    // Tight: each thread's dirty, uncommitted pages are stolen by the others' misses, often
    // while their log records are still in the buffer. That is the moment the WAL write
    // barrier exists for, and the moment a crash image must be able to catch.
    BufferPoolManager pool(store, 6);
    RecoveryReport startup;
    ASSERT_FALSE(recover(*log, pool, startup));
    TransactionManager txns(*log, pool, store, startup.next_txn_id);

    // Each thread owns two pages; slot 0 of its first page is a progress tuple whose value is
    // the thread's commit count, updated inside every transaction.
    std::vector<std::vector<PageId>> pages(kThreads);
    std::vector<SlotId> progress_slot(kThreads);
    for (int t = 0; t < kThreads; ++t) {
        for (int p = 0; p < 2; ++p) {
            PageId id = kInvalidPageId;
            ASSERT_FALSE(txns.create_page(id));
            pages[static_cast<std::size_t>(t)].push_back(id);
        }
        TxnId txn = 0;
        ASSERT_FALSE(txns.begin(txn));
        ASSERT_FALSE(txns.insert(txn, pages[static_cast<std::size_t>(t)][0], bytes("progress:0"),
                                 progress_slot[static_cast<std::size_t>(t)]));
        ASSERT_FALSE(txns.commit(txn));
    }
    // history[t][c] = the thread's pages after c commits.
    std::vector<std::vector<PageState>> history(kThreads);
    std::vector<std::atomic<std::uint64_t>> acked(kThreads);
    for (int t = 0; t < kThreads; ++t) {
        PageState initial;
        initial[pages[static_cast<std::size_t>(t)][0]] = {{progress_slot[static_cast<std::size_t>(t)], "progress:0"}};
        initial[pages[static_cast<std::size_t>(t)][1]] = {};
        history[static_cast<std::size_t>(t)].push_back(initial);
    }

    struct Image {
        std::unique_ptr<MemoryPageStore> pages;
        std::unique_ptr<MemoryLogStorage> log = std::make_unique<MemoryLogStorage>();
        std::vector<std::uint64_t> acked_before;
        std::vector<std::uint64_t> acked_after;
    };
    std::vector<Image> images;
    std::atomic<bool> done{false};
    std::atomic<int> images_taken{0};
    std::atomic<std::uint64_t> commits{0};
    std::atomic<std::uint64_t> aborts{0};
    std::atomic<std::uint64_t> checkpoints{0};
    {
        const Watchdog watchdog("ARIES concurrent transactions", {{"commits", &commits}, {"aborts", &aborts}, {"checkpoints", &checkpoints}});
        std::thread checkpointer([&] {
            while (!done.load()) {
                ASSERT_FALSE(txns.checkpoint());
                checkpoints.fetch_add(1);
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
        });
        std::thread imager([&] {
            const std::uint64_t total = static_cast<std::uint64_t>(kThreads) * 120 * static_cast<std::uint64_t>(scale());
            while (wait_for_mark(commits, total * 4 / 5, static_cast<int>(images.size()), done)) {
                Image image;
                for (int t = 0; t < kThreads; ++t) {
                    image.acked_before.push_back(acked[static_cast<std::size_t>(t)].load());
                }
                {
                    const std::unique_lock instant(gate.mutex);  // no page or log write in flight
                    image.pages = raw_store.clone();
                    ASSERT_FALSE(image.log->write_at(0, raw_log.contents()));
                }
                for (int t = 0; t < kThreads; ++t) {
                    image.acked_after.push_back(acked[static_cast<std::size_t>(t)].load());
                }
                images.push_back(std::move(image));
                images_taken.fetch_add(1);
            }
        });
        run_threads(kThreads, [&](int t) {
            std::mt19937_64 rng(static_cast<std::uint64_t>(t) + 5);
            const auto& mine = pages[static_cast<std::size_t>(t)];
            auto& my_history = history[static_cast<std::size_t>(t)];
            for (int n = 0; n < 120 * scale() || images_taken.load() < kImages; ++n) {
                PageState state = my_history.back();
                TxnId txn = 0;
                ASSERT_FALSE(txns.begin(txn));
                for (int op = 0; op < 6; ++op) {
                    if (rng() % 3 == 0) {
                        std::this_thread::sleep_for(std::chrono::microseconds(50));  // stay uncommitted a while
                    }
                    const PageId page = mine[rng() % 2];
                    Tuples& tuples = state[page];
                    std::vector<SlotId> data_slots;
                    for (const auto& [slot, value] : tuples) {
                        if (!(page == mine[0] && slot == progress_slot[static_cast<std::size_t>(t)])) {
                            data_slots.push_back(slot);
                        }
                    }
                    if (data_slots.empty() || rng() % 2 == 0) {
                        const std::string value = "t" + std::to_string(t) + "n" + std::to_string(n) + std::string(rng() % 80, 'x');
                        SlotId slot = 0;
                        const std::error_code insert = txns.insert(txn, page, bytes(value), slot);
                        if (insert == StorageErrc::out_of_space) {
                            continue;
                        }
                        ASSERT_FALSE(insert);
                        tuples[slot] = value;
                    } else {
                        const SlotId slot = data_slots[rng() % data_slots.size()];
                        ASSERT_FALSE(txns.erase(txn, page, slot));
                        tuples.erase(slot);
                    }
                }
                if (rng() % 5 == 0) {
                    ASSERT_FALSE(txns.abort(txn));
                    aborts.fetch_add(1);
                    continue;
                }
                const std::string progress = "progress:" + std::to_string(my_history.size());
                ASSERT_FALSE(txns.update(txn, mine[0], progress_slot[static_cast<std::size_t>(t)], bytes(progress)));
                state[mine[0]][progress_slot[static_cast<std::size_t>(t)]] = progress;
                ASSERT_FALSE(txns.commit(txn));
                my_history.push_back(state);
                acked[static_cast<std::size_t>(t)].store(my_history.size() - 1);
                commits.fetch_add(1);
            }
        });
        done = true;
        checkpointer.join();
        imager.join();
    }
    ASSERT_EQ(images.size(), static_cast<std::size_t>(kImages));

    for (std::size_t i = 0; i < images.size(); ++i) {
        Image& image = images[i];
        auto image_log = LogManager::open(*image.log, {}, ec);
        ASSERT_FALSE(ec) << "image " << i;
        BufferPoolManager image_pool(*image.pages, 32);
        RecoveryReport report;
        ASSERT_FALSE(recover(*image_log, image_pool, report)) << "image " << i;
        for (int t = 0; t < kThreads; ++t) {
            const auto& mine = pages[static_cast<std::size_t>(t)];
            const Tuples first = read_page(image_pool, mine[0]);
            const auto progress = first.find(progress_slot[static_cast<std::size_t>(t)]);
            ASSERT_NE(progress, first.end()) << "image " << i << " thread " << t;
            const std::uint64_t c = std::stoull(progress->second.substr(9));
            EXPECT_GE(c, image.acked_before[static_cast<std::size_t>(t)])
                << "image " << i << " thread " << t << ": an acknowledged commit was lost";
            // A commit can be durable in the image before its thread records the acknowledgement,
            // and the thread cannot start another commit until this one returns: at most +1.
            EXPECT_LE(c, image.acked_after[static_cast<std::size_t>(t)] + 1) << "image " << i << " thread " << t;
            ASSERT_LT(c, history[static_cast<std::size_t>(t)].size());
            const PageState& expected = history[static_cast<std::size_t>(t)][c];
            EXPECT_EQ(first, expected.at(mine[0])) << "image " << i << " thread " << t << " after " << c << " commits";
            EXPECT_EQ(read_page(image_pool, mine[1]), expected.at(mine[1]))
                << "image " << i << " thread " << t << ": a transaction is partially applied";
        }
        EXPECT_FALSE(image_pool.simulate_crash());  // discard: nothing to write back
        image_log->simulate_crash();
    }
    ::testing::Test::RecordProperty("aries_images", static_cast<int>(images.size()));
}

// ----------------------------------------------------------------------------------------------
// LSM tree (background flush and compaction running)
// ----------------------------------------------------------------------------------------------

TEST(CrashRecovery, LsmImagesTakenDuringConcurrentWritesAndCompaction) {
    using namespace blackbox::storage::lsm;
    constexpr int kWriters = 4;
    constexpr int kKeys = 300;
    MemoryFileSystem fs;
    LsmOptions options;
    options.memtable_bytes = 16 * 1024;
    options.block_size = 512;
    options.l0_compaction_trigger = 3;
    options.l0_stop_writes = 8;
    options.level1_bytes = 48 * 1024;
    options.level_multiplier = 4;
    options.target_file_bytes = 12 * 1024;
    options.max_levels = 5;
    std::unique_ptr<LsmTree> db;
    ASSERT_FALSE(LsmTree::open(fs, options, db));

    // acked[w][k] = the last version of writer w's key k that put() acknowledged.
    std::vector<std::vector<std::atomic<std::uint64_t>>> acked(kWriters);
    for (auto& keys : acked) {
        keys = std::vector<std::atomic<std::uint64_t>>(kKeys);
    }
    const auto key_of = [](int w, int k) { return "w" + std::to_string(w) + ":" + std::to_string(10000 + k); };
    struct Image {
        std::unique_ptr<MemoryFileSystem> fs;
        std::vector<std::vector<std::uint64_t>> before;
        std::vector<std::vector<std::uint64_t>> after;
    };
    std::vector<Image> images;
    std::atomic<bool> done{false};
    std::atomic<int> images_taken{0};
    std::atomic<std::uint64_t> writes{0};
    const auto read_acked = [&] {
        std::vector<std::vector<std::uint64_t>> out(kWriters, std::vector<std::uint64_t>(kKeys));
        for (int w = 0; w < kWriters; ++w) {
            for (int k = 0; k < kKeys; ++k) {
                out[static_cast<std::size_t>(w)][static_cast<std::size_t>(k)] =
                    acked[static_cast<std::size_t>(w)][static_cast<std::size_t>(k)].load();
            }
        }
        return out;
    };
    {
        const Watchdog watchdog("LSM concurrent writes", {{"writes", &writes}});
        std::thread imager([&] {
            const std::uint64_t total = static_cast<std::uint64_t>(kWriters) * 2500 * static_cast<std::uint64_t>(scale());
            while (wait_for_mark(writes, total, static_cast<int>(images.size()), done)) {
                Image image;
                image.before = read_acked();
                image.fs = fs.snapshot();
                image.after = read_acked();
                images.push_back(std::move(image));
                images_taken.fetch_add(1);
            }
        });
        run_threads(kWriters, [&](int w) {
            std::mt19937_64 rng(static_cast<std::uint64_t>(w) + 1);
            for (int n = 0; n < 2500 * scale() || images_taken.load() < kImages; ++n) {
                const int k = static_cast<int>(rng() % kKeys);
                auto& slot = acked[static_cast<std::size_t>(w)][static_cast<std::size_t>(k)];
                const std::uint64_t version = slot.load() + 1;
                const std::string value = std::to_string(version) + "|" + std::string(rng() % 40, 'v');
                ASSERT_FALSE(db->put(bytes(key_of(w, k)), bytes(value)));
                slot.store(version);
                writes.fetch_add(1);
            }
        });
        done = true;
        imager.join();
    }
    EXPECT_GT(db->stats().compactions, 0u);
    db.reset();
    ASSERT_EQ(images.size(), static_cast<std::size_t>(kImages));

    for (std::size_t i = 0; i < images.size(); ++i) {
        std::unique_ptr<LsmTree> recovered;
        ASSERT_FALSE(LsmTree::open(*images[i].fs, options, recovered)) << "image " << i;
        for (int w = 0; w < kWriters; ++w) {
            for (int k = 0; k < kKeys; ++k) {
                const std::uint64_t lo = images[i].before[static_cast<std::size_t>(w)][static_cast<std::size_t>(k)];
                const std::uint64_t hi = images[i].after[static_cast<std::size_t>(w)][static_cast<std::size_t>(k)];
                std::vector<std::byte> value;
                const std::error_code ec = recovered->get(bytes(key_of(w, k)), value);
                const std::uint64_t got = ec ? 0 : std::stoull(text(value).substr(0, text(value).find('|')));
                ASSERT_TRUE(!ec || ec == StorageErrc::key_not_found) << ec.message();
                ASSERT_GE(got, lo) << "image " << i << " " << key_of(w, k) << ": acknowledged write lost";
                // A put still in flight when the image was taken may or may not be in it.
                ASSERT_LE(got, hi + 1) << "image " << i << " " << key_of(w, k) << ": a write from the future";
            }
        }
    }
    ::testing::Test::RecordProperty("lsm_images", static_cast<int>(images.size()));
}

// ----------------------------------------------------------------------------------------------
// MVCC redo log
// ----------------------------------------------------------------------------------------------

TEST(CrashRecovery, MvccLogImagesReplayToACommittedPrefix) {
    MemoryLogStorage log;
    MvccOptions options;
    options.log = &log;
    options.gc_interval = std::chrono::milliseconds(1);
    std::unique_ptr<MvccStore> store;
    ASSERT_FALSE(MvccStore::open(options, store));

    struct Commit {
        Timestamp ts;
        std::map<std::string, std::optional<std::string>> writes;
    };
    std::mutex commits_mutex;
    std::vector<Commit> commits;
    std::atomic<Timestamp> max_acked{0};
    struct Image {
        std::unique_ptr<MemoryLogStorage> log = std::make_unique<MemoryLogStorage>();
        Timestamp acked_before{0};
    };
    std::vector<Image> images;
    std::atomic<bool> done{false};
    std::atomic<int> images_taken{0};
    std::atomic<std::uint64_t> committed{0};
    std::atomic<std::uint64_t> conflicts{0};
    {
        const Watchdog watchdog("MVCC concurrent commits", {{"committed", &committed}, {"conflicts", &conflicts}});
        std::thread imager([&] {
            const std::uint64_t total = 6 * 400 * static_cast<std::uint64_t>(scale());
            while (wait_for_mark(committed, total / 2, static_cast<int>(images.size()), done)) {
                Image image;
                image.acked_before = max_acked.load();
                ASSERT_FALSE(image.log->write_at(0, log.contents()));
                images.push_back(std::move(image));
                images_taken.fetch_add(1);
            }
        });
        run_threads(6, [&](int t) {
            std::mt19937_64 rng(static_cast<std::uint64_t>(t) + 21);
            for (int n = 0; n < 400 * scale() || images_taken.load() < kImages; ++n) {
                auto txn = store->begin();
                std::map<std::string, std::optional<std::string>> writes;
                std::error_code ec;
                for (int i = 0; i < 3 && !ec; ++i) {
                    const std::string key = "k" + std::to_string(rng() % 20);
                    if (rng() % 6 == 0) {
                        ec = txn->erase(bytes(key));
                        writes[key] = std::nullopt;
                    } else {
                        const std::string value = std::to_string(t) + "." + std::to_string(n) + "." + std::to_string(i);
                        ec = txn->put(bytes(key), bytes(value));
                        writes[key] = value;
                    }
                }
                if (!ec) {
                    ec = txn->commit();
                }
                if (ec) {
                    ASSERT_EQ(ec, StorageErrc::write_conflict);
                    conflicts.fetch_add(1);
                    continue;
                }
                {
                    const std::lock_guard lock(commits_mutex);
                    commits.push_back(Commit{txn->commit_ts(), std::move(writes)});
                }
                Timestamp seen = max_acked.load();
                while (seen < txn->commit_ts() && !max_acked.compare_exchange_weak(seen, txn->commit_ts())) {
                }
                committed.fetch_add(1);
            }
        });
        done = true;
        imager.join();
    }
    store.reset();
    std::sort(commits.begin(), commits.end(), [](const Commit& a, const Commit& b) { return a.ts < b.ts; });
    ASSERT_EQ(images.size(), static_cast<std::size_t>(kImages));

    for (std::size_t i = 0; i < images.size(); ++i) {
        MvccOptions replay;
        replay.log = images[i].log.get();
        replay.background_gc = false;
        std::unique_ptr<MvccStore> recovered;
        ASSERT_FALSE(MvccStore::open(replay, recovered)) << "image " << i;
        const Timestamp last = recovered->last_committed();
        EXPECT_GE(last, images[i].acked_before) << "image " << i << ": an acknowledged commit was lost";
        std::map<std::string, std::string> expected;  // apply exactly the commits up to `last`
        for (const Commit& c : commits) {
            if (c.ts > last) {
                break;
            }
            for (const auto& [key, value] : c.writes) {
                if (value) {
                    expected[key] = *value;
                } else {
                    expected.erase(key);
                }
            }
        }
        std::map<std::string, std::string> actual;
        auto txn = recovered->begin();
        ASSERT_FALSE(txn->scan(bytes(""), bytes("\xff"), [&](auto k, auto v) {
            actual.emplace(text(k), text(v));
            return true;
        }));
        EXPECT_EQ(actual, expected) << "image " << i << " is not the state after commits 1.." << last;
    }
    ::testing::Test::RecordProperty("mvcc_images", static_cast<int>(images.size()));
}

}  // namespace
}  // namespace blackbox::stress
