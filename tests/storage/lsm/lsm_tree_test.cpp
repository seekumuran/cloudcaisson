// LsmTree engine tests on MemoryFileSystem (portable; the concurrent ones are TSan-ready).

#include "blackbox/storage/lsm/lsm_tree.hpp"

#include "blackbox/storage/storage_error.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <map>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace blackbox::storage::lsm {
namespace {

std::vector<std::byte> b(std::string_view text) {
    std::vector<std::byte> out(text.size());
    if (!text.empty()) {  // memcpy with the null data() of an empty vector is UB
        std::memcpy(out.data(), text.data(), text.size());
    }
    return out;
}

std::string str(Bytes bytes) { return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size()); }

std::string key_of(std::uint64_t i) {
    char buffer[24];
    std::snprintf(buffer, sizeof(buffer), "user%08llu", static_cast<unsigned long long>(i));
    return buffer;
}

/// Small sizes so a few thousand writes exercise flushes and several levels of compaction.
LsmOptions small_options(bool background) {
    LsmOptions options;
    options.memtable_bytes = 16 * 1024;
    options.block_size = 512;
    options.l0_compaction_trigger = 3;
    options.l0_stop_writes = 8;
    options.level1_bytes = 48 * 1024;
    options.level_multiplier = 4;
    options.target_file_bytes = 12 * 1024;
    options.max_levels = 5;
    options.background = background;
    return options;
}

std::unique_ptr<LsmTree> open_ok(FileSystem& fs, const LsmOptions& options) {
    std::unique_ptr<LsmTree> db;
    const std::error_code ec = LsmTree::open(fs, options, db);
    EXPECT_FALSE(ec) << ec.message();
    return db;
}

std::optional<std::string> lookup(LsmTree& db, const std::string& key) {
    std::vector<std::byte> value;
    const std::error_code ec = db.get(b(key), value);
    if (ec == StorageErrc::key_not_found) {
        return std::nullopt;
    }
    EXPECT_FALSE(ec) << ec.message();
    return str(value);
}

std::map<std::string, std::string> scan_all(LsmTree& db, const std::string& from = "", const std::string& to = "\xff") {
    std::map<std::string, std::string> out;
    std::string previous;
    bool first = true;
    EXPECT_FALSE(db.scan(b(from), b(to), [&](Bytes key, Bytes value) {
        const std::string k = str(key);
        EXPECT_TRUE(first || k > previous) << "scan out of order or repeated: " << previous << " then " << k;
        first = false;
        previous = k;
        out.emplace(k, str(value));
        return true;
    }));
    return out;
}

/// Checks get and scan against the model.
void verify(LsmTree& db, const std::map<std::string, std::string>& model, std::uint64_t key_space) {
    EXPECT_EQ(scan_all(db), model);
    for (std::uint64_t i = 0; i < key_space; i += 7) {
        const auto it = model.find(key_of(i));
        const auto got = lookup(db, key_of(i));
        if (it == model.end()) {
            ASSERT_FALSE(got.has_value()) << key_of(i) << " should be absent";
        } else {
            ASSERT_TRUE(got.has_value()) << key_of(i) << " missing";
            ASSERT_EQ(*got, it->second) << key_of(i);
        }
    }
}

std::string value_for(std::mt19937_64& rng, std::uint64_t key) {
    // Sequenced explicitly: function arguments are evaluated in an unspecified order (GCC goes
    // right to left, Clang left to right), which made the workload differ by compiler.
    const auto fill = static_cast<char>('a' + rng() % 26);
    const auto length = static_cast<std::size_t>(rng() % 120);
    return "v" + std::to_string(key) + ":" + std::string(length, fill);
}

TEST(LsmTree, PutGetEraseOverwrite) {
    MemoryFileSystem fs;
    auto db = open_ok(fs, small_options(false));
    EXPECT_FALSE(lookup(*db, "a").has_value());
    ASSERT_FALSE(db->put(b("a"), b("1")));
    ASSERT_FALSE(db->put(b("b"), b("")));
    EXPECT_EQ(lookup(*db, "a"), "1");
    EXPECT_EQ(lookup(*db, "b"), "") << "empty values are values";
    ASSERT_FALSE(db->put(b("a"), b("2")));
    EXPECT_EQ(lookup(*db, "a"), "2");
    ASSERT_FALSE(db->erase(b("a")));
    EXPECT_FALSE(lookup(*db, "a").has_value());
    ASSERT_FALSE(db->erase(b("never")));  // deleting an absent key is fine
    ASSERT_FALSE(db->flush());
    EXPECT_FALSE(lookup(*db, "a").has_value()) << "the tombstone must survive the flush";
    EXPECT_EQ(lookup(*db, "b"), "");
    EXPECT_EQ(db->stats().files_per_level[0], 1u);
}

