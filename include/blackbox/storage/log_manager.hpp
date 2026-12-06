#pragma once

// LogManager: the append-only write-ahead log.
//
// Records are assigned LSNs (byte offsets) and encoded into an in-memory log buffer under a
// short append mutex. flush(lsn) writes the buffer sequentially to the LogStorage and syncs
// it. The flusher swaps out the whole buffer under the append mutex and does the I/O outside
// it, so appenders never wait for the disk.
//
// Group commit is leader/follower. At most one flush runs at a time, and its caller is the
// leader. Callers that arrive while a flush runs wait on a condition variable. When the
// flush completes they all wake, and those whose LSN is now durable return at once. One of
// the rest becomes the next leader, and its flush carries every record appended in the
// meantime. Waiters never queue on a mutex that the previous leader could grab again first,
// so each sync covers as many commits as possible. A full buffer is flushed by the appender
// that filled it.
//
// Log file layout: a 32-byte header — magic "BBXWAL01", u32 version 1, u32 zero,
// u64 master checkpoint LSN, u32 CRC-32C of bytes [0, 24), u32 zero — followed by records
// (log_record.hpp) from kFirstLsn on. open() scans forward to the last record that decodes
// cleanly and truncates anything after it: a torn tail from a crash mid-write.
//
// After a storage write or sync error the log is failed: every later call returns the
// error, because what reached the storage is no longer known.
//
// Tailing (change data capture, cdc.hpp): readers may read bytes below durable_end()
// straight from the LogStorage, concurrently with appends and flushes, without taking any
// log mutex. wait_durable_beyond() blocks until the durable end moves; the flusher pays one
// atomic load per flush when nobody waits, and a notify when somebody does.

#include "blackbox/storage/buffer_pool.hpp"
#include "blackbox/storage/log_record.hpp"
#include "blackbox/storage/log_storage.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <system_error>
#include <vector>

namespace blackbox::storage {

struct LogManagerOptions {
    /// Bytes buffered before an append forces a flush.
    std::size_t buffer_size{64 * 1024};
};

struct LogStats {
    std::uint64_t records{0};
    std::uint64_t bytes{0};
    std::uint64_t flushes{0};          ///< Storage writes + syncs performed.
    std::uint64_t flush_requests{0};   ///< flush() calls that needed bytes not yet durable.
    std::uint64_t truncated_tail{0};   ///< Bytes of torn tail dropped by open().
};

class LogManager {
public:
    /// Opens the log on `storage`, writing a fresh header if it is empty. Returns null and
    /// sets `ec` (not_a_database, metadata_corrupt, or an I/O error) on failure.
    [[nodiscard]] static std::unique_ptr<LogManager> open(LogStorage& storage, const LogManagerOptions& options,
                                                          std::error_code& ec);
    /// Flushes buffered records unless the log failed or simulate_crash() was called.
    ~LogManager();
    LogManager(const LogManager&) = delete;
    LogManager& operator=(const LogManager&) = delete;

    /// Assigns `record.lsn` and buffers the record. Not durable until flushed.
    std::error_code append(LogRecord& record);
    /// Makes the record at `lsn`, and everything before it, durable.
    std::error_code flush(Lsn lsn);
    /// Makes everything appended so far durable.
    std::error_code flush_all();

    /// Reads the record at `lsn`, flushing first if it is still buffered. `next`, if given,
    /// receives the LSN that follows it.
    std::error_code read(Lsn lsn, LogRecord& out, Lsn* next = nullptr);

    /// LSN the next appended record will get (= end of the log).
    [[nodiscard]] Lsn next_lsn() const;
    /// Bytes before this offset are durable.
    [[nodiscard]] Lsn durable_end() const noexcept { return durable_end_.load(std::memory_order_acquire); }
    [[nodiscard]] Lsn master_checkpoint() const;
    /// Durably records `lsn` as the checkpoint recovery should start from.
    std::error_code set_master_checkpoint(Lsn lsn);

    /// Simulates the process dying: buffered records are discarded and every later call
    /// fails with simulated_crash. Durable bytes are untouched.
    void simulate_crash();

    /// Enforces the WAL rule for a buffer pool: before a SlottedPage (LSN in bytes [0, 8)) is
    /// written, the log is flushed up to that LSN.
    [[nodiscard]] PageWriteBarrier& page_write_barrier() noexcept { return barrier_; }

    /// The device under the log. Bytes in [kFirstLsn, durable_end()) are complete records
    /// that never change and may be read concurrently with every other call.
    [[nodiscard]] LogStorage& storage() const noexcept { return storage_; }
    /// Blocks until durable_end() > `lsn`, `cancel` is set, or `timeout` passes. Returns
    /// whether durable_end() > `lsn`. Never blocks a flush: the flusher only notifies.
    bool wait_durable_beyond(Lsn lsn, const std::atomic<bool>& cancel, std::chrono::milliseconds timeout);
    /// Wakes every wait_durable_beyond() caller so it re-checks its `cancel` flag.
    void notify_tail_waiters();

    [[nodiscard]] LogStats stats() const;

private:
    class Barrier final : public PageWriteBarrier {
    public:
        explicit Barrier(LogManager& log) noexcept : log_(log) {}
        std::error_code before_page_write(PageId page, ConstPageSpan data) override;

    private:
        LogManager& log_;
    };

    LogManager(LogStorage& storage, const LogManagerOptions& options);
    std::error_code load();
    std::error_code write_header(Lsn master);
    std::error_code flush_until(Lsn end);
    /// Waits until no flush runs and claims the flusher role. Returns false (with `done`
    /// telling why) if the log became durable through `end` or failed meanwhile.
    bool become_flusher(Lsn end, std::error_code& done);
    void release_flusher();
    std::error_code read_at(std::uint64_t offset, std::span<std::byte> out);

    LogStorage& storage_;
    std::size_t buffer_capacity_;
    Barrier barrier_{*this};

    mutable std::mutex append_mutex_;  // guards next_lsn_, buffer_, buffer_start_, failure_
    Lsn next_lsn_{kFirstLsn};
    Lsn buffer_start_{kFirstLsn};
    std::vector<std::byte> buffer_;
    std::error_code failure_;

    mutable std::mutex flush_mutex_;  // guards flushing_ and master_
    std::condition_variable flush_done_;
    bool flushing_{false};
    std::vector<std::byte> spare_;  // owned by the current flusher
    std::atomic<Lsn> durable_end_{kFirstLsn};
    Lsn master_{kInvalidLsn};

    // Tail waiters (wait_durable_beyond). Dekker handshake with the flusher: a waiter
    // increments tail_waiters_ then loads durable_end_; the flusher stores durable_end_ then
    // loads tail_waiters_ (all seq_cst), so at least one of them sees the other.
    std::mutex tail_mutex_;
    std::condition_variable tail_cv_;
    std::atomic<std::uint32_t> tail_waiters_{0};

    std::atomic<std::uint64_t> records_{0};
    std::atomic<std::uint64_t> bytes_{0};
    std::atomic<std::uint64_t> flushes_{0};
    std::atomic<std::uint64_t> flush_requests_{0};
    std::uint64_t truncated_tail_{0};
};

}  // namespace blackbox::storage
