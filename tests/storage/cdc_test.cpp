#include "blackbox/storage/cdc.hpp"

#include "wal_test_support.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <iterator>
#include <map>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace blackbox::storage {
namespace {

using testing::bytes_of;
using testing::WalDb;
using namespace std::chrono_literals;

std::unique_ptr<CdcReader> open_reader(LogManager& log, CdcReaderOptions options = {}) {
    std::error_code ec;
    auto reader = CdcReader::open(log, options, ec);
    EXPECT_FALSE(ec) << ec.message();
    return reader;
}

/// Every transaction committed at or after `start`, read in one go.
std::vector<CommittedTransaction> read_all(LogManager& log, Lsn start = kInvalidLsn, std::size_t budget = 64u << 20) {
    CdcReaderOptions options;
    options.start_lsn = start;
    options.max_buffered_bytes = budget;
    auto reader = open_reader(log, options);
    std::vector<CommittedTransaction> out;
    if (reader) {
        EXPECT_FALSE(reader->poll(out));
        EXPECT_EQ(reader->position(), log.durable_end());
    }
    return out;
}

using RowModel = std::map<std::pair<PageId, SlotId>, std::vector<std::byte>>;

/// Applies a change stream to a model of the table, checking each change against it.
void apply(RowModel& model, const std::vector<CommittedTransaction>& events) {
    for (const CommittedTransaction& txn : events) {
        for (const RowChange& change : txn.changes) {
            const auto key = std::make_pair(change.page, change.slot);
            switch (change.kind) {
                case RowChangeKind::insert:
                    EXPECT_EQ(model.count(key), 0u) << "insert into a live slot";
                    model[key] = change.after;
                    break;
                case RowChangeKind::update:
                    EXPECT_EQ(model[key], change.before) << "update before-image mismatch";
                    model[key] = change.after;
                    break;
                case RowChangeKind::erase:
                    EXPECT_EQ(model[key], change.before) << "delete before-image mismatch";
                    model.erase(key);
                    break;
            }
        }
    }
}

RowModel model_of(WalDb& db, const std::vector<PageId>& pages) {
    RowModel model;
    for (const PageId page : pages) {
        for (auto& [slot, payload] : db.contents(page)) {
            model[{page, slot}] = payload;
        }
    }
    return model;
}

// ----------------------------------------------------------------------------------------------
// Reader semantics
// ----------------------------------------------------------------------------------------------

TEST(CdcReader, EmitsCommittedRowChangesWithImagesInOrder) {
    WalDb db;
    ASSERT_FALSE(db.start());
    const PageId page = db.create_page();

    const TxnId t1 = db.begin();
    const SlotId a = db.insert(t1, page, "alpha");
    const SlotId b = db.insert(t1, page, "beta");
    ASSERT_FALSE(db.txns->update(t1, page, a, bytes_of("ALPHA")));
    ASSERT_FALSE(db.txns->erase(t1, page, b));
    ASSERT_FALSE(db.txns->commit(t1));
    const TxnId t2 = db.begin();
    const SlotId c = db.insert(t2, page, "gamma");
    ASSERT_FALSE(db.txns->commit(t2));

    const auto events = read_all(*db.log);
    ASSERT_EQ(events.size(), 2u);
    EXPECT_EQ(events[0].txn, t1);
    ASSERT_EQ(events[0].changes.size(), 4u);
    const auto& ch = events[0].changes;
    EXPECT_EQ(ch[0].kind, RowChangeKind::insert);
    EXPECT_EQ(ch[0].slot, a);
    EXPECT_EQ(ch[0].after, bytes_of("alpha"));
    EXPECT_TRUE(ch[0].before.empty());
    EXPECT_EQ(ch[1].kind, RowChangeKind::insert);
    EXPECT_EQ(ch[1].after, bytes_of("beta"));
    EXPECT_EQ(ch[2].kind, RowChangeKind::update);
    EXPECT_EQ(ch[2].before, bytes_of("alpha"));
    EXPECT_EQ(ch[2].after, bytes_of("ALPHA"));
    EXPECT_EQ(ch[3].kind, RowChangeKind::erase);
    EXPECT_EQ(ch[3].slot, b);
    EXPECT_EQ(ch[3].before, bytes_of("beta"));
    for (std::size_t i = 0; i < ch.size(); ++i) {
        EXPECT_EQ(ch[i].page, page);
        if (i > 0) {
            EXPECT_LT(ch[i - 1].lsn, ch[i].lsn);
        }
    }
    EXPECT_LT(ch.back().lsn, events[0].commit_lsn);
    EXPECT_GT(events[0].end_lsn, events[0].commit_lsn);

    EXPECT_EQ(events[1].txn, t2);
    ASSERT_EQ(events[1].changes.size(), 1u);
    EXPECT_EQ(events[1].changes[0].slot, c);
    EXPECT_LT(events[0].end_lsn, events[1].commit_lsn);

    // The commit record really sits at commit_lsn.
    LogRecord commit;
    Lsn next = 0;
    ASSERT_FALSE(db.log->read(events[1].commit_lsn, commit, &next));
    EXPECT_EQ(commit.type, LogRecordType::commit);
    EXPECT_EQ(next, events[1].end_lsn);
}

TEST(CdcReader, NothingIsEmittedBeforeTheCommitIsDurable) {
    WalDb db;
    ASSERT_FALSE(db.start());
    const PageId page = db.create_page();
    auto reader = open_reader(*db.log);
    std::vector<CommittedTransaction> out;

    const TxnId txn = db.begin();
    db.insert(txn, page, "pending");
    ASSERT_FALSE(reader->poll(out));
    EXPECT_TRUE(out.empty());
    EXPECT_EQ(reader->position(), kFirstLsn) << "buffered records are invisible";

    ASSERT_FALSE(db.log->flush_all());  // durable but uncommitted
    ASSERT_FALSE(reader->poll(out));
    EXPECT_TRUE(out.empty());
    EXPECT_EQ(reader->stats().open_transactions, 1u);
    EXPECT_GT(reader->stats().buffered_bytes, 0u);

    ASSERT_FALSE(db.txns->commit(txn));
    ASSERT_FALSE(reader->poll(out));
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0].changes.size(), 1u);
    EXPECT_EQ(reader->stats().open_transactions, 0u);
    EXPECT_EQ(reader->stats().buffered_bytes, 0u);
    EXPECT_EQ(reader->stats().chain_rebuilds, 0u);
}