TEST(LsmTree, RecoversUnflushedWritesFromTheLog) {
    MemoryFileSystem fs;
    {
        auto db = open_ok(fs, small_options(false));
        for (int i = 0; i < 50; ++i) {
            ASSERT_FALSE(db->put(b(key_of(static_cast<std::uint64_t>(i))), b("x" + std::to_string(i))));
        }
        ASSERT_FALSE(db->erase(b(key_of(7))));
        EXPECT_EQ(db->stats().flushes, 0u);
    }
    auto db = open_ok(fs, small_options(false));
    EXPECT_EQ(db->stats().recovered_records, 51u);
    EXPECT_EQ(db->stats().files_per_level[0], 1u) << "recovery flushes what it replayed";
    EXPECT_EQ(lookup(*db, key_of(3)), "x3");
    EXPECT_FALSE(lookup(*db, key_of(7)).has_value());
    std::vector<std::string> names;
    ASSERT_FALSE(fs.list(names));
    int logs = 0;
    for (const auto& name : names) {
        logs += name.ends_with(".log") ? 1 : 0;
    }
    EXPECT_EQ(logs, 1) << "replayed logs are deleted once their data is in a table";
}

TEST(LsmTree, RandomWorkloadAcrossLevelsMatchesAModel) {
    MemoryFileSystem fs;
    const LsmOptions options = small_options(false);
    std::map<std::string, std::string> model;
    std::mt19937_64 rng(42);
    constexpr std::uint64_t kKeySpace = 3000;
    auto db = open_ok(fs, options);
    std::uint64_t flushes = 0;  // stats are per engine instance; the test reopens it
    std::uint64_t compactions = 0;
    for (int round = 0; round < 6; ++round) {
        for (int op = 0; op < 4000; ++op) {
            const std::uint64_t k = rng() % kKeySpace;
            if (rng() % 5 == 0) {
                ASSERT_FALSE(db->erase(b(key_of(k))));
                model.erase(key_of(k));
            } else {
                const std::string v = value_for(rng, k);
                ASSERT_FALSE(db->put(b(key_of(k)), b(v)));
                model[key_of(k)] = v;
            }
        }
        ASSERT_NO_FATAL_FAILURE(verify(*db, model, kKeySpace));
        // Range scans with bounds.
        const std::uint64_t lo = rng() % kKeySpace;
        const std::uint64_t hi = lo + rng() % 400;
        std::map<std::string, std::string> expected(model.lower_bound(key_of(lo)), model.upper_bound(key_of(hi)));
        EXPECT_EQ(scan_all(*db, key_of(lo), key_of(hi)), expected);
        if (round % 2 == 1) {
            flushes += db->stats().flushes;
            compactions += db->stats().compactions;
            db.reset();
            db = open_ok(fs, options);
            ASSERT_NO_FATAL_FAILURE(verify(*db, model, kKeySpace));
        }
    }
    ASSERT_FALSE(db->wait_for_compactions());
    const LsmStats stats = db->stats();
    EXPECT_GT(flushes + stats.flushes, 20u);
    EXPECT_GT(compactions + stats.compactions, 10u);
    EXPECT_LT(stats.files_per_level[0], options.l0_compaction_trigger);
    int populated_deeper = 0;
    for (std::size_t level = 1; level < stats.files_per_level.size(); ++level) {
        populated_deeper += stats.files_per_level[level] > 0 ? 1 : 0;
        if (level + 1 < stats.files_per_level.size()) {
            std::uint64_t budget = options.level1_bytes;
            for (std::size_t i = 1; i < level; ++i) {
                budget *= options.level_multiplier;
            }
            EXPECT_LE(stats.bytes_per_level[level], budget) << "level " << level << " over budget after compaction";
        }
    }
    EXPECT_GE(populated_deeper, 2) << "data should have reached at least two levels below L0";
    EXPECT_GT(stats.bloom_rejections, 0u);
    ASSERT_NO_FATAL_FAILURE(verify(*db, model, kKeySpace));
}

