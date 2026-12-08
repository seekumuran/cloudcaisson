// ARIES recovery after simulated process kills (in-memory stores; portable, TSan-friendly).

#include "wal_test_support.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <iterator>
#include <random>
#include <thread>

namespace blackbox::storage {
namespace {

using testing::bytes_of;
using testing::Tuples;
using testing::tuples;
using testing::WalDb;

std::size_t count_records(const std::vector<LogRecord>& log, TxnId txn, LogRecordType type) {
    return static_cast<std::size_t>(std::count_if(log.begin(), log.end(), [&](const LogRecord& record) {
        return record.txn == txn && record.type == type;
    }));
}

TEST(Recovery, EmptyLog) {
    WalDb db;
    ASSERT_FALSE(db.start());
    EXPECT_EQ(db.report.records_analyzed, 0u);
    EXPECT_EQ(db.report.next_txn_id, 1u);
    db.crash();
    ASSERT_FALSE(db.start());
}

TEST(Recovery, CommittedWorkIsRedoneWhenNoPageReachedDisk) {
    WalDb db;
    ASSERT_FALSE(db.start());
    const PageId page = db.create_page();
    const TxnId txn = db.begin();
    const SlotId a = db.insert(txn, page, "alpha");
    const SlotId b = db.insert(txn, page, "beta");
    ASSERT_FALSE(db.txns->update(txn, page, b, bytes_of("BETA, longer now")));
    ASSERT_FALSE(db.txns->erase(txn, page, a));
    ASSERT_FALSE(db.txns->commit(txn));
    const Tuples expected = tuples({{1, "BETA, longer now"}});
    EXPECT_EQ(db.contents(page), expected);
    EXPECT_TRUE(db.stored_contents(page).empty()) << "no page write may have happened yet";

    db.crash();
    ASSERT_FALSE(db.start());
    EXPECT_EQ(db.contents(page), expected);
    EXPECT_EQ(db.report.records_redone, 4u);
    EXPECT_EQ(db.report.winners, std::vector<TxnId>{txn}) << "END was not durable, so recovery writes it";
    EXPECT_TRUE(db.report.losers.empty());
    EXPECT_GT(db.report.next_txn_id, txn);
}

TEST(Recovery, StolenUncommittedPagesAreUndone) {
    WalDb db;
    db.frames = 1;  // any other page access evicts the one we dirty
    ASSERT_FALSE(db.start());
    const PageId page = db.create_page();
    const PageId other1 = db.create_page();
    const PageId other2 = db.create_page();
    const TxnId t1 = db.begin();
    const SlotId x = db.insert(t1, page, "committed");
    ASSERT_FALSE(db.txns->commit(t1));

    const TxnId t2 = db.begin();
    ASSERT_FALSE(db.txns->update(t2, page, x, bytes_of("uncommitted update")));
    db.insert(t2, page, "uncommitted insert");
    db.contents(other1);  // pushes the dirty page out of the pool
    db.contents(other2);
    EXPECT_EQ(db.stored_contents(page), tuples({{0, "uncommitted update"}, {1, "uncommitted insert"}}))
        << "the pool should have stolen the uncommitted page";
    EXPECT_EQ(count_records(db.durable_log(), t2, LogRecordType::insert_tuple), 1u)
        << "the WAL rule must force the log before the stolen page is written";

    db.crash();
    ASSERT_FALSE(db.start());
    EXPECT_EQ(db.contents(page), tuples({{0, "committed"}}));
    EXPECT_EQ(db.report.losers, std::vector<TxnId>{t2});
    EXPECT_EQ(db.report.records_undone, 2u);
}

TEST(Recovery, AbortRollsBackAndStaysRolledBack) {
    for (const bool flush_before_crash : {false, true}) {
        WalDb db;
        ASSERT_FALSE(db.start());
        const PageId page = db.create_page();
        const TxnId t1 = db.begin();
        const SlotId s0 = db.insert(t1, page, "zero");
        const SlotId s1 = db.insert(t1, page, "one");
        db.insert(t1, page, "two");
        ASSERT_FALSE(db.txns->commit(t1));
        const Tuples base = db.contents(page);

        const TxnId t2 = db.begin();
        ASSERT_FALSE(db.txns->update(t2, page, s0, bytes_of("ZERO!!")));
        ASSERT_FALSE(db.txns->erase(t2, page, s1));
        db.insert(t2, page, "new one");  // reuses slot 1
        db.insert(t2, page, "three");
        ASSERT_FALSE(db.txns->erase(t2, page, 2));
        ASSERT_FALSE(db.txns->abort(t2));
        EXPECT_EQ(db.contents(page), base);
        EXPECT_EQ(db.txns->active_transactions(), 0u);
        SlotId ignored = 0;
        EXPECT_EQ(db.txns->insert(t2, page, bytes_of("x"), ignored), StorageErrc::transaction_not_found);

        if (flush_before_crash) {
            ASSERT_FALSE(db.log->flush_all());
        }
        db.crash();
        ASSERT_FALSE(db.start());
        EXPECT_EQ(db.contents(page), base);
        EXPECT_TRUE(db.report.losers.empty() || !flush_before_crash);
        if (flush_before_crash) {
            EXPECT_EQ(db.report.records_undone, 0u) << "a finished rollback must not be repeated";
        }
    }
}

TEST(Recovery, CrashDuringRollbackResumesWithoutUndoingTwice) {
    WalDb db;
    db.log_options.buffer_size = kLogRecordHeaderSize;  // every record is its own log write
    ASSERT_FALSE(db.start());
    const PageId page = db.create_page();
    const TxnId t1 = db.begin();
    std::vector<SlotId> slots;
    for (int i = 0; i < 6; ++i) {
        slots.push_back(db.insert(t1, page, "base " + std::to_string(i)));
    }
    ASSERT_FALSE(db.txns->commit(t1));
    const Tuples base = db.contents(page);

    const TxnId t2 = db.begin();
    for (int i = 0; i < 6; ++i) {
        ASSERT_FALSE(db.txns->update(t2, page, slots[static_cast<std::size_t>(i)], bytes_of("t2 " + std::to_string(i))));
    }
    ASSERT_FALSE(db.log->flush_all());
    db.log_device.set_budget(3);  // ABORT, CLR 1 and CLR 2 reach the log; then the "disk" dies
    EXPECT_EQ(db.txns->abort(t2), StorageErrc::injected_io_error);
    db.crash();
    db.log_device.set_budget(-1);

    auto log = db.durable_log();
    EXPECT_EQ(count_records(log, t2, LogRecordType::abort), 1u);
    EXPECT_EQ(count_records(log, t2, LogRecordType::clr), 2u);

    ASSERT_FALSE(db.start());
    EXPECT_EQ(db.contents(page), base);
    EXPECT_EQ(db.report.losers, std::vector<TxnId>{t2});
    EXPECT_EQ(db.report.records_undone, 4u) << "the two CLRs before the crash cover two updates";
    ASSERT_FALSE(db.log->flush_all());
    log = db.durable_log();
    EXPECT_EQ(count_records(log, t2, LogRecordType::clr), 6u) << "one CLR per update, never more";
    EXPECT_EQ(count_records(log, t2, LogRecordType::end), 1u);
}

TEST(Recovery, CrashDuringRecoveryThenRecoverAgain) {
    WalDb db;
    db.log_options.buffer_size = kLogRecordHeaderSize;
    ASSERT_FALSE(db.start());
    const PageId page = db.create_page();
    const TxnId t1 = db.begin();
    for (int i = 0; i < 10; ++i) {
        db.insert(t1, page, "committed " + std::to_string(i));
    }
    ASSERT_FALSE(db.txns->commit(t1));
    const Tuples base = db.contents(page);
    const TxnId t2 = db.begin();
    for (SlotId s = 0; s < 10; ++s) {
        ASSERT_FALSE(db.txns->update(t2, page, s, bytes_of("loser " + std::to_string(s))));
    }
    ASSERT_FALSE(db.pool->flush_all());  // the losers' changes are on disk
    db.crash();

    // Four recoveries die partway (0 + 1 + 2 + 3 log writes: never enough for 10 CLRs + END).
    // Each one's durable CLRs are progress the next one must not repeat.
    std::size_t previous_clrs = 0;
    for (const std::int64_t budget : {0, 1, 2, 3}) {
        db.log_device.set_budget(budget);
        EXPECT_TRUE(db.start()) << "recovery should hit the dead log device (budget " << budget << ")";
        db.crash();
        const std::size_t clrs = count_records(db.durable_log(), t2, LogRecordType::clr);
        EXPECT_GE(clrs, previous_clrs);
        previous_clrs = clrs;
    }
    EXPECT_GT(previous_clrs, 0u);
    db.log_device.set_budget(-1);
    ASSERT_FALSE(db.start());
    EXPECT_EQ(db.contents(page), base);
    ASSERT_FALSE(db.log->flush_all());
    EXPECT_EQ(count_records(db.durable_log(), t2, LogRecordType::clr), 10u);
}

TEST(Recovery, IsIdempotentAcrossRepeatedCrashes) {
    WalDb db;
    db.frames = 3;
    ASSERT_FALSE(db.start());
    std::vector<PageId> pages;
    for (int i = 0; i < 4; ++i) {
        pages.push_back(db.create_page());
    }
    const TxnId winner = db.begin();
    for (const PageId page : pages) {
        db.insert(winner, page, "winner");
    }
    ASSERT_FALSE(db.txns->commit(winner));
    const TxnId loser = db.begin();
    for (const PageId page : pages) {
        db.insert(loser, page, "loser");
        ASSERT_FALSE(db.txns->update(loser, page, 0, bytes_of("winner overwritten")));
    }
    db.crash();

    std::vector<Tuples> first;
    for (int round = 0; round < 4; ++round) {
        ASSERT_FALSE(db.start());
        std::vector<Tuples> now;
        for (const PageId page : pages) {
            now.push_back(db.contents(page));
        }
        if (round == 0) {
            first = now;
            EXPECT_EQ(db.report.losers, std::vector<TxnId>{loser});
        } else {
            EXPECT_EQ(now, first) << "round " << round;
            EXPECT_TRUE(db.report.losers.empty());
            EXPECT_EQ(db.report.records_undone, 0u);
        }
        db.crash();  // without flushing any page recovery touched
    }
    for (const Tuples& page : first) {
        EXPECT_EQ(page, tuples({{0, "winner"}}));
    }
}

TEST(Recovery, CheckpointBoundsAnalysisAndKeepsLosers) {
    WalDb db;
    ASSERT_FALSE(db.start());
    const PageId page = db.create_page();
    const PageId page2 = db.create_page();
    const TxnId t1 = db.begin();
    db.insert(t1, page, "t1");
    ASSERT_FALSE(db.txns->commit(t1));
    const TxnId t2 = db.begin();
    db.insert(t2, page, "t2 before checkpoint");

    ASSERT_FALSE(db.txns->checkpoint());
    const Lsn checkpoint = db.log->master_checkpoint();
    ASSERT_NE(checkpoint, kInvalidLsn);

    db.insert(t2, page2, "t2 after checkpoint");
    const TxnId t3 = db.begin();
    db.insert(t3, page2, "t3");
    ASSERT_FALSE(db.txns->commit(t3));
    const std::size_t total_records = db.durable_log().size();
    db.crash();

    ASSERT_FALSE(db.start());
    EXPECT_EQ(db.report.checkpoint_lsn, checkpoint);
    EXPECT_LT(db.report.records_analyzed, total_records);
    EXPECT_LE(db.report.redo_start, checkpoint) << "redo must reach back to the dirty pages' recLSNs";
    EXPECT_EQ(db.report.losers, std::vector<TxnId>{t2});
    EXPECT_EQ(db.contents(page), tuples({{0, "t1"}}));
    EXPECT_EQ(db.contents(page2), tuples({{1, "t3"}}));
    EXPECT_GT(db.report.next_txn_id, t3);
}

TEST(Recovery, TransactionIdsNeverRepeat) {
    WalDb db;
    ASSERT_FALSE(db.start());
    TxnId last = 0;
    for (int i = 0; i < 5; ++i) {
        last = db.begin();
        ASSERT_FALSE(db.txns->commit(last));
    }
    ASSERT_FALSE(db.txns->checkpoint());  // every BEGIN is now before the analysis start
    db.crash();
    ASSERT_FALSE(db.start());
    EXPECT_EQ(db.report.next_txn_id, last + 1);
    EXPECT_GT(db.begin(), last);
}

TEST(Recovery, RedoSkipsChangesAlreadyOnDisk) {
    WalDb db;
    ASSERT_FALSE(db.start());
    const PageId page = db.create_page();
    const TxnId t1 = db.begin();
    db.insert(t1, page, "a");
    db.insert(t1, page, "b");
    ASSERT_FALSE(db.txns->commit(t1));
    ASSERT_FALSE(db.pool->flush_all());
    const TxnId t2 = db.begin();
    db.insert(t2, page, "c");
    ASSERT_FALSE(db.txns->commit(t2));
    db.crash();
    ASSERT_FALSE(db.start());
    EXPECT_EQ(db.report.redo_skipped, 2u);
    EXPECT_EQ(db.report.records_redone, 1u);
    EXPECT_EQ(db.contents(page), tuples({{0, "a"}, {1, "b"}, {2, "c"}}));
}

// ----------------------------------------------------------------------------------------------
// Randomized: many transactions, small pool, random checkpoints/flushes, random kills.
// ----------------------------------------------------------------------------------------------

std::vector<std::byte> random_payload(std::mt19937_64& rng) {
    std::vector<std::byte> out(1 + rng() % 180);
    for (std::byte& b : out) {
        b = static_cast<std::byte>(rng() & 0xFFu);
    }
    return out;
}

TEST(Recovery, RandomWorkloadWithKillsMatchesCommittedState) {
    for (std::uint64_t seed = 1; seed <= 4; ++seed) {
        std::mt19937_64 rng(seed);
        WalDb db;
        db.frames = 5;
        db.log_options.buffer_size = 2048;
        ASSERT_FALSE(db.start());

        constexpr std::size_t kGroups = 4;  // each open transaction owns one group of pages
        std::vector<std::vector<PageId>> groups(kGroups);
        std::map<PageId, Tuples> committed;
        for (auto& group : groups) {
            for (int i = 0; i < 2; ++i) {
                group.push_back(db.create_page());
                committed[group.back()] = {};
            }
        }
        struct Open {
            TxnId txn;
            std::map<PageId, Tuples> working;
        };
        std::map<std::size_t, Open> open;
        int kills = 0;

        const auto verify = [&] {
            for (const auto& [page, expected] : committed) {
                ASSERT_EQ(db.contents(page), expected) << "seed " << seed << " page " << page;
            }
        };

        for (int step = 0; step < 2500; ++step) {
            const std::uint64_t roll = rng() % 100;
            const std::size_t group = rng() % kGroups;
            if (roll < 2) {
                db.crash();
                ASSERT_FALSE(db.start());
                open.clear();
                ++kills;
                ASSERT_NO_FATAL_FAILURE(verify());
                if (rng() % 3 == 0) {  // die again right after recovery
                    db.crash();
                    ASSERT_FALSE(db.start());
                    ASSERT_NO_FATAL_FAILURE(verify());
                }
            } else if (roll < 4) {
                ASSERT_FALSE(db.txns->checkpoint());
            } else if (roll < 6) {
                ASSERT_FALSE(db.pool->flush_page(groups[rng() % kGroups][rng() % 2]));
            } else if (!open.contains(group)) {
                Open txn{db.begin(), {}};
                for (const PageId page : groups[group]) {
                    txn.working[page] = committed[page];
                }
                open.emplace(group, std::move(txn));
            } else {
                Open& txn = open.at(group);
                const PageId page = groups[group][rng() % 2];
                Tuples& model = txn.working[page];
                if (roll < 12) {
                    ASSERT_FALSE(db.txns->commit(txn.txn));
                    for (auto& [p, tuples] : txn.working) {
                        committed[p] = tuples;
                    }
                    open.erase(group);
                } else if (roll < 16) {
                    ASSERT_FALSE(db.txns->abort(txn.txn));
                    open.erase(group);
                } else if (roll < 50 || model.empty()) {
                    const auto payload = random_payload(rng);
                    SlotId slot = 0;
                    const std::error_code ec = db.txns->insert(txn.txn, page, payload, slot);
                    if (ec == StorageErrc::out_of_space) {
                        continue;
                    }
                    ASSERT_FALSE(ec) << ec.message();
                    ASSERT_FALSE(model.contains(slot));
                    model[slot] = payload;
                } else {
                    auto it = model.begin();
                    std::advance(it, static_cast<std::ptrdiff_t>(rng() % model.size()));
                    if (roll < 75) {
                        const auto payload = random_payload(rng);
                        const std::error_code ec = db.txns->update(txn.txn, page, it->first, payload);
                        if (ec == StorageErrc::out_of_space) {
                            continue;
                        }
                        ASSERT_FALSE(ec) << ec.message();
                        it->second = payload;
                    } else {
                        ASSERT_FALSE(db.txns->erase(txn.txn, page, it->first));
                        model.erase(it);
                    }
                }
            }
        }
        db.crash();
        ASSERT_FALSE(db.start());
        ASSERT_NO_FATAL_FAILURE(verify());
        EXPECT_GT(kills, 20) << "seed " << seed;
        EXPECT_GT(db.pool->stats().evictions + db.store.writes(), 0u);
    }
}

// ----------------------------------------------------------------------------------------------
// Concurrent transactions (one thread per page set) with checkpoints racing them, then a kill.
// ----------------------------------------------------------------------------------------------

TEST(Recovery, ConcurrentTransactionsThenKill) {
    constexpr int kThreads = 4;
    WalDb db;
    db.frames = 6;
    db.log_options.buffer_size = 4096;
    ASSERT_FALSE(db.start());
    std::vector<std::vector<PageId>> pages(kThreads);
    for (auto& set : pages) {
        set.push_back(db.create_page());
        set.push_back(db.create_page());
    }
    std::vector<std::map<PageId, Tuples>> committed(kThreads);
    std::atomic<bool> done{false};

    std::thread checkpointer([&] {
        while (!done.load()) {
            ASSERT_FALSE(db.txns->checkpoint());
            std::this_thread::yield();
        }
    });
    std::vector<std::thread> workers;
    for (int t = 0; t < kThreads; ++t) {
        workers.emplace_back([&, t] {
            std::mt19937_64 rng(static_cast<std::uint64_t>(t) + 77);
            auto& mine = committed[static_cast<std::size_t>(t)];
            for (const PageId page : pages[static_cast<std::size_t>(t)]) {
                mine[page] = {};
            }
            for (int i = 0; i < 120; ++i) {
                TxnId txn = 0;
                ASSERT_FALSE(db.txns->begin(txn));
                auto working = mine;
                for (int op = 0; op < 4; ++op) {
                    const PageId page = pages[static_cast<std::size_t>(t)][rng() % 2];
                    Tuples& model = working[page];
                    if (model.empty() || rng() % 2 == 0) {
                        const auto payload = random_payload(rng);
                        SlotId slot = 0;
                        const std::error_code ec = db.txns->insert(txn, page, payload, slot);
                        if (ec == StorageErrc::out_of_space) {
                            continue;
                        }
                        ASSERT_FALSE(ec) << ec.message();
                        model[slot] = payload;
                    } else {
                        auto it = model.begin();
                        std::advance(it, static_cast<std::ptrdiff_t>(rng() % model.size()));
                        ASSERT_FALSE(db.txns->erase(txn, page, it->first));
                        model.erase(it);
                    }
                }
                if (rng() % 5 == 0) {
                    ASSERT_FALSE(db.txns->abort(txn));
                } else {
                    ASSERT_FALSE(db.txns->commit(txn));
                    mine = working;
                }
            }
        });
    }
    for (auto& worker : workers) {
        worker.join();
    }
    done = true;
    checkpointer.join();

    db.crash();
    ASSERT_FALSE(db.start());
    for (int t = 0; t < kThreads; ++t) {
        for (const auto& [page, expected] : committed[static_cast<std::size_t>(t)]) {
            EXPECT_EQ(db.contents(page), expected) << "thread " << t << " page " << page;
        }
    }
    EXPECT_GT(db.report.records_analyzed, 0u);
}

}  // namespace
}  // namespace blackbox::storage