TEST(CdcReader, AbortedTransactionsAreNeverEmitted) {
    WalDb db;
    ASSERT_FALSE(db.start());
    const PageId page = db.create_page();
    const TxnId keep = db.begin();
    const SlotId slot = db.insert(keep, page, "keep");
    ASSERT_FALSE(db.txns->commit(keep));

    const TxnId doomed = db.begin();
    db.insert(doomed, page, "doomed");
    ASSERT_FALSE(db.txns->update(doomed, page, slot, bytes_of("clobbered")));
    ASSERT_FALSE(db.txns->abort(doomed));
    ASSERT_FALSE(db.log->flush_all());

    auto reader = open_reader(*db.log);
    std::vector<CommittedTransaction> out;
    ASSERT_FALSE(reader->poll(out));
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0].txn, keep);
    EXPECT_EQ(reader->stats().transactions_discarded, 1u);
    EXPECT_EQ(reader->stats().open_transactions, 0u);
    EXPECT_EQ(reader->stats().buffered_bytes, 0u);
}

TEST(CdcReader, CrashLosersAreDroppedAndWinnersEmittedOnce) {
    WalDb db;
    ASSERT_FALSE(db.start());
    const PageId page = db.create_page();
    const TxnId winner = db.begin();
    db.insert(winner, page, "winner");
    ASSERT_FALSE(db.txns->commit(winner));  // its END is still only buffered
    const TxnId loser = db.begin();
    db.insert(loser, page, "loser");
    ASSERT_FALSE(db.log->flush(db.log->next_lsn() - 1));
    db.crash();
    ASSERT_FALSE(db.start());  // recovery writes CLRs + END for the loser

    const auto events = read_all(*db.log);
    ASSERT_EQ(events.size(), 1u);
    EXPECT_EQ(events[0].txn, winner);
    EXPECT_EQ(db.report.losers, std::vector<TxnId>{loser});

    RowModel model;
    apply(model, events);
    EXPECT_EQ(model, model_of(db, {page}));
}

