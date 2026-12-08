// Concurrent MVCC histories, checked afterwards against the definitions.
//
// Every transaction records what it read from the store (point reads and scan results, all
// taken before its first write) and what it wrote, with its read_ts and commit_ts. Values
// are unique, so every read identifies the write it saw. Then:
//
//   SI checker: every read equals the committed state at read_ts, and no two committed
//     writers with overlapping write sets ran concurrently (their (read_ts, commit_ts]
//     intervals overlap).
//   Serializability checker: replay committed writers in commit_ts order. Each writer's
//     reads must equal the state just before its commit_ts, and each read-only
//     transaction's reads the state at its read_ts. If so, commit order is an equivalent
//     serial order.

#include "blackbox/storage/mvcc.hpp"

#include "stress_support.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <barrier>
#include <iterator>
#include <map>
#include <optional>
#include <random>

namespace blackbox::stress {
namespace {

using storage::IsolationLevel;
using storage::MvccOptions;
using storage::MvccStore;
using storage::StorageErrc;
using storage::Timestamp;
using State = std::map<std::string, std::string>;

struct Recorded {
    Timestamp read_ts{0};
    Timestamp commit_ts{0};  // 0 = read-only
    std::vector<std::pair<std::string, std::optional<std::string>>> reads;
    struct Scan {
        std::string from;
        std::string to;
        State result;
    };
    std::vector<Scan> scans;
    std::map<std::string, std::optional<std::string>> writes;
};

class History {
public:
    void add(Recorded r) {
        const std::lock_guard lock(mutex_);
        committed_.push_back(std::move(r));
    }

    /// Committed state after every commit, indexed by commit_ts.
    void build(const State& initial, Timestamp initial_ts) {
        std::vector<const Recorded*> writers;
        for (const Recorded& r : committed_) {
            if (r.commit_ts != 0) {
                writers.push_back(&r);
            }
        }
        std::sort(writers.begin(), writers.end(), [](auto* a, auto* b) { return a->commit_ts < b->commit_ts; });
        states_.clear();
        states_.emplace(initial_ts, initial);
        State state = initial;
        for (const Recorded* w : writers) {
            for (const auto& [key, value] : w->writes) {
                if (value) {
                    state[key] = *value;
                } else {
                    state.erase(key);
                }
            }
            states_.emplace(w->commit_ts, state);
        }
        writers_ = std::move(writers);
    }

    [[nodiscard]] const State& state_at(Timestamp ts) const {
        auto it = states_.upper_bound(ts);
        return std::prev(it)->second;
    }

    [[nodiscard]] static bool reads_match(const Recorded& r, const State& state) {
        for (const auto& [key, value] : r.reads) {
            const auto it = state.find(key);
            const std::optional<std::string> expected =
                it == state.end() ? std::nullopt : std::optional<std::string>(it->second);
            if (expected != value) {
                return false;
            }
        }
        for (const auto& scan : r.scans) {
            const State expected(state.lower_bound(scan.from), state.upper_bound(scan.to));
            if (expected != scan.result) {
                return false;
            }
        }
        return true;
    }

    /// Number of transactions that violate Snapshot Isolation.
    [[nodiscard]] std::size_t si_violations() const {
        std::size_t bad = 0;
        for (const Recorded& r : committed_) {
            if (!(reads_match(r, state_at(r.read_ts)))) {
                ++bad;
            }
        }
        for (std::size_t i = 0; i < writers_.size(); ++i) {
            for (std::size_t j = i + 1; j < writers_.size(); ++j) {
                const Recorded& a = *writers_[i];
                const Recorded& b = *writers_[j];
                const bool concurrent = a.read_ts < b.commit_ts && b.read_ts < a.commit_ts;
                if (!concurrent) {
                    continue;
                }
                for (const auto& [key, value] : a.writes) {
                    if (b.writes.contains(key)) {
                        ++bad;  // two concurrent committed writers of one key: a lost update
                        break;
                    }
                }
            }
        }
        return bad;
    }

    /// Number of transactions whose reads are not explained by commit-order serial execution.
    [[nodiscard]] std::size_t serializability_violations() const {
        std::size_t bad = 0;
        for (const Recorded& r : committed_) {
            const Timestamp at = r.commit_ts != 0 ? r.commit_ts - 1 : r.read_ts;
            if (!(reads_match(r, state_at(at)))) {
                ++bad;
            }
        }
        return bad;
    }