TEST(LsmTree, CompactionDropsShadowedVersionsAndTombstones) {
    MemoryFileSystem fs;
    auto db = open_ok(fs, small_options(false));
    for (int pass = 0; pass < 5; ++pass) {  // five versions of every key
        for (std::uint64_t i = 0; i < 1500; ++i) {
            ASSERT_FALSE(db->put(b(key_of(i)), b(std::string(40, static_cast<char>('a' + pass)))));
        }
    }
    ASSERT_FALSE(db->flush());
    ASSERT_FALSE(db->wait_for_compactions());
    std::uint64_t live_bytes = 0;
    for (const std::uint64_t level_bytes : db->stats().bytes_per_level) {
        live_bytes += level_bytes;
    }
    EXPECT_LT(live_bytes, 2u * 1500u * 70u) << "old versions should be compacted away";
    for (std::uint64_t i = 0; i < 1500; ++i) {
        ASSERT_FALSE(db->erase(b(key_of(i))));
    }
    ASSERT_FALSE(db->flush());
    // Push the tombstones all the way down: compact repeatedly until quiet.
    for (int i = 0; i < 3; ++i) {
        ASSERT_FALSE(db->flush());
        ASSERT_FALSE(db->wait_for_compactions());
    }
    EXPECT_TRUE(scan_all(*db).empty());
    EXPECT_LE(fs.total_size(), live_bytes) << "deleting everything must not leave the data on disk forever";
}

TEST(LsmTree, ObsoleteFilesAreDeleted) {
    MemoryFileSystem fs;
    auto db = open_ok(fs, small_options(false));
    std::mt19937_64 rng(1);
    for (int i = 0; i < 8000; ++i) {
        ASSERT_FALSE(db->put(b(key_of(rng() % 2000)), b(value_for(rng, 0))));
    }
    ASSERT_FALSE(db->wait_for_compactions());
    const LsmStats stats = db->stats();
    std::size_t live_tables = 0;
    for (const std::size_t n : stats.files_per_level) {
        live_tables += n;
    }
    std::vector<std::string> names;
    ASSERT_FALSE(fs.list(names));
    std::size_t tables = 0;
    for (const auto& name : names) {
        if (name.ends_with(".sst")) {
            ++tables;
        }
    }
    EXPECT_EQ(tables, live_tables);
    EXPECT_GT(stats.compactions, 0u);
}

// ----------------------------------------------------------------------------------------------
// Crashes: the file system stops accepting writes after a budget, which can land anywhere
// in a log append, a flush, a compaction or a manifest install. Then the engine "loses
// power" and is reopened with a working disk. Every write that returned success must be
// there, and nothing else.
// ----------------------------------------------------------------------------------------------

TEST(LsmTree, CrashAtEveryKindOfWriteRecoversAcknowledgedState) {
    std::mt19937_64 rng(2026);
    int crashes = 0;
    std::uint64_t orphans = 0;  // proves some crashes hit a flush or compaction mid-write
    for (int trial = 0; trial < 40; ++trial) {
        MemoryFileSystem fs;
        const LsmOptions options = small_options(false);
        std::map<std::string, std::string> model;
        for (int epoch = 0; epoch < 3; ++epoch) {
            auto db = open_ok(fs, options);
            ASSERT_NE(db, nullptr);
            fs.set_write_budget(static_cast<std::int64_t>(50 + rng() % 1500));
            for (int op = 0; op < 3000; ++op) {
                const std::uint64_t k = rng() % 1500;
                std::error_code ec;
                std::optional<std::string> value;
                if (rng() % 6 == 0) {
                    ec = db->erase(b(key_of(k)));
                } else {
                    value = value_for(rng, k);
                    ec = db->put(b(key_of(k)), b(*value));
                }
                if (ec) {
                    break;  // not acknowledged; the engine is now dead
                }
                if (value) {
                    model[key_of(k)] = *value;
                } else {
                    model.erase(key_of(k));
                }
            }
            db->simulate_crash();
            db.reset();
            fs.set_write_budget(-1);
            ++crashes;
            auto reopened = open_ok(fs, options);
            ASSERT_NE(reopened, nullptr) << "trial " << trial << " epoch " << epoch;
            orphans += reopened->stats().orphans_removed;
            ASSERT_NO_FATAL_FAILURE(verify(*reopened, model, 1500)) << "trial " << trial << " epoch " << epoch;
        }
    }
    EXPECT_EQ(crashes, 120);
    EXPECT_GT(orphans, 5u);
}