/// Interleaved transactions over several pages; `pages` receives the pages used.
void interleaved_workload(WalDb& db, std::uint64_t seed, int steps, std::vector<PageId>& pages) {
    std::mt19937_64 rng(seed);
    pages.clear();
    for (int i = 0; i < 3; ++i) {
        pages.push_back(db.create_page());
    }
    struct Live {
        TxnId txn{0};
        std::vector<SlotId> mine;  // slots this transaction inserted
    };
    std::map<PageId, Live> live;  // at most one open transaction per page
    for (int step = 0; step < steps; ++step) {
        const PageId page = pages[rng() % pages.size()];
        Live& state = live[page];
        if (state.txn == 0) {
            state.txn = db.begin();
            state.mine.clear();
            continue;
        }
        const auto dice = rng() % 10;
        if (dice < 4 || state.mine.empty()) {
            state.mine.push_back(db.insert(state.txn, page, "row-" + std::to_string(step)));
        } else if (dice < 6) {
            ASSERT_FALSE(db.txns->update(state.txn, page, state.mine[rng() % state.mine.size()],
                                         bytes_of("upd-" + std::to_string(step))));
        } else if (dice < 7) {
            const std::size_t at = rng() % state.mine.size();
            ASSERT_FALSE(db.txns->erase(state.txn, page, state.mine[at]));
            state.mine.erase(state.mine.begin() + static_cast<std::ptrdiff_t>(at));
        } else if (dice < 9) {
            ASSERT_FALSE(db.txns->commit(state.txn));
            state.txn = 0;
        } else {
            ASSERT_FALSE(db.txns->abort(state.txn));
            state.txn = 0;
        }
    }
    for (auto& [page, state] : live) {
        if (state.txn != 0) {
            ASSERT_FALSE(db.txns->commit(state.txn));
        }
    }
    ASSERT_FALSE(db.log->flush_all());
}

std::vector<PageId> run_workload(WalDb& db, std::uint64_t seed, int steps) {
    std::vector<PageId> pages;
    interleaved_workload(db, seed, steps, pages);
    EXPECT_FALSE(::testing::Test::HasFatalFailure());
    return pages;
}

TEST(CdcReader, StreamReplaysToTheTableContents) {
    WalDb db;
    ASSERT_FALSE(db.start());
    const auto pages = run_workload(db, 7, 400);
    ASSERT_FALSE(HasFatalFailure());
    const auto events = read_all(*db.log);
    EXPECT_GT(events.size(), 20u);
    for (std::size_t i = 1; i < events.size(); ++i) {
        EXPECT_LT(events[i - 1].commit_lsn, events[i].commit_lsn);
    }
    RowModel model;
    apply(model, events);
    EXPECT_EQ(model, model_of(db, pages));
}

TEST(CdcReader, ResumingAtAnyRecordBoundaryIsExactlyOnce) {
    WalDb db;
    ASSERT_FALSE(db.start());
    run_workload(db, 11, 250);
    ASSERT_FALSE(HasFatalFailure());
    const auto reference = read_all(*db.log);
    ASSERT_FALSE(reference.empty());

    std::uint64_t rebuilds = 0;
    for (const LogRecord& record : db.durable_log()) {
        CdcReaderOptions options;
        options.start_lsn = record.lsn;
        auto reader = open_reader(*db.log, options);
        ASSERT_NE(reader, nullptr);
        std::vector<CommittedTransaction> got;
        ASSERT_FALSE(reader->poll(got));
        std::vector<CommittedTransaction> expected;
        std::copy_if(reference.begin(), reference.end(), std::back_inserter(expected),
                     [&](const CommittedTransaction& t) { return t.commit_lsn >= record.lsn; });
        ASSERT_EQ(got, expected) << "resume at LSN " << record.lsn;
        rebuilds += reader->stats().chain_rebuilds;
    }
    EXPECT_GT(rebuilds, 0u) << "mid-transaction resumes must rebuild from the prev_lsn chain";
}

