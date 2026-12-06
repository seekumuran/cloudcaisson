#pragma once

// TransactionManager: logged tuple operations on SlottedPages, with commit, rollback and
// fuzzy checkpoints, on top of a LogManager and a BufferPoolManager.
//
// Every change follows the WAL protocol while holding the page's write latch:
//   1. apply the change to the page;
//   2. record the page's recovery LSN (the log tail, which is <= the record's LSN) if the page
//      was clean;
//   3. append the log record, chained to the transaction's previous record (prev_lsn);
//   4. stamp the page with the record's LSN.
// The buffer pool's write barrier (installed by the constructor) flushes the log up to a
// page's LSN before the page reaches the store, so a page on disk never runs ahead of the log.
// Commit appends COMMIT, forces the log through it, then appends END. Abort appends ABORT and
// undoes the transaction's changes newest-first. Each undo writes a CLR whose undo_next skips
// past the undone record, so a crash during rollback never undoes anything twice.
//
// Concurrency: different transactions may run on different threads; one transaction must not
// be used from two threads at once. There is no lock manager. Callers must keep concurrent
// transactions off each other's tuples, and must not let another transaction reuse space a
// live transaction freed, or that transaction's rollback can run out of room. The tests give
// each concurrent transaction its own pages.
//
// Pages are created with create_page(): allocated, formatted, written and synced right away,
// outside any transaction, so recovery can assume every page it touches exists.

#include "blackbox/storage/buffer_pool.hpp"
#include "blackbox/storage/log_manager.hpp"
#include "blackbox/storage/log_record.hpp"
#include "blackbox/storage/page_store.hpp"

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <span>
#include <system_error>
#include <unordered_map>

namespace blackbox::storage {

class TransactionManager {
public:
    /// Installs `log`'s write barrier on `pool`. `next_txn_id` must come from recovery
    /// (RecoveryReport::next_txn_id) when reopening a database.
    TransactionManager(LogManager& log, BufferPoolManager& pool, PageStore& store, TxnId next_txn_id = 1);
    TransactionManager(const TransactionManager&) = delete;
    TransactionManager& operator=(const TransactionManager&) = delete;

    /// Allocates and formats an empty SlottedPage and makes it durable. Not transactional.
    std::error_code create_page(PageId& out);

    std::error_code begin(TxnId& out);
    std::error_code insert(TxnId txn, PageId page, std::span<const std::byte> payload, SlotId& out);
    std::error_code update(TxnId txn, PageId page, SlotId slot, std::span<const std::byte> payload);
    std::error_code erase(TxnId txn, PageId page, SlotId slot);
    /// Durable when this returns success.
    std::error_code commit(TxnId txn);
    /// Rolls back every change of the transaction.
    std::error_code abort(TxnId txn);

    /// Writes a fuzzy checkpoint (active transactions + dirty page table), forces it, and
    /// makes it the log's master checkpoint.
    std::error_code checkpoint();

    [[nodiscard]] std::size_t active_transactions() const;
    [[nodiscard]] TxnId next_txn_id() const;

private:
    struct TxnState {
        Lsn last_lsn{kInvalidLsn};
        TxnStatus status{TxnStatus::active};
    };

    /// Appends `record` as the transaction's next record. Needs `txn` to be in `allowed`.
    std::error_code append_for(TxnId txn, LogRecord& record, TxnStatus allowed);
    std::error_code check_active(TxnId txn) const;

    LogManager& log_;
    BufferPoolManager& pool_;
    PageStore& store_;

    mutable std::mutex mutex_;  // guards txns_ and next_txn_; held across append for consistent checkpoints
    std::unordered_map<TxnId, TxnState> txns_;
    TxnId next_txn_;
};

}  // namespace blackbox::storage
