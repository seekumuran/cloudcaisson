#include "blackbox/storage/log_manager.hpp"
#include "blackbox/storage/page_store.hpp"
#include "blackbox/storage/slotted_page.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <set>
#include <thread>
#include <vector>

namespace blackbox::storage {
namespace {

std::unique_ptr<LogManager> open_ok(LogStorage& storage, LogManagerOptions options = {}) {
    std::error_code ec;
    auto log = LogManager::open(storage, options, ec);
    EXPECT_FALSE(ec) << ec.message();
    return log;
}

LogRecord tuple_record(TxnId txn, std::size_t size) {
    return LogRecord::make_insert(txn, 2, 0, std::vector<std::byte>(size, static_cast<std::byte>(txn & 0xFFu)));
}

std::uint64_t storage_size(MemoryLogStorage& storage) {
    std::uint64_t size = 0;
    EXPECT_FALSE(storage.size(size));
    return size;
}

TEST(LogManager, FreshLogHasHeader) {
    MemoryLogStorage storage;
    auto log = open_ok(storage);
    const auto bytes = storage.contents();
    ASSERT_EQ(bytes.size(), kLogHeaderSize);
    EXPECT_EQ(std::memcmp(bytes.data(), "BBXWAL01", 8), 0);
    EXPECT_EQ(log->next_lsn(), kFirstLsn);
    EXPECT_EQ(log->durable_end(), kFirstLsn);
    EXPECT_EQ(log->master_checkpoint(), kInvalidLsn);
    EXPECT_FALSE(log->flush_all());
}

TEST(LogManager, LsnsAreByteOffsetsAndFlushMakesThemDurable) {
    MemoryLogStorage storage;
    auto log = open_ok(storage);
    std::vector<LogRecord> records;
    Lsn expected = kFirstLsn;
    for (TxnId t = 1; t <= 5; ++t) {
        LogRecord record = tuple_record(t, 10 * t);
        ASSERT_FALSE(log->append(record));
        EXPECT_EQ(record.lsn, expected);
        expected += record.encoded_size();
        records.push_back(record);
    }
    EXPECT_EQ(log->next_lsn(), expected);
    EXPECT_EQ(storage_size(storage), kLogHeaderSize) << "appends must stay buffered";

    ASSERT_FALSE(log->flush(records[2].lsn));
    EXPECT_GT(log->durable_end(), records[2].lsn);
    EXPECT_EQ(storage_size(storage), expected) << "a flush writes the whole buffer";
    EXPECT_EQ(log->flush(expected), StorageErrc::invalid_lsn);
    EXPECT_EQ(log->flush(3), StorageErrc::invalid_lsn);

    for (const LogRecord& record : records) {
        LogRecord read;
        Lsn next = 0;
        ASSERT_FALSE(log->read(record.lsn, read, &next));
        EXPECT_EQ(read, record);
        EXPECT_EQ(next, record.lsn + record.encoded_size());
    }
}

TEST(LogManager, ReadFlushesBufferedRecords) {
    MemoryLogStorage storage;
    auto log = open_ok(storage);
    LogRecord record = tuple_record(1, 30);
    ASSERT_FALSE(log->append(record));
    LogRecord read;
    ASSERT_FALSE(log->read(record.lsn, read));
    EXPECT_EQ(read, record);
    EXPECT_GT(log->durable_end(), record.lsn);
    EXPECT_EQ(log->read(log->next_lsn(), read), StorageErrc::invalid_lsn);
}

TEST(LogManager, FullBufferFlushesSequentially) {
    MemoryLogStorage storage;
    LogManagerOptions options;
    options.buffer_size = 512;
    auto log = open_ok(storage, options);
    std::vector<LogRecord> records;
    for (TxnId t = 1; t <= 100; ++t) {
        LogRecord record = tuple_record(t, 100);
        ASSERT_FALSE(log->append(record));
        records.push_back(record);
    }
    EXPECT_GE(log->stats().flushes, 20u);
    // A record bigger than the buffer still goes through.
    LogRecord big = tuple_record(101, 4000);
    ASSERT_FALSE(log->append(big));
    records.push_back(big);
    ASSERT_FALSE(log->flush_all());
    EXPECT_EQ(storage_size(storage), log->next_lsn());
    for (const LogRecord& record : records) {
        LogRecord read;
        ASSERT_FALSE(log->read(record.lsn, read));
        EXPECT_EQ(read, record);
    }
}

TEST(LogManager, ReopenFindsTheEndAndKeepsTheMasterCheckpoint) {
    MemoryLogStorage storage;
    Lsn end = 0;
    Lsn checkpoint = 0;
    {
        auto log = open_ok(storage);
        for (TxnId t = 1; t <= 4; ++t) {
            LogRecord record = tuple_record(t, 20);
            ASSERT_FALSE(log->append(record));
        }
        LogRecord ck = LogRecord::make_checkpoint({}, {}, 5);
        ASSERT_FALSE(log->append(ck));
        EXPECT_EQ(log->set_master_checkpoint(ck.lsn), StorageErrc::invalid_lsn) << "not durable yet";
        ASSERT_FALSE(log->flush(ck.lsn));
        ASSERT_FALSE(log->set_master_checkpoint(ck.lsn));
        checkpoint = ck.lsn;
        end = log->next_lsn();
    }
    auto log = open_ok(storage);
    EXPECT_EQ(log->next_lsn(), end);
    EXPECT_EQ(log->durable_end(), end);
    EXPECT_EQ(log->master_checkpoint(), checkpoint);
    EXPECT_EQ(log->stats().truncated_tail, 0u);
    LogRecord next = tuple_record(9, 5);
    ASSERT_FALSE(log->append(next));
    EXPECT_EQ(next.lsn, end);
}

TEST(LogManager, TornTailIsTruncated) {
    MemoryLogStorage storage;
    std::vector<Lsn> lsns;
    Lsn end = 0;
    {
        auto log = open_ok(storage);
        for (TxnId t = 1; t <= 3; ++t) {
            LogRecord record = tuple_record(t, 200);
            ASSERT_FALSE(log->append(record));
            lsns.push_back(record.lsn);
        }
        ASSERT_FALSE(log->flush_all());
        end = log->next_lsn();
    }
    // A crash mid-write: half of the last record reached the file.
    ASSERT_FALSE(storage.truncate(lsns[2] + 100));
    {
        auto log = open_ok(storage);
        EXPECT_EQ(log->next_lsn(), lsns[2]);
        EXPECT_EQ(log->stats().truncated_tail, 100u);
        EXPECT_EQ(storage_size(storage), lsns[2]);
    }
    // Garbage after the last record (e.g. preallocated or stale bytes).
    ASSERT_FALSE(storage.write_at(lsns[2], std::vector<std::byte>(300, std::byte{0xCD})));
    {
        auto log = open_ok(storage);
        EXPECT_EQ(log->next_lsn(), lsns[2]);
    }
    // A flipped bit inside record 2 ends the log after record 1.
    storage.set_byte(lsns[1] + 70, std::byte{0xFF});
    auto log = open_ok(storage);
    EXPECT_EQ(log->next_lsn(), lsns[1]);
    LogRecord read;
    EXPECT_FALSE(log->read(lsns[0], read));
    EXPECT_EQ(end, lsns[2] + read.encoded_size());
}

TEST(LogManager, RejectsForeignAndDamagedHeaders) {
    MemoryLogStorage storage;
    ASSERT_FALSE(storage.write_at(0, std::vector<std::byte>(64, std::byte{'x'})));
    std::error_code ec;
    EXPECT_EQ(LogManager::open(storage, {}, ec), nullptr);
    EXPECT_EQ(ec, StorageErrc::not_a_database);

    MemoryLogStorage damaged;
    open_ok(damaged);
    damaged.set_byte(17, std::byte{1});  // master checkpoint field, under the header CRC
    EXPECT_EQ(LogManager::open(damaged, {}, ec), nullptr);
    EXPECT_EQ(ec, StorageErrc::metadata_corrupt);
}

TEST(LogManager, SimulatedCrashLosesOnlyUnflushedRecords) {
    MemoryLogStorage storage;
    Lsn durable = 0;
    {
        auto log = open_ok(storage);
        LogRecord a = tuple_record(1, 10);
        ASSERT_FALSE(log->append(a));
        ASSERT_FALSE(log->flush(a.lsn));
        durable = log->next_lsn();
        LogRecord b = tuple_record(2, 10);
        ASSERT_FALSE(log->append(b));
        log->simulate_crash();
        EXPECT_EQ(log->append(b), StorageErrc::simulated_crash);
        EXPECT_EQ(log->flush_all(), StorageErrc::simulated_crash);
        LogRecord read;
        EXPECT_EQ(log->read(a.lsn, read), StorageErrc::simulated_crash);
    }
    auto log = open_ok(storage);
    EXPECT_EQ(log->next_lsn(), durable);
}

TEST(LogManager, StorageFailureIsSticky) {
    MemoryLogStorage storage;
    auto log = open_ok(storage);
    LogRecord a = tuple_record(1, 10);
    ASSERT_FALSE(log->append(a));
    storage.set_write_failure(true);
    EXPECT_EQ(log->flush_all(), StorageErrc::injected_io_error);
    storage.set_write_failure(false);
    EXPECT_EQ(log->flush_all(), StorageErrc::injected_io_error);
    LogRecord b = tuple_record(2, 10);
    EXPECT_EQ(log->append(b), StorageErrc::injected_io_error);
}

TEST(LogManager, GroupCommitSharesSyncs) {
    MemoryLogStorage storage;
    storage.set_sync_delay(std::chrono::microseconds(2000));
    auto log = open_ok(storage);
    constexpr int kThreads = 8;
    constexpr int kCommits = 25;
    std::vector<std::vector<Lsn>> lsns(kThreads);
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t] {
            for (int i = 0; i < kCommits; ++i) {
                LogRecord record = LogRecord::make_commit(static_cast<TxnId>(t * 1000 + i + 1));
                ASSERT_FALSE(log->append(record));
                ASSERT_FALSE(log->flush(record.lsn));
                ASSERT_GT(log->durable_end(), record.lsn);
                lsns[static_cast<std::size_t>(t)].push_back(record.lsn);
            }
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }
    const LogStats stats = log->stats();
    EXPECT_EQ(stats.records, static_cast<std::uint64_t>(kThreads * kCommits));
    ::testing::Test::RecordProperty("log_syncs", static_cast<int>(stats.flushes));
    EXPECT_LT(stats.flushes, static_cast<std::uint64_t>(kThreads * kCommits) / 2)
        << "concurrent committers should share log syncs";
    std::set<Lsn> unique;
    for (const auto& per_thread : lsns) {
        for (const Lsn lsn : per_thread) {
            LogRecord read;
            ASSERT_FALSE(log->read(lsn, read));
            EXPECT_EQ(read.type, LogRecordType::commit);
            EXPECT_TRUE(unique.insert(lsn).second);
        }
    }
}

TEST(LogManager, WriteBarrierEnforcesTheWalRule) {
    MemoryLogStorage storage;
    auto log = open_ok(storage);
    MemoryPageStore store;
    BufferPoolManager pool(store, 1);
    pool.set_write_barrier(&log->page_write_barrier());

    LogRecord record = tuple_record(1, 10);
    ASSERT_FALSE(log->append(record));
    PageId first = kInvalidPageId;
    {
        WritePageGuard guard;
        ASSERT_FALSE(pool.new_page(first, guard));
        SlottedPage::format(guard.mutable_data(), first).set_lsn(record.lsn);
    }
    EXPECT_EQ(log->durable_end(), kFirstLsn);
    PageId second = kInvalidPageId;
    WritePageGuard guard;
    ASSERT_FALSE(pool.new_page(second, guard));  // evicts `first`, which needs the log first
    EXPECT_GT(log->durable_end(), record.lsn);
    EXPECT_EQ(pool.stats().dirty_writebacks, 1u);
}

}  // namespace
}  // namespace blackbox::storage