TEST(CdcReader, BoundedPollsResumeExactly) {
    WalDb db;
    ASSERT_FALSE(db.start());
    run_workload(db, 3, 200);
    ASSERT_FALSE(HasFatalFailure());
    const auto reference = read_all(*db.log);

    std::vector<CommittedTransaction> incremental;
    auto reader = open_reader(*db.log);
    std::vector<CommittedTransaction> restarted;
    Lsn position = kInvalidLsn;
    for (;;) {
        std::vector<CommittedTransaction> one;
        ASSERT_FALSE(reader->poll(one, 1));
        if (one.empty()) {
            break;
        }
        ASSERT_EQ(one.size(), 1u);
        EXPECT_EQ(reader->position(), one[0].end_lsn) << "a bounded poll stops right after the commit";
        incremental.push_back(one[0]);

        // A fresh reader per step, resuming from the saved position, sees the same next event.
        CdcReaderOptions options;
        options.start_lsn = position;
        auto fresh = open_reader(*db.log, options);
        std::vector<CommittedTransaction> next;
        ASSERT_FALSE(fresh->poll(next, 1));
        ASSERT_EQ(next.size(), 1u);
        restarted.push_back(next[0]);
        position = fresh->position();
    }
    EXPECT_EQ(incremental, reference);
    EXPECT_EQ(restarted, reference);
}

TEST(CdcReader, SpillingBoundsMemoryWithoutLosingChanges) {
    WalDb db;
    ASSERT_FALSE(db.start());
    const PageId big_page = db.create_page();
    const PageId small_page = db.create_page();
    const TxnId big = db.begin();
    for (int i = 0; i < 60; ++i) {
        db.insert(big, big_page, std::string(60, static_cast<char>('a' + i % 26)));
        if (i % 10 == 0) {
            const TxnId small = db.begin();
            db.insert(small, small_page, "small-" + std::to_string(i));
            ASSERT_FALSE(db.txns->commit(small));
        }
    }
    ASSERT_FALSE(db.txns->commit(big));

    const auto reference = read_all(*db.log);
    constexpr std::size_t kBudget = 2048;
    CdcReaderOptions options;
    options.max_buffered_bytes = kBudget;
    options.read_chunk = 128;  // also exercises records straddling read chunks
    auto reader = open_reader(*db.log, options);
    std::vector<CommittedTransaction> got;
    while (reader->lag_bytes() > 0) {
        ASSERT_FALSE(reader->poll(got, 1));
        EXPECT_LE(reader->stats().buffered_bytes, kBudget);
    }
    EXPECT_EQ(got, reference);
    EXPECT_GE(reader->stats().spills, 1u);
    EXPECT_GE(reader->stats().chain_rebuilds, 1u);
}

TEST(CdcReader, RejectsStartsThatAreNotDurableRecordBoundaries) {
    WalDb db;
    ASSERT_FALSE(db.start());
    const PageId page = db.create_page();
    const TxnId txn = db.begin();
    db.insert(txn, page, "x");
    ASSERT_FALSE(db.txns->commit(txn));

    std::error_code ec;
    CdcReaderOptions options;
    options.start_lsn = kFirstLsn + 8;  // inside the BEGIN record
    EXPECT_EQ(CdcReader::open(*db.log, options, ec), nullptr);
    EXPECT_EQ(ec, StorageErrc::invalid_lsn);
    options.start_lsn = db.log->durable_end() + 64;
    EXPECT_EQ(CdcReader::open(*db.log, options, ec), nullptr);
    EXPECT_EQ(ec, StorageErrc::invalid_lsn);
    options.start_lsn = 5;
    EXPECT_EQ(CdcReader::open(*db.log, options, ec), nullptr);
    EXPECT_EQ(ec, StorageErrc::invalid_lsn);
    options = {};
    options.read_chunk = 8;
    EXPECT_EQ(CdcReader::open(*db.log, options, ec), nullptr);
    EXPECT_EQ(ec, StorageErrc::invalid_argument);
}