    [[nodiscard]] std::size_t size() const { return committed_.size(); }

private:
    std::mutex mutex_;
    std::vector<Recorded> committed_;
    std::map<Timestamp, State> states_;
    std::vector<const Recorded*> writers_;
};

struct Fixture {
    std::unique_ptr<MvccStore> store;
    State initial;
    Timestamp initial_ts{0};
};

Fixture make_store(int keys) {
    Fixture f;
    MvccOptions options;
    options.gc_interval = std::chrono::milliseconds(1);  // GC races every history
    EXPECT_FALSE(MvccStore::open(options, f.store));
    auto txn = f.store->begin();
    for (int k = 0; k < keys; ++k) {
        const std::string key = "k" + std::to_string(k);
        EXPECT_FALSE(txn->put(bytes(key), bytes("init")));
        f.initial[key] = "init";
    }
    EXPECT_FALSE(txn->commit());
    f.initial_ts = txn->commit_ts();
    return f;
}

/// One random transaction: reads (and maybe a scan) first, then writes. Returns whether it
/// committed; conflicts are expected outcomes, anything else fails the test.
bool run_random_transaction(MvccStore& store, IsolationLevel level, std::mt19937_64& rng, int keys, int thread,
                            int seq, History& history) {
    auto txn = store.begin(level);
    Recorded r;
    r.read_ts = txn->read_ts();
    const auto key = [&] { return "k" + std::to_string(rng() % static_cast<std::uint64_t>(keys)); };
    const int reads = 1 + static_cast<int>(rng() % 3);
    for (int i = 0; i < reads; ++i) {
        const std::string k = key();
        std::vector<std::byte> value;
        const std::error_code ec = txn->get(bytes(k), value);
        EXPECT_TRUE(!ec || ec == StorageErrc::key_not_found) << ec.message();
        r.reads.emplace_back(k, ec ? std::nullopt : std::optional<std::string>(text(value)));
    }
    if (rng() % 3 == 0) {
        std::string from = key();
        std::string to = key();
        if (to < from) {
            std::swap(from, to);
        }
        Recorded::Scan scan{from, to, {}};
        EXPECT_FALSE(txn->scan(bytes(from), bytes(to), [&](auto k, auto v) {
            scan.result.emplace(text(k), text(v));
            return true;
        }));
        r.scans.push_back(std::move(scan));
    }
    const int writes = static_cast<int>(rng() % 3);
    for (int i = 0; i < writes; ++i) {
        const std::string k = key();
        std::error_code ec;
        if (rng() % 5 == 0) {
            ec = txn->erase(bytes(k));
            r.writes[k] = std::nullopt;
        } else {
            const std::string v = "t" + std::to_string(thread) + "." + std::to_string(seq) + "." + k;
            ec = txn->put(bytes(k), bytes(v));
            r.writes[k] = v;
        }
        if (ec) {
            EXPECT_EQ(ec, StorageErrc::write_conflict);
            return false;
        }
    }
    const std::error_code ec = txn->commit();
    if (ec) {
        EXPECT_TRUE(ec == StorageErrc::write_conflict || ec == StorageErrc::serialization_failure) << ec.message();
        return false;
    }
    r.commit_ts = r.writes.empty() ? 0 : txn->commit_ts();
    history.add(std::move(r));
    return true;
}

void random_histories(IsolationLevel level, std::size_t& si_bad, std::size_t& ser_bad, std::size_t& committed) {
    constexpr int kKeys = 8;
    Fixture f = make_store(kKeys);
    History history;
    std::atomic<std::uint64_t> commits{0};
    std::atomic<std::uint64_t> aborts{0};
    {
        const Watchdog watchdog("random MVCC histories", {{"commits", &commits}, {"aborts", &aborts}});
        run_threads(8, [&](int t) {
            std::mt19937_64 rng(static_cast<std::uint64_t>(t) * 7919 + static_cast<std::uint64_t>(level));
            for (int seq = 0; seq < 400 * scale(); ++seq) {
                if (run_random_transaction(*f.store, level, rng, kKeys, t, seq, history)) {
                    commits.fetch_add(1);
                } else {
                    aborts.fetch_add(1);
                }
            }
        });
    }
    history.build(f.initial, f.initial_ts);
    si_bad = history.si_violations();
    ser_bad = history.serializability_violations();
    committed = history.size();
    EXPECT_GT(aborts.load(), 0u) << "the workload should contend";
}

TEST(MvccHistories, SnapshotIsolationHistoriesSatisfySI) {
    std::size_t si_bad = 0;
    std::size_t ser_bad = 0;
    std::size_t committed = 0;
    random_histories(IsolationLevel::snapshot, si_bad, ser_bad, committed);
    EXPECT_EQ(si_bad, 0u) << "of " << committed << " committed transactions";
    // SI histories may be non-serializable; record how often, without asserting a rate.
    ::testing::Test::RecordProperty("si_non_serializable", static_cast<int>(ser_bad));
}

TEST(MvccHistories, SerializableHistoriesAreSerializable) {
    std::size_t si_bad = 0;
    std::size_t ser_bad = 0;
    std::size_t committed = 0;
    random_histories(IsolationLevel::serializable, si_bad, ser_bad, committed);
    EXPECT_EQ(ser_bad, 0u) << "of " << committed << " committed transactions";
    EXPECT_EQ(si_bad, 0u);
    EXPECT_GT(committed, 1000u);
}

/// Two threads in lock-step rounds: both read x and y, wait at a barrier (so they are
/// certainly concurrent), then each writes a different key. This is write skew every round.
void forced_write_skew(IsolationLevel level, int& both_committed, std::size_t& ser_bad) {
    Fixture f = make_store(2);
    History history;
    const int rounds = 150 * scale();
    std::barrier sync(2);
    std::atomic<std::uint64_t> round_counter{0};
    std::atomic<int> commits_this_round{0};
    both_committed = 0;
    {
        const Watchdog watchdog("forced write skew", {{"rounds", &round_counter}});
        run_threads(2, [&](int t) {
            for (int round = 0; round < rounds; ++round) {
                auto txn = f.store->begin(level);
                Recorded r;
                r.read_ts = txn->read_ts();
                for (const char* k : {"k0", "k1"}) {
                    std::vector<std::byte> value;
                    EXPECT_FALSE(txn->get(bytes(k), value));
                    r.reads.emplace_back(k, text(value));
                }
                sync.arrive_and_wait();  // both snapshots are taken before either commits
                const std::string key = t == 0 ? "k0" : "k1";
                const std::string value = "r" + std::to_string(round) + "t" + std::to_string(t);
                EXPECT_FALSE(txn->put(bytes(key), bytes(value)));
                r.writes[key] = value;
                const std::error_code ec = txn->commit();
                if (!ec) {
                    r.commit_ts = txn->commit_ts();
                    history.add(std::move(r));
                    commits_this_round.fetch_add(1);
                } else {
                    EXPECT_EQ(ec, StorageErrc::serialization_failure);
                }
                sync.arrive_and_wait();
                if (t == 0) {
                    if (commits_this_round.load() == 2) {
                        ++both_committed;
                    }
                    EXPECT_GE(commits_this_round.load(), 1) << "someone must win each round";
                    commits_this_round.store(0);
                    round_counter.fetch_add(1);
                }
                sync.arrive_and_wait();
            }
        });
    }
    history.build(f.initial, f.initial_ts);
    ser_bad = history.serializability_violations();
    EXPECT_EQ(history.si_violations(), 0u) << "write skew is legal under SI";
}

TEST(MvccHistories, ForcedWriteSkewIsCommittedUnderSIAndCaughtByTheChecker) {
    int both = 0;
    std::size_t ser_bad = 0;
    forced_write_skew(IsolationLevel::snapshot, both, ser_bad);
    EXPECT_EQ(both, 150 * scale()) << "under SI both writers commit every round";
    EXPECT_GE(ser_bad, static_cast<std::size_t>(150 * scale()))
        << "the serializability checker must flag every skewed round";
}

TEST(MvccHistories, ForcedWriteSkewIsRejectedUnderSerializable) {
    int both = 0;
    std::size_t ser_bad = 0;
    forced_write_skew(IsolationLevel::serializable, both, ser_bad);
    EXPECT_EQ(both, 0) << "exactly one writer per round may commit";
    EXPECT_EQ(ser_bad, 0u);
}

}  // namespace
}  // namespace blackbox::stress
