#include "blackbox/storage/mvcc.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <map>
#include <random>
#include <string>
#include <thread>
#include <vector>

namespace blackbox::storage {
namespace {

std::vector<std::byte> b(const std::string& text) {
    std::vector<std::byte> out(text.size());
    if (!text.empty()) {  // memcpy with the null data() of an empty vector is UB
        std::memcpy(out.data(), text.data(), text.size());
    }
    return out;
}

std::string str(ByteView bytes) { return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size()); }

std::unique_ptr<MvccStore> open_store(MvccOptions options = {}) {
    std::unique_ptr<MvccStore> store;
    EXPECT_FALSE(MvccStore::open(options, store));
    return store;
}

MvccOptions manual_gc() {
    MvccOptions options;
    options.background_gc = false;
    return options;
}

std::optional<std::string> get(MvccTransaction& txn, const std::string& key) {
    std::vector<std::byte> value;
    const std::error_code ec = txn.get(b(key), value);
    if (ec == StorageErrc::key_not_found) {
        return std::nullopt;
    }
    EXPECT_FALSE(ec) << ec.message();
    return str(value);
}

void put_commit(MvccStore& store, const std::string& key, const std::string& value) {
    auto txn = store.begin();
    ASSERT_FALSE(txn->put(b(key), b(value)));
    ASSERT_FALSE(txn->commit());
}

std::map<std::string, std::string> scan_all(MvccTransaction& txn, const std::string& from = "",
                                            const std::string& to = "\xff") {
    std::map<std::string, std::string> out;
    std::string previous;
    EXPECT_FALSE(txn.scan(b(from), b(to), [&](ByteView key, ByteView value) {
        EXPECT_TRUE(out.empty() || str(key) > previous) << "scan out of order";
        previous = str(key);
        out.emplace(str(key), str(value));
        return true;
    }));
    return out;
}

// ----------------------------------------------------------------------------------------------
// Snapshot semantics
// ----------------------------------------------------------------------------------------------

TEST(Mvcc, SnapshotReadsIgnoreLaterCommits) {
    auto store = open_store(manual_gc());
    put_commit(*store, "x", "1");
    auto reader = store->begin();
    EXPECT_EQ(reader->read_ts(), 1u);
    put_commit(*store, "x", "2");
    put_commit(*store, "y", "new");
    {
        auto eraser = store->begin();
        ASSERT_FALSE(eraser->erase(b("x")));
        ASSERT_FALSE(eraser->commit());
    }
    EXPECT_EQ(get(*reader, "x"), "1") << "later commits are invisible to an older snapshot";
    EXPECT_FALSE(get(*reader, "y").has_value());
    EXPECT_EQ(scan_all(*reader), (std::map<std::string, std::string>{{"x", "1"}}));
    auto fresh = store->begin();
    EXPECT_FALSE(get(*fresh, "x").has_value());
    EXPECT_EQ(get(*fresh, "y"), "new");
    EXPECT_EQ(store->last_committed(), 4u);
    EXPECT_EQ(store->version_count(b("x")), 3u);
}

TEST(Mvcc, ReadYourOwnWritesInvisibleToOthersUntilCommit) {
    auto store = open_store(manual_gc());
    put_commit(*store, "a", "committed");
    auto txn = store->begin();
    ASSERT_FALSE(txn->put(b("a"), b("mine")));
    ASSERT_FALSE(txn->put(b("b"), b("new")));
    EXPECT_EQ(get(*txn, "a"), "mine");
    EXPECT_EQ(get(*txn, "b"), "new");
    ASSERT_FALSE(txn->erase(b("b")));
    EXPECT_FALSE(get(*txn, "b").has_value());
    {
        auto other = store->begin();
        EXPECT_EQ(get(*other, "a"), "committed");
        EXPECT_FALSE(get(*other, "b").has_value());
    }
    ASSERT_FALSE(txn->commit());
    EXPECT_GT(txn->commit_ts(), txn->read_ts());
    auto after = store->begin();
    EXPECT_EQ(get(*after, "a"), "mine");
    EXPECT_FALSE(get(*after, "b").has_value()) << "put then erase in one transaction leaves nothing";
}

TEST(Mvcc, ScanMergesSnapshotWithOwnWrites) {
    auto store = open_store(manual_gc());
    for (int i = 0; i < 300; ++i) {  // more than one scan batch
        char key[8];
        std::snprintf(key, sizeof(key), "k%03d", i);
        put_commit(*store, key, "c" + std::to_string(i));
    }
    auto txn = store->begin();
    ASSERT_FALSE(txn->put(b("k005"), b("updated")));
    ASSERT_FALSE(txn->erase(b("k006")));
    ASSERT_FALSE(txn->put(b("k005a"), b("inserted between")));
    ASSERT_FALSE(txn->put(b("zzz"), b("past the end")));
    ASSERT_FALSE(txn->put(b("a"), b("before the start")));
    const auto all = scan_all(*txn);
    EXPECT_EQ(all.size(), 300u + 3u - 1u);
    EXPECT_EQ(all.at("k005"), "updated");
    EXPECT_FALSE(all.contains("k006"));
    EXPECT_EQ(all.at("k005a"), "inserted between");
    EXPECT_EQ(all.at("zzz"), "past the end");
    EXPECT_EQ(all.at("a"), "before the start");

    const auto window = scan_all(*txn, "k004", "k007");
    EXPECT_EQ(window, (std::map<std::string, std::string>{
                          {"k004", "c4"}, {"k005", "updated"}, {"k005a", "inserted between"}, {"k007", "c7"}}));
    int seen = 0;
    ASSERT_FALSE(txn->scan(b("k100"), b("k200"), [&](ByteView key, ByteView) {
        std::vector<std::byte> value;  // calling back into the transaction is allowed
        EXPECT_FALSE(txn->get(key, value));
        return ++seen < 10;
    }));
    EXPECT_EQ(seen, 10);
    EXPECT_EQ(txn->read_ranges().size(), 3u);
}

TEST(Mvcc, ReadAndWriteSetsAreTracked) {
    auto store = open_store(manual_gc());
    put_commit(*store, "a", "1");
    auto txn = store->begin();
    get(*txn, "a");
    get(*txn, "missing");
    ASSERT_FALSE(txn->put(b("w"), b("v")));
    ASSERT_FALSE(txn->erase(b("d")));
    get(*txn, "w");  // served from the write set: not a read dependency
    EXPECT_EQ(txn->read_keys(), (std::set<std::string>{"a", "missing"}));
    EXPECT_EQ(txn->write_set().size(), 2u);
    EXPECT_EQ(txn->write_set().at("w"), std::optional<std::string>("v"));
    EXPECT_EQ(txn->write_set().at("d"), std::nullopt);
}

TEST(Mvcc, ClosedTransactionsRejectCalls) {
    auto store = open_store(manual_gc());
    auto txn = store->begin();
    ASSERT_FALSE(txn->commit());  // read-only
    std::vector<std::byte> value;
    EXPECT_EQ(txn->get(b("a"), value), StorageErrc::transaction_closed);
    EXPECT_EQ(txn->put(b("a"), b("b")), StorageErrc::transaction_closed);
    EXPECT_EQ(txn->commit(), StorageErrc::transaction_closed);
    txn->abort();  // no-op
    EXPECT_EQ(txn->state(), MvccTransaction::State::committed);
    EXPECT_EQ(store->active_transactions(), 0u);
    {
        auto dropped = store->begin();
        ASSERT_FALSE(dropped->put(b("a"), b("never")));
    }  // destructor aborts
    auto check = store->begin();
    EXPECT_FALSE(get(*check, "a").has_value());
    EXPECT_EQ(store->stats().user_aborts, 1u);
}

// ----------------------------------------------------------------------------------------------
// Write-write conflicts
// ----------------------------------------------------------------------------------------------

TEST(Mvcc, FirstCommitterWins) {
    auto store = open_store(manual_gc());
    put_commit(*store, "x", "0");
    auto t1 = store->begin();
    auto t2 = store->begin();
    ASSERT_FALSE(t1->put(b("x"), b("t1")));
    ASSERT_FALSE(t2->put(b("x"), b("t2")));  // nothing committed yet: no early conflict
    ASSERT_FALSE(t1->commit());
    EXPECT_EQ(t2->commit(), StorageErrc::write_conflict);
    EXPECT_EQ(t2->state(), MvccTransaction::State::aborted);
    auto check = store->begin();
    EXPECT_EQ(get(*check, "x"), "t1");
    EXPECT_EQ(store->stats().write_conflicts, 1u);
}

TEST(Mvcc, ConflictIsDetectedEarlyAtWriteTime) {
    auto store = open_store(manual_gc());
    put_commit(*store, "x", "0");
    auto slow = store->begin();
    put_commit(*store, "x", "fast");
    EXPECT_EQ(slow->put(b("x"), b("slow")), StorageErrc::write_conflict);
    EXPECT_EQ(slow->state(), MvccTransaction::State::aborted);
}

TEST(Mvcc, ConflictFlavours) {
    auto store = open_store(manual_gc());
    put_commit(*store, "row", "v");
    {   // delete vs update
        auto a = store->begin();
        auto b2 = store->begin();
        ASSERT_FALSE(a->erase(b("row")));
        ASSERT_FALSE(b2->put(b("row"), b("u")));
        ASSERT_FALSE(a->commit());
        EXPECT_EQ(b2->commit(), StorageErrc::write_conflict);
    }
    {   // two inserts of the same new key
        auto a = store->begin();
        auto b2 = store->begin();
        ASSERT_FALSE(a->put(b("fresh"), b("a")));
        ASSERT_FALSE(b2->put(b("fresh"), b("b")));
        ASSERT_FALSE(a->commit());
        EXPECT_EQ(b2->commit(), StorageErrc::write_conflict);
    }
    {   // disjoint keys never conflict
        auto a = store->begin();
        auto b2 = store->begin();
        ASSERT_FALSE(a->put(b("left"), b("a")));
        ASSERT_FALSE(b2->put(b("right"), b("b")));
        ASSERT_FALSE(a->commit());
        ASSERT_FALSE(b2->commit());
    }
    {   // reading a key someone else changed is fine under SI
        auto a = store->begin();
        get(*a, "left");
        ASSERT_FALSE(a->put(b("elsewhere"), b("x")));
        put_commit(*store, "left", "changed");
        ASSERT_FALSE(a->commit());
    }
}

// ----------------------------------------------------------------------------------------------
// Serializable: write skew and phantoms
// ----------------------------------------------------------------------------------------------

/// The classic write skew: the rule is "at least one doctor on call". Each transaction checks
/// the rule against its snapshot and takes a different doctor off call.
std::pair<std::error_code, std::error_code> write_skew(MvccStore& store, IsolationLevel level) {
    put_commit(store, "alice", "on");
    put_commit(store, "bob", "on");
    auto t1 = store.begin(level);
    auto t2 = store.begin(level);
    EXPECT_EQ(get(*t1, "alice"), "on");
    EXPECT_EQ(get(*t1, "bob"), "on");
    EXPECT_EQ(get(*t2, "alice"), "on");
    EXPECT_EQ(get(*t2, "bob"), "on");
    EXPECT_FALSE(t1->put(b("alice"), b("off")));
    EXPECT_FALSE(t2->put(b("bob"), b("off")));
    const std::error_code first = t1->commit();
    return {first, t2->commit()};
}

TEST(Mvcc, WriteSkewIsAllowedUnderSnapshotIsolation) {
    auto store = open_store(manual_gc());
    const auto [first, second] = write_skew(*store, IsolationLevel::snapshot);
    EXPECT_FALSE(first);
    EXPECT_FALSE(second) << "SI does not detect write skew: the writes are disjoint";
    auto check = store->begin();
    EXPECT_EQ(get(*check, "alice"), "off");
    EXPECT_EQ(get(*check, "bob"), "off") << "nobody on call: the anomaly happened";
}

TEST(Mvcc, WriteSkewIsPreventedUnderSerializable) {
    auto store = open_store(manual_gc());
    const auto [first, second] = write_skew(*store, IsolationLevel::serializable);
    EXPECT_FALSE(first);
    EXPECT_EQ(second, StorageErrc::serialization_failure);
    auto check = store->begin();
    EXPECT_EQ(get(*check, "bob"), "on");
    EXPECT_EQ(store->stats().serialization_failures, 1u);
}

TEST(Mvcc, PhantomsAreDetectedUnderSerializable) {
    auto store = open_store(manual_gc());
    put_commit(*store, "order:1", "10");
    auto summer = store->begin(IsolationLevel::serializable);
    int total = 0;
    ASSERT_FALSE(summer->scan(b("order:"), b("order:~"), [&](ByteView, ByteView v) {
        total += std::stoi(str(v));
        return true;
    }));
    EXPECT_EQ(total, 10);
    put_commit(*store, "order:2", "5");  // a phantom appears in the scanned range
    ASSERT_FALSE(summer->put(b("report"), b(std::to_string(total))));
    EXPECT_EQ(summer->commit(), StorageErrc::serialization_failure);

    // Committing into a different range does not disturb it.
    auto again = store->begin(IsolationLevel::serializable);
    scan_all(*again, "order:", "order:~");
    put_commit(*store, "unrelated", "x");
    ASSERT_FALSE(again->put(b("report"), b("15")));
    EXPECT_FALSE(again->commit());
}

TEST(Mvcc, ReadOnlyTransactionsNeverAbort) {
    auto store = open_store(manual_gc());
    put_commit(*store, "x", "1");
    auto reader = store->begin(IsolationLevel::serializable);
    get(*reader, "x");
    put_commit(*store, "x", "2");
    EXPECT_FALSE(reader->commit()) << "a read-only transaction serialises at its snapshot";
    EXPECT_EQ(store->stats().read_only_commits, 1u);
}

// ----------------------------------------------------------------------------------------------
// Garbage collection
// ----------------------------------------------------------------------------------------------

TEST(Mvcc, GarbageCollectionRespectsTheOldestSnapshot) {
    auto store = open_store(manual_gc());
    put_commit(*store, "k", "v1");
    auto old_reader = store->begin();  // pins v1
    for (int i = 2; i <= 10; ++i) {
        put_commit(*store, "k", "v" + std::to_string(i));
    }
    EXPECT_EQ(store->version_count(b("k")), 10u);
    EXPECT_EQ(store->watermark(), old_reader->read_ts());

    store->collect_garbage();
    EXPECT_EQ(store->version_count(b("k")), 10u) << "v1 is still visible to old_reader; newer ones to new readers";
    EXPECT_EQ(get(*old_reader, "k"), "v1");

    auto middle = store->begin();
    ASSERT_FALSE(old_reader->commit());
    EXPECT_EQ(store->watermark(), middle->read_ts());
    store->collect_garbage();
    EXPECT_EQ(store->version_count(b("k")), 1u) << "only the version at the watermark is reachable";
    EXPECT_EQ(get(*middle, "k"), "v10");
    EXPECT_EQ(store->stats().versions_reclaimed, 9u);
}

TEST(Mvcc, GarbageCollectionRemovesDeletedKeys) {
    auto store = open_store(manual_gc());
    for (int i = 0; i < 1000; ++i) {
        put_commit(*store, "key" + std::to_string(i), "value");
    }
    auto pinned = store->begin();
    {
        auto eraser = store->begin();
        for (int i = 0; i < 1000; i += 2) {
            ASSERT_FALSE(eraser->erase(b("key" + std::to_string(i))));
        }
        ASSERT_FALSE(eraser->commit());
    }
    store->collect_garbage();
    EXPECT_EQ(store->stats().keys, 1000u) << "the pinned snapshot still sees the deleted keys";
    EXPECT_EQ(get(*pinned, "key0"), "value");
    pinned->abort();
    store->collect_garbage();
    const MvccStats stats = store->stats();
    EXPECT_EQ(stats.keys, 500u);
    EXPECT_EQ(stats.keys_removed, 500u);
    EXPECT_EQ(stats.live_versions, 500u);
    auto fresh = store->begin();
    EXPECT_FALSE(get(*fresh, "key0").has_value());
    EXPECT_EQ(get(*fresh, "key1"), "value");
    // A deleted-and-collected key can be inserted again without a phantom conflict.
    ASSERT_FALSE(fresh->put(b("key0"), b("reborn")));
    ASSERT_FALSE(fresh->commit());
}

TEST(Mvcc, BackgroundGarbageCollectorRuns) {
    MvccOptions options;
    options.gc_interval = std::chrono::milliseconds(2);
    auto store = open_store(options);
    for (int i = 0; i < 50; ++i) {
        put_commit(*store, "hot", std::to_string(i));
    }
    for (int i = 0; i < 500 && store->version_count(b("hot")) > 1; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    EXPECT_EQ(store->version_count(b("hot")), 1u);
    EXPECT_GT(store->stats().gc_runs, 0u);
}

// ----------------------------------------------------------------------------------------------
// Durability
// ----------------------------------------------------------------------------------------------

TEST(Mvcc, CommitsAreReplayedFromTheLog) {
    MemoryLogStorage log;
    MvccOptions options = manual_gc();
    options.log = &log;
    {
        auto store = open_store(options);
        put_commit(*store, "a", "1");
        put_commit(*store, "b", "2");
        auto deleter = store->begin();
        ASSERT_FALSE(deleter->erase(b("a")));
        ASSERT_FALSE(deleter->commit());
        auto aborted = store->begin();
        ASSERT_FALSE(aborted->put(b("c"), b("never")));
        aborted->abort();
        auto conflicted = store->begin();
        ASSERT_FALSE(conflicted->put(b("b"), b("lost")));
        put_commit(*store, "b", "3");
        EXPECT_EQ(conflicted->commit(), StorageErrc::write_conflict);
    }
    auto store = open_store(options);
    EXPECT_EQ(store->stats().replayed_commits, 4u);
    EXPECT_EQ(store->last_committed(), 4u);
    auto txn = store->begin();
    EXPECT_FALSE(get(*txn, "a").has_value());
    EXPECT_EQ(get(*txn, "b"), "3");
    EXPECT_FALSE(get(*txn, "c").has_value());
    txn->abort();
    put_commit(*store, "d", "4");
    EXPECT_EQ(store->last_committed(), 5u) << "timestamps continue after replay";
}

TEST(Mvcc, TornLogTailIsDropped) {
    MemoryLogStorage log;
    MvccOptions options = manual_gc();
    options.log = &log;
    std::uint64_t good = 0;
    {
        auto store = open_store(options);
        put_commit(*store, "a", "1");
        ASSERT_FALSE(log.size(good));
        put_commit(*store, "b", "2");
    }
    std::uint64_t size = 0;
    ASSERT_FALSE(log.size(size));
    ASSERT_FALSE(log.truncate(size - 3));  // the second commit's record is torn
    {
        auto store = open_store(options);
        EXPECT_EQ(store->stats().replayed_commits, 1u);
        std::uint64_t now = 0;
        ASSERT_FALSE(log.size(now));
        EXPECT_EQ(now, good) << "the torn bytes are cut off";
        auto txn = store->begin();
        EXPECT_EQ(get(*txn, "a"), "1");
        EXPECT_FALSE(get(*txn, "b").has_value());
        txn->abort();
        put_commit(*store, "c", "3");
    }
    auto store = open_store(options);
    EXPECT_EQ(store->stats().replayed_commits, 2u);
}

TEST(Mvcc, LogFailureStopsFurtherCommits) {
    MemoryLogStorage log;
    MvccOptions options = manual_gc();
    options.log = &log;
    auto store = open_store(options);
    put_commit(*store, "a", "1");
    log.set_write_failure(true);
    auto txn = store->begin();
    ASSERT_FALSE(txn->put(b("b"), b("2")));
    EXPECT_EQ(txn->commit(), StorageErrc::injected_io_error);
    log.set_write_failure(false);
    auto next = store->begin();
    ASSERT_FALSE(next->put(b("c"), b("3")));
    EXPECT_EQ(next->commit(), StorageErrc::injected_io_error) << "sticky: durability state is unknown";
}

// ----------------------------------------------------------------------------------------------
// Randomized check against a reference model of Snapshot Isolation
// ----------------------------------------------------------------------------------------------

TEST(Mvcc, InterleavedTransactionsMatchAReferenceModel) {
    for (std::uint64_t seed = 1; seed <= 5; ++seed) {
        std::mt19937_64 rng(seed);
        auto store = open_store(manual_gc());
        // Reference: per key, the committed history (ts, value-or-tombstone).
        std::map<std::string, std::vector<std::pair<Timestamp, std::optional<std::string>>>> history;
        Timestamp clock = 0;
        const auto ref_read = [&](const std::string& key, Timestamp at) -> std::optional<std::string> {
            const auto it = history.find(key);
            if (it == history.end()) {
                return std::nullopt;
            }
            for (auto v = it->second.rbegin(); v != it->second.rend(); ++v) {
                if (v->first <= at) {
                    return v->second;
                }
            }
            return std::nullopt;
        };
        struct Open {
            std::unique_ptr<MvccTransaction> txn;
            std::map<std::string, std::optional<std::string>> writes;
            bool doomed{false};
        };
        std::vector<Open> open;
        int commits = 0;
        int conflicts = 0;
        for (int step = 0; step < 4000; ++step) {
            if (step % 300 == 0) {
                store->collect_garbage();  // must never change what any open snapshot reads
            }
            if (open.size() < 6 && (open.empty() || rng() % 5 == 0)) {
                open.push_back(Open{store->begin(), {}, false});
                continue;
            }
            const std::size_t i = rng() % open.size();
            Open& o = open[i];
            const std::string key = "k" + std::to_string(rng() % 12);
            const std::uint64_t roll = rng() % 10;
            if (roll < 4) {
                const auto own = o.writes.find(key);
                const auto expected = own != o.writes.end() ? own->second : ref_read(key, o.txn->read_ts());
                ASSERT_EQ(get(*o.txn, key), expected) << "seed " << seed << " step " << step;
            } else if (roll < 8) {
                // Early detection: a write to a key committed after our snapshot fails.
                const bool stale = ref_read(key, clock) != ref_read(key, o.txn->read_ts()) ||
                                   (history.contains(key) && history[key].back().first > o.txn->read_ts());
                const std::optional<std::string> value =
                    rng() % 4 == 0 ? std::nullopt : std::optional<std::string>("v" + std::to_string(step));
                const std::error_code ec = value ? o.txn->put(b(key), b(*value)) : o.txn->erase(b(key));
                ASSERT_EQ(ec == StorageErrc::write_conflict, stale) << "seed " << seed << " step " << step;
                if (ec) {
                    open.erase(open.begin() + static_cast<std::ptrdiff_t>(i));
                    ++conflicts;
                    continue;
                }
                o.writes[key] = value;
            } else {
                bool conflict = false;
                for (const auto& [k, v] : o.writes) {
                    conflict = conflict || (history.contains(k) && history[k].back().first > o.txn->read_ts());
                }
                const std::error_code ec = o.txn->commit();
                ASSERT_EQ(ec == StorageErrc::write_conflict, conflict) << "seed " << seed << " step " << step;
                if (!ec && !o.writes.empty()) {
                    ++clock;
                    ASSERT_EQ(o.txn->commit_ts(), clock);
                    for (const auto& [k, v] : o.writes) {
                        history[k].emplace_back(clock, v);
                    }
                    ++commits;
                }
                conflicts += ec ? 1 : 0;
                open.erase(open.begin() + static_cast<std::ptrdiff_t>(i));
            }
        }
        EXPECT_GT(commits, 100) << "seed " << seed;
        EXPECT_GT(conflicts, 20) << "seed " << seed;
    }
}

// ----------------------------------------------------------------------------------------------
// Concurrency (TSan-ready): invariants under contention with an aggressive background GC
// ----------------------------------------------------------------------------------------------

MvccOptions busy_gc() {
    MvccOptions options;
    options.gc_interval = std::chrono::milliseconds(1);
    return options;
}

TEST(MvccConcurrency, BankTransfersKeepTheTotalInEverySnapshot) {
    auto store = open_store(busy_gc());
    constexpr int kAccounts = 16;
    constexpr int kInitial = 1000;
    {
        auto setup = store->begin();
        for (int a = 0; a < kAccounts; ++a) {
            ASSERT_FALSE(setup->put(b("acct" + std::to_string(a)), b(std::to_string(kInitial))));
        }
        ASSERT_FALSE(setup->commit());
    }
    std::atomic<bool> done{false};
    std::atomic<int> transfers{0};
    std::atomic<int> retries{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 6; ++t) {
        threads.emplace_back([&, t] {
            std::mt19937_64 rng(static_cast<std::uint64_t>(t) + 1);
            for (int n = 0; n < 300; ++n) {
                const int from = static_cast<int>(rng() % kAccounts);
                const int to = (from + 1 + static_cast<int>(rng() % (kAccounts - 1))) % kAccounts;
                const int amount = static_cast<int>(rng() % 50);
                for (;;) {
                    auto txn = store->begin();
                    const int a = std::stoi(get(*txn, "acct" + std::to_string(from)).value());
                    const int c = std::stoi(get(*txn, "acct" + std::to_string(to)).value());
                    std::error_code ec = txn->put(b("acct" + std::to_string(from)), b(std::to_string(a - amount)));
                    if (!ec) {
                        ec = txn->put(b("acct" + std::to_string(to)), b(std::to_string(c + amount)));
                    }
                    if (!ec) {
                        ec = txn->commit();
                    }
                    if (!ec) {
                        break;
                    }
                    ASSERT_EQ(ec, StorageErrc::write_conflict);
                    retries.fetch_add(1);
                }
                transfers.fetch_add(1);
            }
        });
    }
    std::atomic<int> audits{0};
    for (int r = 0; r < 3; ++r) {
        threads.emplace_back([&] {
            while (!done.load()) {
                auto txn = store->begin();
                int total = 0;
                const auto all = scan_all(*txn, "acct", "acct~");
                for (const auto& [k, v] : all) {
                    total += std::stoi(v);
                }
                ASSERT_EQ(all.size(), static_cast<std::size_t>(kAccounts));
                ASSERT_EQ(total, kAccounts * kInitial) << "a snapshot saw a half-applied transfer";
                ASSERT_FALSE(txn->commit());
                audits.fetch_add(1);
            }
        });
    }
    for (int t = 0; t < 6; ++t) {
        threads[static_cast<std::size_t>(t)].join();
    }
    done = true;
    for (std::size_t t = 6; t < threads.size(); ++t) {
        threads[t].join();
    }
    EXPECT_EQ(transfers.load(), 1800);
    EXPECT_GT(retries.load(), 0) << "contention should have produced write conflicts";
    EXPECT_GT(audits.load(), 10);
    store->collect_garbage();
    const MvccStats stats = store->stats();
    EXPECT_EQ(stats.live_versions, static_cast<std::uint64_t>(kAccounts)) << "GC trims to one version per key";
    EXPECT_GT(stats.versions_reclaimed, 1000u);
}

TEST(MvccConcurrency, NoLostUpdatesOnAHotCounter) {
    auto store = open_store(busy_gc());
    put_commit(*store, "counter", "0");
    std::atomic<int> committed{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 8; ++t) {
        threads.emplace_back([&] {
            for (int n = 0; n < 150; ++n) {
                auto txn = store->begin();
                const int value = std::stoi(get(*txn, "counter").value());
                std::error_code ec = txn->put(b("counter"), b(std::to_string(value + 1)));
                if (!ec) {
                    ec = txn->commit();
                }
                if (!ec) {
                    committed.fetch_add(1);
                } else {
                    ASSERT_EQ(ec, StorageErrc::write_conflict);
                }
            }
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }
    auto check = store->begin();
    EXPECT_EQ(std::stoi(get(*check, "counter").value()), committed.load()) << "every commit counted exactly once";
    EXPECT_GT(store->stats().write_conflicts, 0u);
}

TEST(MvccConcurrency, SerializableKeepsTheOnCallInvariant) {
    auto store = open_store(busy_gc());
    constexpr int kDoctors = 4;
    for (int d = 0; d < kDoctors; ++d) {
        put_commit(*store, "doc" + std::to_string(d), "on");
    }
    std::vector<std::thread> threads;
    for (int t = 0; t < 6; ++t) {
        threads.emplace_back([&, t] {
            std::mt19937_64 rng(static_cast<std::uint64_t>(t) + 40);
            for (int n = 0; n < 200; ++n) {
                auto txn = store->begin(IsolationLevel::serializable);
                int on_call = 0;
                ASSERT_FALSE(txn->scan(b("doc"), b("doc~"), [&](ByteView, ByteView v) {
                    on_call += str(v) == "on" ? 1 : 0;
                    return true;
                }));
                const std::string doctor = "doc" + std::to_string(rng() % kDoctors);
                const bool going_off = rng() % 2 == 0;
                if (going_off && on_call <= 1) {
                    txn->abort();  // the rule: someone must stay on call
                    continue;
                }
                std::error_code ec = txn->put(b(doctor), b(going_off ? "off" : "on"));
                if (!ec) {
                    ec = txn->commit();
                }
                ASSERT_TRUE(!ec || ec == StorageErrc::write_conflict || ec == StorageErrc::serialization_failure)
                    << ec.message();
            }
        });
    }
    std::atomic<bool> done{false};
    std::thread auditor([&] {
        while (!done.load()) {
            auto txn = store->begin();
            int on_call = 0;
            ASSERT_FALSE(txn->scan(b("doc"), b("doc~"), [&](ByteView, ByteView v) {
                on_call += str(v) == "on" ? 1 : 0;
                return true;
            }));
            ASSERT_GE(on_call, 1) << "write skew left nobody on call";
        }
    });
    for (auto& thread : threads) {
        thread.join();
    }
    done = true;
    auditor.join();
    EXPECT_GT(store->stats().serialization_failures + store->stats().write_conflicts, 0u);
}

}  // namespace
}  // namespace blackbox::storage