TEST(CdcReader, StartAtEndSeesOnlyNewCommitsIncludingInFlightOnes) {
    WalDb db;
    ASSERT_FALSE(db.start());
    const PageId page = db.create_page();
    const TxnId old_txn = db.begin();
    db.insert(old_txn, page, "old");
    ASSERT_FALSE(db.txns->commit(old_txn));
    const TxnId in_flight = db.begin();
    db.insert(in_flight, page, "began-before");
    ASSERT_FALSE(db.log->flush_all());

    CdcReaderOptions options;
    options.start_at_end = true;
    auto reader = open_reader(*db.log, options);
    db.insert(in_flight, page, "after");
    ASSERT_FALSE(db.txns->commit(in_flight));

    std::vector<CommittedTransaction> out;
    ASSERT_FALSE(reader->poll(out));
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0].txn, in_flight);
    ASSERT_EQ(out[0].changes.size(), 2u) << "changes from before the start are rebuilt from the log";
    EXPECT_EQ(out[0].changes[0].after, bytes_of("began-before"));
    EXPECT_EQ(out[0].changes[1].after, bytes_of("after"));
}

// ----------------------------------------------------------------------------------------------
// Event encoding
// ----------------------------------------------------------------------------------------------

TEST(CdcEvent, RoundTripsAndDetectsEveryCorruption) {
    WalDb db;
    ASSERT_FALSE(db.start());
    run_workload(db, 5, 80);
    ASSERT_FALSE(HasFatalFailure());
    const auto events = read_all(*db.log);
    ASSERT_FALSE(events.empty());

    std::vector<std::byte> stream;
    for (const auto& event : events) {
        const std::size_t before = stream.size();
        encode_cdc_event(event, stream);
        EXPECT_EQ(stream.size() - before, cdc_event_size(event));
    }
    std::vector<CommittedTransaction> decoded;
    std::size_t at = 0;
    while (at < stream.size()) {
        CommittedTransaction event;
        std::size_t used = 0;
        ASSERT_FALSE(decode_cdc_event(std::span(stream).subspan(at), event, used));
        decoded.push_back(std::move(event));
        at += used;
    }
    EXPECT_EQ(decoded, events);

    std::vector<std::byte> one;
    encode_cdc_event(events.front(), one);
    for (std::size_t i = 0; i < one.size(); ++i) {
        auto bad = one;
        bad[i] ^= std::byte{0x5A};
        CommittedTransaction out;
        std::size_t used = 0;
        EXPECT_EQ(decode_cdc_event(bad, out, used), StorageErrc::log_corrupt) << "flipped byte " << i;
    }
    for (std::size_t len = 0; len < one.size(); ++len) {
        CommittedTransaction out;
        std::size_t used = 0;
        EXPECT_EQ(decode_cdc_event(std::span(one).first(len), out, used), StorageErrc::log_corrupt);
    }
}

// ----------------------------------------------------------------------------------------------
// Engine
// ----------------------------------------------------------------------------------------------

class Collector {
public:
    CdcSink sink() {
        return [this](const CommittedTransaction& txn) {
            const std::lock_guard lock(mutex_);
            events_.push_back(txn);
            return std::error_code{};
        };
    }
    std::vector<CommittedTransaction> events() const {
        const std::lock_guard lock(mutex_);
        return events_;
    }

private:
    mutable std::mutex mutex_;
    std::vector<CommittedTransaction> events_;
};

std::unique_ptr<CdcEngine> start_engine(LogManager& log, CdcSink sink, CdcEngineOptions options = {}) {
    std::error_code ec;
    auto engine = CdcEngine::start(log, std::move(sink), options, ec);
    EXPECT_FALSE(ec) << ec.message();
    return engine;
}

