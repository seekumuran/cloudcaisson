// The isolation anomaly matrix, as deterministic interleavings of MVCC transactions.
//
//   anomaly                 snapshot      serializable
//   dirty read              prevented     prevented
//   non-repeatable read     prevented     prevented
//   read skew               prevented     prevented
//   lost update             prevented     prevented (write_conflict)
//   phantom (re-scan)       prevented     prevented
//   phantom-based decision  ALLOWED       prevented (serialization_failure)
//   write skew              ALLOWED       prevented (serialization_failure)
//   read-only anomaly       ALLOWED       prevented (serialization_failure)

#include "blackbox/storage/mvcc.hpp"

#include "stress_support.hpp"

#include <gtest/gtest.h>

#include <optional>

namespace blackbox::stress {
namespace {

using storage::IsolationLevel;
using storage::MvccOptions;
using storage::MvccStore;
using storage::MvccTransaction;
using storage::StorageErrc;

std::unique_ptr<MvccStore> open_store() {
    MvccOptions options;
    options.background_gc = false;
    std::unique_ptr<MvccStore> store;
    EXPECT_FALSE(MvccStore::open(options, store));
    return store;
}

std::optional<std::string> get(MvccTransaction& txn, const std::string& key) {
    std::vector<std::byte> value;
    const std::error_code ec = txn.get(bytes(key), value);
    if (ec == StorageErrc::key_not_found) {
        return std::nullopt;
    }
    EXPECT_FALSE(ec) << ec.message();
    return text(value);
}

int get_int(MvccTransaction& txn, const std::string& key) { return std::stoi(get(txn, key).value()); }

void set(MvccTransaction& txn, const std::string& key, int value) {
    ASSERT_FALSE(txn.put(bytes(key), bytes(std::to_string(value))));
}

void seed(MvccStore& store, std::initializer_list<std::pair<const char*, int>> values) {
    auto txn = store.begin();
    for (const auto& [key, value] : values) {
        set(*txn, key, value);
    }
    ASSERT_FALSE(txn->commit());
}

int count_range(MvccTransaction& txn, const std::string& from, const std::string& to) {
    int n = 0;
    EXPECT_FALSE(txn.scan(bytes(from), bytes(to), [&](auto, auto) {
        ++n;
        return true;
    }));
    return n;
}

class Anomalies : public ::testing::TestWithParam<IsolationLevel> {};

INSTANTIATE_TEST_SUITE_P(BothLevels, Anomalies,
                         ::testing::Values(IsolationLevel::snapshot, IsolationLevel::serializable),
                         [](const auto& param_info) {
                             return param_info.param == IsolationLevel::snapshot ? "Snapshot" : "Serializable";
                         });

TEST_P(Anomalies, NoDirtyRead) {
    auto store = open_store();
    seed(*store, {{"x", 1}});
    auto writer = store->begin(GetParam());
    set(*writer, "x", 99);
    auto reader = store->begin(GetParam());
    EXPECT_EQ(get_int(*reader, "x"), 1) << "uncommitted data must be invisible";
    writer->abort();
    EXPECT_EQ(get_int(*reader, "x"), 1);
}

TEST_P(Anomalies, NoNonRepeatableRead) {
    auto store = open_store();
    seed(*store, {{"x", 1}});
    auto reader = store->begin(GetParam());
    EXPECT_EQ(get_int(*reader, "x"), 1);
    auto writer = store->begin(GetParam());
    set(*writer, "x", 2);
    ASSERT_FALSE(writer->commit());
    EXPECT_EQ(get_int(*reader, "x"), 1) << "a re-read inside one transaction returns the same value";
    EXPECT_FALSE(reader->commit());
}

TEST_P(Anomalies, NoReadSkew) {
    auto store = open_store();
    seed(*store, {{"x", 50}, {"y", 50}});  // invariant: x + y == 100
    auto reader = store->begin(GetParam());
    const int x = get_int(*reader, "x");
    auto transfer = store->begin(GetParam());
    set(*transfer, "x", get_int(*transfer, "x") - 30);
    set(*transfer, "y", get_int(*transfer, "y") + 30);
    ASSERT_FALSE(transfer->commit());
    EXPECT_EQ(x + get_int(*reader, "y"), 100) << "reads come from one consistent snapshot";
}

TEST_P(Anomalies, NoLostUpdate) {
    auto store = open_store();
    seed(*store, {{"counter", 0}});
    auto a = store->begin(GetParam());
    auto b = store->begin(GetParam());
    set(*a, "counter", get_int(*a, "counter") + 1);
    set(*b, "counter", get_int(*b, "counter") + 1);
    ASSERT_FALSE(a->commit());
    EXPECT_EQ(b->commit(), StorageErrc::write_conflict) << "the second increment would overwrite the first";
    auto check = store->begin();
    EXPECT_EQ(get_int(*check, "counter"), 1);
}

TEST_P(Anomalies, NoPhantomOnRescan) {
    auto store = open_store();
    seed(*store, {{"emp:1", 1}, {"emp:2", 1}});
    auto reader = store->begin(GetParam());
    EXPECT_EQ(count_range(*reader, "emp:", "emp:~"), 2);
    auto inserter = store->begin(GetParam());
    set(*inserter, "emp:3", 1);
    ASSERT_FALSE(inserter->commit());
    EXPECT_EQ(count_range(*reader, "emp:", "emp:~"), 2) << "no phantom row inside the snapshot";
}

TEST_P(Anomalies, PhantomBasedDecision) {
    // "Add an employee only if there are fewer than 3" — two concurrent hirings.
    auto store = open_store();
    seed(*store, {{"emp:1", 1}, {"emp:2", 1}});
    auto a = store->begin(GetParam());
    auto b = store->begin(GetParam());
    ASSERT_LT(count_range(*a, "emp:", "emp:~"), 3);
    ASSERT_LT(count_range(*b, "emp:", "emp:~"), 3);
    set(*a, "emp:3a", 1);
    set(*b, "emp:3b", 1);
    ASSERT_FALSE(a->commit());
    const std::error_code second = b->commit();
    auto check = store->begin();
    if (GetParam() == IsolationLevel::snapshot) {
        EXPECT_FALSE(second) << "SI lets both commit: the predicate was violated";
        EXPECT_EQ(count_range(*check, "emp:", "emp:~"), 4);
    } else {
        EXPECT_EQ(second, StorageErrc::serialization_failure);
        EXPECT_EQ(count_range(*check, "emp:", "emp:~"), 3);
    }
}

TEST_P(Anomalies, WriteSkew) {
    auto store = open_store();
    seed(*store, {{"alice", 1}, {"bob", 1}});  // at least one doctor must stay on call
    auto a = store->begin(GetParam());
    auto b = store->begin(GetParam());
    ASSERT_EQ(get_int(*a, "alice") + get_int(*a, "bob"), 2);
    ASSERT_EQ(get_int(*b, "alice") + get_int(*b, "bob"), 2);
    set(*a, "alice", 0);
    set(*b, "bob", 0);
    ASSERT_FALSE(a->commit());
    const std::error_code second = b->commit();
    auto check = store->begin();
    const int on_call = get_int(*check, "alice") + get_int(*check, "bob");
    if (GetParam() == IsolationLevel::snapshot) {
        EXPECT_FALSE(second);
        EXPECT_EQ(on_call, 0) << "SI permits write skew";
    } else {
        EXPECT_EQ(second, StorageErrc::serialization_failure);
        EXPECT_EQ(on_call, 1);
    }
}

TEST_P(Anomalies, ReadOnlyTransactionAnomaly) {
    // Fekete, O'Neil & O'Neil (2004). Checking X, savings Y. T2 withdraws 10 from savings
    // with an overdraft penalty of 1 if X + Y would go negative; T1 deposits 20 into
    // checking; read-only T3 reports both balances.
    auto store = open_store();
    seed(*store, {{"X", 0}, {"Y", 0}});
    auto t2 = store->begin(GetParam());
    const int x = get_int(*t2, "X");
    const int y = get_int(*t2, "Y");
    auto t1 = store->begin(GetParam());
    set(*t1, "X", get_int(*t1, "X") + 20);
    ASSERT_FALSE(t1->commit());
    auto t3 = store->begin(GetParam());
    const int seen_x = get_int(*t3, "X");
    const int seen_y = get_int(*t3, "Y");
    ASSERT_FALSE(t3->commit()) << "read-only transactions always commit";
    set(*t2, "Y", x + y - 10 < 0 ? y - 11 : y - 10);
    const std::error_code t2_result = t2->commit();
    EXPECT_EQ(seen_x, 20);
    EXPECT_EQ(seen_y, 0);
    if (GetParam() == IsolationLevel::snapshot) {
        // T3 saw T1 but not T2, so T1 < T3 < T2; but T2 charged the penalty as if T1 had not
        // happened, so T2 < T1. No serial order explains it.
        EXPECT_FALSE(t2_result);
        auto check = store->begin();
        EXPECT_EQ(get_int(*check, "Y"), -11);
    } else {
        EXPECT_EQ(t2_result, StorageErrc::serialization_failure) << "T2 read X, which T1 changed";
    }
}

}  // namespace
}  // namespace blackbox::stress
