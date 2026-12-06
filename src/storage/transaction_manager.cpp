#include "blackbox/storage/transaction_manager.hpp"

#include "blackbox/storage/slotted_page.hpp"

#include "wal_apply.hpp"

#include <algorithm>
#include <vector>

namespace blackbox::storage {

TransactionManager::TransactionManager(LogManager& log, BufferPoolManager& pool, PageStore& store, TxnId next_txn_id)
    : log_(log), pool_(pool), store_(store), next_txn_(next_txn_id == 0 ? 1 : next_txn_id) {
    pool_.set_write_barrier(&log_.page_write_barrier());
}

std::error_code TransactionManager::create_page(PageId& out) {
    PageId id = kInvalidPageId;
    {
        WritePageGuard guard;
        if (std::error_code ec = pool_.new_page(id, guard)) {
            return ec;
        }
        SlottedPage::format(guard.mutable_data(), id);
    }
    if (std::error_code ec = pool_.flush_page(id)) {
        return ec;
    }
    if (std::error_code ec = store_.sync()) {
        return ec;
    }
    out = id;
    return {};
}

std::error_code TransactionManager::check_active(TxnId txn) const {
    const std::lock_guard lock(mutex_);
    const auto it = txns_.find(txn);
    return it != txns_.end() && it->second.status == TxnStatus::active
               ? std::error_code{}
               : make_error_code(StorageErrc::transaction_not_found);
}

std::error_code TransactionManager::append_for(TxnId txn, LogRecord& record, TxnStatus allowed) {
    const std::lock_guard lock(mutex_);
    const auto it = txns_.find(txn);
    if (it == txns_.end() || it->second.status != allowed) {
        return StorageErrc::transaction_not_found;
    }
    record.txn = txn;
    record.prev_lsn = it->second.last_lsn;
    if (std::error_code ec = log_.append(record)) {
        return ec;
    }
    it->second.last_lsn = record.lsn;
    if (record.type == LogRecordType::commit) {
        it->second.status = TxnStatus::committed;
    } else if (record.type == LogRecordType::abort) {
        it->second.status = TxnStatus::aborting;
    } else if (record.type == LogRecordType::end) {
        txns_.erase(it);
    }
    return {};
}

std::error_code TransactionManager::begin(TxnId& out) {
    const std::lock_guard lock(mutex_);
    const TxnId txn = next_txn_;
    LogRecord record = LogRecord::make_begin(txn);
    if (std::error_code ec = log_.append(record)) {
        return ec;
    }
    ++next_txn_;
    txns_.emplace(txn, TxnState{record.lsn, TxnStatus::active});
    out = txn;
    return {};
}

std::error_code TransactionManager::insert(TxnId txn, PageId page_id, std::span<const std::byte> payload,
                                           SlotId& out) {
    if (std::error_code ec = check_active(txn)) {
        return ec;
    }
    // Built (payload copied) before touching the page: `payload` may point into it.
    LogRecord record = LogRecord::make_insert(txn, page_id, 0, payload);
    WritePageGuard guard;
    if (std::error_code ec = pool_.fetch_write(page_id, guard)) {
        return ec;
    }
    SlottedPage page(guard.mutable_data());
    if (std::error_code ec = page.insert(record.after, record.slot)) {
        return ec;
    }
    guard.note_recovery_lsn(log_.next_lsn());
    if (std::error_code ec = append_for(txn, record, TxnStatus::active)) {
        static_cast<void>(page.erase(record.slot));
        return ec;
    }
    page.set_lsn(record.lsn);
    out = record.slot;
    return {};
}

std::error_code TransactionManager::update(TxnId txn, PageId page_id, SlotId slot, std::span<const std::byte> payload) {
    if (std::error_code ec = check_active(txn)) {
        return ec;
    }
    WritePageGuard guard;
    if (std::error_code ec = pool_.fetch_write(page_id, guard)) {
        return ec;
    }
    SlottedPage page(guard.mutable_data());
    std::span<const std::byte> current;
    if (std::error_code ec = page.read(slot, current)) {
        return ec;
    }
    LogRecord record = LogRecord::make_update(txn, page_id, slot, current, payload);
    if (std::error_code ec = page.update(slot, record.after)) {
        return ec;
    }
    guard.note_recovery_lsn(log_.next_lsn());
    if (std::error_code ec = append_for(txn, record, TxnStatus::active)) {
        static_cast<void>(page.update(slot, record.before));
        return ec;
    }
    page.set_lsn(record.lsn);
    return {};
}

std::error_code TransactionManager::erase(TxnId txn, PageId page_id, SlotId slot) {
    if (std::error_code ec = check_active(txn)) {
        return ec;
    }
    WritePageGuard guard;
    if (std::error_code ec = pool_.fetch_write(page_id, guard)) {
        return ec;
    }
    SlottedPage page(guard.mutable_data());
    std::span<const std::byte> current;
    if (std::error_code ec = page.read(slot, current)) {
        return ec;
    }
    LogRecord record = LogRecord::make_delete(txn, page_id, slot, current);
    if (std::error_code ec = page.erase(slot)) {
        return ec;
    }
    guard.note_recovery_lsn(log_.next_lsn());
    if (std::error_code ec = append_for(txn, record, TxnStatus::active)) {
        static_cast<void>(page.insert_at(slot, record.before));
        return ec;
    }
    page.set_lsn(record.lsn);
    return {};
}

std::error_code TransactionManager::commit(TxnId txn) {
    LogRecord commit = LogRecord::make_commit(txn);
    if (std::error_code ec = append_for(txn, commit, TxnStatus::active)) {
        return ec;
    }
    if (std::error_code ec = log_.flush(commit.lsn)) {
        return ec;
    }
    LogRecord end = LogRecord::make_end(txn);
    return append_for(txn, end, TxnStatus::committed);
}

std::error_code TransactionManager::abort(TxnId txn) {
    LogRecord abort = LogRecord::make_abort(txn);
    if (std::error_code ec = append_for(txn, abort, TxnStatus::active)) {
        return ec;
    }
    const detail::ClrAppender append = [this, txn](LogRecord& clr) {
        return append_for(txn, clr, TxnStatus::aborting);
    };
    Lsn cursor = abort.prev_lsn;
    while (cursor != kInvalidLsn) {
        LogRecord record;
        if (std::error_code ec = log_.read(cursor, record)) {
            return ec;
        }
        if (is_tuple_operation(record.type)) {
            if (std::error_code ec = detail::compensate(log_, pool_, record, append)) {
                return ec;
            }
            cursor = record.prev_lsn;
        } else if (record.type == LogRecordType::clr) {
            cursor = record.undo_next;
        } else if (record.type == LogRecordType::begin) {
            break;
        } else {
            cursor = record.prev_lsn;
        }
    }
    LogRecord end = LogRecord::make_end(txn);
    return append_for(txn, end, TxnStatus::aborting);
}

std::error_code TransactionManager::checkpoint() {
    LogRecord record;
    {
        // Holding mutex_ keeps every transaction's last LSN in step with the log tail: no
        // record can be appended between the ATT snapshot and the checkpoint record.
        const std::lock_guard lock(mutex_);
        std::vector<DptEntry> dpt;
        for (const auto& [page, rec_lsn] : pool_.dirty_page_table()) {
            dpt.push_back(DptEntry{page, rec_lsn});
        }
        std::sort(dpt.begin(), dpt.end(), [](const DptEntry& a, const DptEntry& b) { return a.page < b.page; });
        std::vector<AttEntry> att;
        for (const auto& [txn, state] : txns_) {
            att.push_back(AttEntry{txn, state.last_lsn, state.status});
        }
        std::sort(att.begin(), att.end(), [](const AttEntry& a, const AttEntry& b) { return a.txn < b.txn; });
        record = LogRecord::make_checkpoint(std::move(att), std::move(dpt), next_txn_);
        if (std::error_code ec = log_.append(record)) {
            return ec;
        }
    }
    if (std::error_code ec = log_.flush(record.lsn)) {
        return ec;
    }
    return log_.set_master_checkpoint(record.lsn);
}

std::size_t TransactionManager::active_transactions() const {
    const std::lock_guard lock(mutex_);
    return txns_.size();
}

TxnId TransactionManager::next_txn_id() const {
    const std::lock_guard lock(mutex_);
    return next_txn_;
}

}  // namespace blackbox::storage