TEST(CdcEngine, TailsConcurrentWritersLive) {
    WalDb db;
    db.frames = 32;
    ASSERT_FALSE(db.start());
    constexpr int kThreads = 4;
    constexpr int kTxnsPerThread = 150;
    std::vector<PageId> pages;
    for (int i = 0; i < kThreads; ++i) {
        pages.push_back(db.create_page());
    }
    Collector collector;
    auto engine = start_engine(*db.log, collector.sink());

    std::vector<std::thread> writers;
    std::atomic<int> failures{0};
    for (int t = 0; t < kThreads; ++t) {
        writers.emplace_back([&, t] {
            std::mt19937_64 rng(static_cast<std::uint64_t>(t) + 100);
            const PageId page = pages[static_cast<std::size_t>(t)];
            std::vector<SlotId> live;
            for (int n = 0; n < kTxnsPerThread; ++n) {
                TxnId txn = 0;
                if (db.txns->begin(txn)) {
                    ++failures;
                    return;
                }
                std::vector<SlotId> staged = live;
                for (int op = 0; op < 3; ++op) {
                    const auto dice = rng() % 3;
                    const std::string text = "t" + std::to_string(t) + "-" + std::to_string(n) + "-" + std::to_string(op);
                    if (dice == 0 || staged.empty() || staged.size() < 4) {
                        SlotId slot = 0;
                        if (staged.size() >= 24 || db.txns->insert(txn, page, bytes_of(text), slot)) {
                            continue;
                        }
                        staged.push_back(slot);
                    } else if (dice == 1) {
                        if (db.txns->update(txn, page, staged[rng() % staged.size()], bytes_of(text))) {
                            ++failures;
                        }
                    } else {
                        const std::size_t at = rng() % staged.size();
                        if (db.txns->erase(txn, page, staged[at])) {
                            ++failures;
                        }
                        staged.erase(staged.begin() + static_cast<std::ptrdiff_t>(at));
                    }
                }
                if (rng() % 5 == 0) {
                    if (db.txns->abort(txn)) {
                        ++failures;
                    }
                } else if (db.txns->commit(txn)) {
                    ++failures;
                } else {
                    live = std::move(staged);
                }
            }
        });
    }
    for (auto& writer : writers) {
        writer.join();
    }
    ASSERT_EQ(failures.load(), 0);
    ASSERT_FALSE(db.log->flush_all());
    ASSERT_TRUE(engine->wait_for_position(db.log->durable_end(), 30s));
    EXPECT_FALSE(engine->error());
    EXPECT_EQ(engine->lag_bytes(), 0u);

    const auto events = collector.events();
    EXPECT_EQ(events, read_all(*db.log)) << "live tailing matches a cold scan";
    RowModel model;
    apply(model, events);
    EXPECT_EQ(model, model_of(db, pages));
    EXPECT_GT(engine->stats().transactions_discarded, 0u);
    engine->stop();
}

TEST(CdcEngine, StalledSinkNeverBlocksCommits) {
    WalDb db;
    ASSERT_FALSE(db.start());
    const PageId page = db.create_page();

    std::mutex gate_mutex;
    std::condition_variable gate;
    bool open = false;
    std::atomic<int> delivered{0};
    const auto release = [&] {
        {
            const std::lock_guard lock(gate_mutex);
            open = true;
        }
        gate.notify_all();
    };
    // Declared after the engine, so it is destroyed first: an early ASSERT return opens the
    // gate before the engine's destructor joins its (otherwise wedged) thread.
    struct Opener {
        const decltype(release)& fn;
        ~Opener() { fn(); }
    };
    std::unique_ptr<CdcEngine> engine;
    const Opener opener{release};
    engine = start_engine(*db.log, [&](const CommittedTransaction&) {
        std::unique_lock lock(gate_mutex);
        gate.wait(lock, [&] { return open; });
        ++delivered;
        return std::error_code{};
    });

    // The sink is wedged on the very first transaction; commits must keep completing.
    constexpr int kCommits = 200;
    const std::uint64_t flushes_before = db.log->stats().flushes;
    for (int i = 0; i < kCommits; ++i) {
        const TxnId txn = db.begin();
        const SlotId slot = db.insert(txn, page, "r" + std::to_string(i % 10));
        ASSERT_FALSE(db.txns->commit(txn));
        const TxnId undo = db.begin();
        ASSERT_FALSE(db.txns->erase(undo, page, slot));
        ASSERT_FALSE(db.txns->commit(undo));
    }
    EXPECT_EQ(delivered.load(), 0);
    EXPECT_GT(engine->lag_bytes(), 0u);
    EXPECT_EQ(db.log->stats().flushes - flushes_before, static_cast<std::uint64_t>(2 * kCommits))
        << "every commit made its own flush; none waited on CDC";

    release();
    ASSERT_FALSE(db.log->flush_all());
    ASSERT_TRUE(engine->wait_for_position(db.log->durable_end(), 30s));
    EXPECT_EQ(delivered.load(), 2 * kCommits);
}