TEST(LsmTree, KillDuringBackgroundCompaction) {
    std::mt19937_64 rng(77);
    for (int trial = 0; trial < 8; ++trial) {
        MemoryFileSystem fs;
        const LsmOptions options = small_options(true);
        std::map<std::string, std::string> model;
        {
            auto db = open_ok(fs, options);
            for (int op = 0; op < 6000; ++op) {
                const std::uint64_t k = rng() % 2500;
                const std::string v = value_for(rng, k);
                ASSERT_FALSE(db->put(b(key_of(k)), b(v)));
                model[key_of(k)] = v;
            }
            std::this_thread::sleep_for(std::chrono::microseconds(rng() % 3000));
            db->simulate_crash();  // mid-flush or mid-compaction, whatever is running
        }
        auto db = open_ok(fs, options);
        ASSERT_NO_FATAL_FAILURE(verify(*db, model, 2500)) << "trial " << trial;
        ASSERT_FALSE(db->wait_for_compactions());
        ASSERT_NO_FATAL_FAILURE(verify(*db, model, 2500)) << "trial " << trial << " after compaction";
    }
}

// ----------------------------------------------------------------------------------------------
// Concurrency with the background thread.
// ----------------------------------------------------------------------------------------------

TEST(LsmTree, ConcurrentWritersReadersAndScansWithBackgroundCompaction) {
    MemoryFileSystem fs;
    auto db = open_ok(fs, small_options(true));
    constexpr int kWriters = 4;
    constexpr std::uint64_t kKeysPerWriter = 400;
    // acked[w][i] = the last version of writer w's key i that put() acknowledged.
    std::vector<std::vector<std::atomic<std::uint64_t>>> acked(kWriters);
    for (auto& per_writer : acked) {
        per_writer = std::vector<std::atomic<std::uint64_t>>(kKeysPerWriter);
    }
    const auto key = [](int writer, std::uint64_t i) { return key_of(static_cast<std::uint64_t>(writer) * 100'000 + i); };
    std::atomic<bool> done{false};

    std::vector<std::thread> threads;
    for (int w = 0; w < kWriters; ++w) {
        threads.emplace_back([&, w] {
            std::mt19937_64 rng(static_cast<std::uint64_t>(w));
            for (std::uint64_t version = 1; version <= 6; ++version) {
                for (std::uint64_t i = 0; i < kKeysPerWriter; ++i) {
                    const std::string v = std::to_string(version) + "|" + std::string(rng() % 60, 'p');
                    ASSERT_FALSE(db->put(b(key(w, i)), b(v)));
                    acked[static_cast<std::size_t>(w)][i].store(version, std::memory_order_release);
                }
            }
        });
    }
    std::atomic<std::uint64_t> reads{0};
    for (int r = 0; r < 3; ++r) {
        threads.emplace_back([&, r] {
            std::mt19937_64 rng(static_cast<std::uint64_t>(r) + 100);
            while (!done.load()) {
                const int w = static_cast<int>(rng() % kWriters);
                const std::uint64_t i = rng() % kKeysPerWriter;
                const std::uint64_t floor = acked[static_cast<std::size_t>(w)][i].load(std::memory_order_acquire);
                const auto got = lookup(*db, key(w, i));
                if (floor > 0) {
                    ASSERT_TRUE(got.has_value()) << key(w, i);
                    ASSERT_GE(std::stoull(got->substr(0, got->find('|'))), floor) << "read went back in time";
                }
                reads.fetch_add(1);
            }
        });
    }
    threads.emplace_back([&] {
        while (!done.load()) {
            const auto all = scan_all(*db);  // ordering and no duplicates are checked inside
            for (const auto& [k, v] : all) {
                ASSERT_NE(v.find('|'), std::string::npos) << "torn value for " << k;
            }
        }
    });
    for (int w = 0; w < kWriters; ++w) {
        threads[static_cast<std::size_t>(w)].join();
    }
    done = true;
    for (std::size_t t = kWriters; t < threads.size(); ++t) {
        threads[t].join();
    }
    ASSERT_FALSE(db->wait_for_compactions());
    for (int w = 0; w < kWriters; ++w) {
        for (std::uint64_t i = 0; i < kKeysPerWriter; ++i) {
            const auto got = lookup(*db, key(w, i));
            ASSERT_TRUE(got.has_value());
            EXPECT_EQ(got->substr(0, 2), "6|");
        }
    }
    const LsmStats stats = db->stats();
    EXPECT_GT(stats.flushes, 5u);
    EXPECT_GT(stats.compactions, 0u);
    EXPECT_GT(reads.load(), 100u);
}

TEST(LsmTree, RejectsBadOptions) {
    MemoryFileSystem fs;
    LsmOptions options;
    options.max_levels = 1;
    std::unique_ptr<LsmTree> db;
    EXPECT_EQ(LsmTree::open(fs, options, db), StorageErrc::invalid_argument);
    options = {};
    options.l0_stop_writes = 2;
    EXPECT_EQ(LsmTree::open(fs, options, db), StorageErrc::invalid_argument);
}

}  // namespace
}  // namespace blackbox::storage::lsm
