// bb-saga SagaLog: framing, replay, torn tails, corruption and checkpoint generations.

#include "blackbox/saga/saga_log.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <string>
#include <vector>

namespace blackbox::saga {
namespace {

using storage::lsm::MemoryFileSystem;

SagaEvent start_event(const std::string& id, std::uint32_t steps = 2) {
    SagaEvent e;
    e.type = EventType::saga_started;
    e.saga_id = id;
    e.time = 1;
    e.definition = "def";
    e.step_count = steps;
    return e;
}

SagaEvent attempt(const std::string& id, std::uint32_t step, std::uint32_t n) {
    SagaEvent e;
    e.type = EventType::step_started;
    e.saga_id = id;
    e.time = 2;
    e.step = step;
    e.attempt = n;
    return e;
}

SagaEvent success(const std::string& id, std::uint32_t step, std::uint32_t next) {
    SagaEvent e;
    e.type = EventType::step_succeeded;
    e.saga_id = id;
    e.time = 3;
    e.step = step;
    e.next = next;
    e.data = {{"step" + std::to_string(step), "done"}};
    return e;
}

std::vector<std::string> files(MemoryFileSystem& fs) {
    std::vector<std::string> names;
    EXPECT_FALSE(fs.list(names));
    std::sort(names.begin(), names.end());
    return names;
}

std::uint64_t file_size(MemoryFileSystem& fs, const std::string& name) {
    std::shared_ptr<storage::LogStorage> f;
    EXPECT_FALSE(fs.open(name, false, f));
    std::uint64_t size = 0;
    EXPECT_FALSE(f->size(size));
    return size;
}

TEST(SagaLogTest, EmptyThenReplay) {
    MemoryFileSystem fs;
    SagaMap state;
    {
        std::unique_ptr<SagaLog> log;
        ASSERT_FALSE(SagaLog::open(fs, {}, log, state));
        EXPECT_TRUE(state.empty());
        EXPECT_EQ(log->stats().generation, 1u);
        const std::vector<SagaEvent> batch1{start_event("a"), start_event("b")};
        ASSERT_FALSE(log->append(batch1));
        const std::vector<SagaEvent> batch2{attempt("a", 0, 1), success("a", 0, 1)};
        ASSERT_FALSE(log->append(batch2));
        EXPECT_EQ(log->stats().events, 4u);
        EXPECT_EQ(log->stats().records, 2u);
    }
    EXPECT_EQ(files(fs), (std::vector<std::string>{"saga-00000000000000000001.log"}));
    std::unique_ptr<SagaLog> log;
    ASSERT_FALSE(SagaLog::open(fs, {}, log, state));
    ASSERT_EQ(state.size(), 2u);
    EXPECT_EQ(state.at("a").current, 1u);
    EXPECT_EQ(state.at("a").data.at("step0"), "done");
    EXPECT_EQ(state.at("b").version, 1u);
    EXPECT_EQ(log->stats().replayed_events, 4u);
    EXPECT_EQ(log->stats().truncated_tail, 0u);
}

TEST(SagaLogTest, TornTailIsTruncatedAtEveryByte) {
    MemoryFileSystem fs;
    SagaMap state;
    std::uint64_t full = 0;
    std::uint64_t after_first = 0;
    {
        std::unique_ptr<SagaLog> log;
        ASSERT_FALSE(SagaLog::open(fs, {}, log, state));
        const std::vector<SagaEvent> b1{start_event("a")};
        ASSERT_FALSE(log->append(b1));
        after_first = log->stats().file_bytes;
        const std::vector<SagaEvent> b2{attempt("a", 0, 1), success("a", 0, 1)};
        ASSERT_FALSE(log->append(b2));
        full = log->stats().file_bytes;
    }
    const std::string name = "saga-00000000000000000001.log";
    std::shared_ptr<storage::LogStorage> f;
    ASSERT_FALSE(fs.open(name, false, f));
    std::vector<std::byte> bytes(full);
    std::size_t read = 0;
    ASSERT_FALSE(f->read_at(0, bytes, read));
    f.reset();

    // Cutting the second record anywhere recovers exactly the first batch (it is atomic).
    for (std::uint64_t cut = after_first; cut < full; ++cut) {
        MemoryFileSystem copy;
        std::shared_ptr<storage::LogStorage> g;
        ASSERT_FALSE(copy.open(name, true, g));
        ASSERT_FALSE(g->write_at(0, std::span(bytes).first(cut)));
        g.reset();
        std::unique_ptr<SagaLog> log;
        SagaMap recovered;
        ASSERT_FALSE(SagaLog::open(copy, {}, log, recovered)) << cut;
        ASSERT_EQ(recovered.size(), 1u);
        EXPECT_EQ(recovered.at("a").version, 1u) << cut;
        EXPECT_EQ(log->stats().truncated_tail, cut - after_first);
        EXPECT_EQ(file_size(copy, name), after_first);
        // The log keeps working after the truncation.
        const std::vector<SagaEvent> again{attempt("a", 0, 1)};
        ASSERT_FALSE(log->append(again));
    }
}

TEST(SagaLogTest, FlippedByteInTailRecordIsDropped) {
    MemoryFileSystem fs;
    SagaMap state;
    std::uint64_t after_first = 0;
    {
        std::unique_ptr<SagaLog> log;
        ASSERT_FALSE(SagaLog::open(fs, {}, log, state));
        const std::vector<SagaEvent> b1{start_event("a")};
        ASSERT_FALSE(log->append(b1));
        after_first = log->stats().file_bytes;
        const std::vector<SagaEvent> b2{attempt("a", 0, 1)};
        ASSERT_FALSE(log->append(b2));
    }
    std::shared_ptr<storage::LogStorage> f;
    ASSERT_FALSE(fs.open("saga-00000000000000000001.log", false, f));
    const std::byte junk{0x5A};
    ASSERT_FALSE(f->write_at(after_first + 12, std::span(&junk, 1)));
    f.reset();
    std::unique_ptr<SagaLog> log;
    ASSERT_FALSE(SagaLog::open(fs, {}, log, state));
    EXPECT_EQ(state.at("a").version, 1u);
    EXPECT_GT(log->stats().truncated_tail, 0u);
}

TEST(SagaLogTest, CorruptHeaderAndInconsistentRecordsFail) {
    {
        MemoryFileSystem fs;
        SagaMap state;
        {
            std::unique_ptr<SagaLog> log;
            ASSERT_FALSE(SagaLog::open(fs, {}, log, state));
        }
        std::shared_ptr<storage::LogStorage> f;
        ASSERT_FALSE(fs.open("saga-00000000000000000001.log", false, f));
        const std::byte junk{0};
        ASSERT_FALSE(f->write_at(3, std::span(&junk, 1)));
        f.reset();
        std::unique_ptr<SagaLog> log;
        EXPECT_EQ(SagaLog::open(fs, {}, log, state), SagaErrc::log_corrupt);
    }
    {
        // A checksummed record that does not apply (an attempt for an unknown saga) is not a
        // torn write: open() refuses instead of silently dropping it and everything after.
        MemoryFileSystem fs;
        SagaMap state;
        {
            std::unique_ptr<SagaLog> log;
            ASSERT_FALSE(SagaLog::open(fs, {}, log, state));
            const std::vector<SagaEvent> bad{attempt("ghost", 0, 1)};
            ASSERT_FALSE(log->append(bad));
        }
        std::unique_ptr<SagaLog> log;
        EXPECT_EQ(SagaLog::open(fs, {}, log, state), SagaErrc::log_corrupt);
    }
}

TEST(SagaLogTest, CheckpointStartsNewGenerationAndCleansUp) {
    MemoryFileSystem fs;
    SagaMap state;
    SagaLogOptions options;
    options.checkpoint_bytes = 200;
    {
        std::unique_ptr<SagaLog> log;
        ASSERT_FALSE(SagaLog::open(fs, options, log, state));
        EXPECT_FALSE(log->should_checkpoint());
        SagaInstance a;
        ASSERT_FALSE(apply_event(a, start_event("a")));
        for (std::uint32_t i = 0; i < 2; ++i) {
            const std::vector<SagaEvent> batch{attempt("a", i, 1), success("a", i, i + 1 < 2 ? i + 1 : kNoStep)};
            for (const SagaEvent& e : batch) {
                ASSERT_FALSE(apply_event(a, e));
            }
            if (i == 0) {
                const std::vector<SagaEvent> s{start_event("a")};
                ASSERT_FALSE(log->append(s));
            }
            ASSERT_FALSE(log->append(batch));
        }
        EXPECT_TRUE(log->should_checkpoint());
        state = {{"a", a}};
        ASSERT_FALSE(log->checkpoint(state));
        EXPECT_EQ(log->stats().generation, 2u);
        EXPECT_EQ(log->stats().checkpoints, 1u);
        EXPECT_EQ(log->stats().file_bytes, file_size(fs, "saga-00000000000000000002.log"));
        // Events after the checkpoint land in the new generation.
        SagaEvent done;
        done.type = EventType::saga_completed;
        done.saga_id = "a";
        done.time = 9;
        ASSERT_FALSE(log->append(std::span(&done, 1)));
    }
    EXPECT_EQ(files(fs), (std::vector<std::string>{"saga-00000000000000000002.log"}));
    SagaMap recovered;
    std::unique_ptr<SagaLog> log;
    ASSERT_FALSE(SagaLog::open(fs, options, log, recovered));
    ASSERT_EQ(recovered.size(), 1u);
    EXPECT_EQ(recovered.at("a").status, SagaStatus::completed);
    EXPECT_EQ(log->stats().replayed_events, 1u);
}

TEST(SagaLogTest, CrashDuringCheckpointLeavesAUsableLog) {
    MemoryFileSystem fs;
    SagaMap state;
    {
        std::unique_ptr<SagaLog> log;
        ASSERT_FALSE(SagaLog::open(fs, {}, log, state));
        const std::vector<SagaEvent> b{start_event("a")};
        ASSERT_FALSE(log->append(b));
    }
    // Crash before the rename: a stray .tmp next to generation 1.
    {
        std::shared_ptr<storage::LogStorage> tmp;
        ASSERT_FALSE(fs.open("saga-00000000000000000002.log.tmp", true, tmp));
        const std::byte junk{1};
        ASSERT_FALSE(tmp->write_at(0, std::span(&junk, 1)));
    }
    {
        std::unique_ptr<SagaLog> log;
        ASSERT_FALSE(SagaLog::open(fs, {}, log, state));
        EXPECT_EQ(state.size(), 1u);
        EXPECT_EQ(log->stats().generation, 1u);
    }
    EXPECT_EQ(files(fs), (std::vector<std::string>{"saga-00000000000000000001.log"}));

    // Crash after the rename but before removing the old generation: the newer one wins.
    {
        std::unique_ptr<SagaLog> log;
        ASSERT_FALSE(SagaLog::open(fs, {}, log, state));
        SagaMap snapshot = state;
        ASSERT_FALSE(log->checkpoint(snapshot));
    }
    auto copy = fs.snapshot();
    {
        std::shared_ptr<storage::LogStorage> old;
        ASSERT_FALSE(copy->open("saga-00000000000000000001.log", true, old));
        const std::vector<std::byte> stale(24, std::byte{0});
        ASSERT_FALSE(old->write_at(0, stale));
    }
    std::unique_ptr<SagaLog> log;
    SagaMap recovered;
    ASSERT_FALSE(SagaLog::open(*copy, {}, log, recovered));
    EXPECT_EQ(recovered.size(), 1u);
    EXPECT_EQ(log->stats().generation, 2u);
    EXPECT_EQ(files(*copy), (std::vector<std::string>{"saga-00000000000000000002.log"}));
}

TEST(SagaLogTest, WriteFailureIsSticky) {
    MemoryFileSystem fs;
    SagaMap state;
    std::unique_ptr<SagaLog> log;
    ASSERT_FALSE(SagaLog::open(fs, {}, log, state));
    fs.set_write_budget(0);
    const std::vector<SagaEvent> b{start_event("a")};
    const std::error_code ec = log->append(b);
    ASSERT_TRUE(ec);
    fs.set_write_budget(-1);
    EXPECT_EQ(log->append(b), ec);
    EXPECT_EQ(log->checkpoint({}), ec);
}

}  // namespace
}  // namespace blackbox::saga