TEST(CdcEngine, SinkFailureStopsAtTheFailedTransactionForRedelivery) {
    WalDb db;
    ASSERT_FALSE(db.start());
    const PageId page = db.create_page();
    for (int i = 0; i < 6; ++i) {
        const TxnId txn = db.begin();
        db.insert(txn, page, "row" + std::to_string(i));
        ASSERT_FALSE(db.txns->commit(txn));
    }
    ASSERT_FALSE(db.log->flush_all());
    const auto reference = read_all(*db.log);
    ASSERT_EQ(reference.size(), 6u);

    std::vector<CommittedTransaction> first;
    auto engine = start_engine(*db.log, [&](const CommittedTransaction& txn) {
        if (first.size() == 2) {
            return make_error_code(StorageErrc::injected_io_error);
        }
        first.push_back(txn);
        return std::error_code{};
    });
    EXPECT_FALSE(engine->wait_for_position(db.log->durable_end(), 10s));
    EXPECT_EQ(engine->error(), StorageErrc::injected_io_error);
    EXPECT_EQ(engine->position(), reference[2].commit_lsn);
    engine->stop();

    Collector rest;
    CdcEngineOptions options;
    options.reader.start_lsn = engine->position();
    auto resumed = start_engine(*db.log, rest.sink(), options);
    ASSERT_TRUE(resumed->wait_for_position(db.log->durable_end(), 10s));
    auto all = first;
    const auto tail = rest.events();
    all.insert(all.end(), tail.begin(), tail.end());
    EXPECT_EQ(all, reference);
}

TEST(CdcEngine, FlushesWakeTheEngineAndStopIsPrompt) {
    WalDb db;
    ASSERT_FALSE(db.start());
    const PageId page = db.create_page();
    Collector collector;
    CdcEngineOptions options;
    options.idle_wait = std::chrono::milliseconds(60'000);  // only a notification can wake it in time
    auto engine = start_engine(*db.log, collector.sink(), options);
    std::this_thread::sleep_for(50ms);  // let it park

    for (int i = 0; i < 5; ++i) {
        const TxnId txn = db.begin();
        db.insert(txn, page, "wake" + std::to_string(i));
        ASSERT_FALSE(db.txns->commit(txn));
        const auto started = std::chrono::steady_clock::now();
        ASSERT_TRUE(engine->wait_for_position(db.log->durable_end(), 10s));
        EXPECT_LT(std::chrono::steady_clock::now() - started, 5s);
    }
    EXPECT_EQ(collector.events().size(), 5u);

    const auto stopping = std::chrono::steady_clock::now();
    engine->stop();
    EXPECT_LT(std::chrono::steady_clock::now() - stopping, 5s);
}

TEST(CdcEngine, RejectsBadOptions) {
    WalDb db;
    ASSERT_FALSE(db.start());
    std::error_code ec;
    EXPECT_EQ(CdcEngine::start(*db.log, CdcSink{}, {}, ec), nullptr);
    EXPECT_EQ(ec, StorageErrc::invalid_argument);
    CdcEngineOptions options;
    options.batch_transactions = 0;
    EXPECT_EQ(CdcEngine::start(*db.log, [](const CommittedTransaction&) { return std::error_code{}; }, options, ec),
              nullptr);
    EXPECT_EQ(ec, StorageErrc::invalid_argument);
}

TEST(LogManagerTail, WaitTimesOutAndHonoursCancel) {
    MemoryLogStorage storage;
    std::error_code ec;
    auto log = LogManager::open(storage, {}, ec);
    ASSERT_FALSE(ec);
    std::atomic<bool> cancel{false};
    EXPECT_FALSE(log->wait_durable_beyond(log->durable_end(), cancel, 20ms));
    EXPECT_TRUE(log->wait_durable_beyond(log->durable_end() - 1, cancel, 20ms));

    std::thread canceller([&] {
        std::this_thread::sleep_for(50ms);
        cancel.store(true);
        log->notify_tail_waiters();
    });
    const auto started = std::chrono::steady_clock::now();
    EXPECT_FALSE(log->wait_durable_beyond(log->durable_end(), cancel, 60s));
    EXPECT_LT(std::chrono::steady_clock::now() - started, 10s);
    canceller.join();
}

}  // namespace
}  // namespace blackbox::storage
