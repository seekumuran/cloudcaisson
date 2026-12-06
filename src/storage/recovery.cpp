#include "blackbox/storage/recovery.hpp"

#include "blackbox/storage/slotted_page.hpp"

#include "checksum.hpp"
#include "wal_apply.hpp"

#include <algorithm>
#include <map>
#include <queue>
#include <utility>

namespace blackbox::storage {

namespace {

struct TxnEntry {
    Lsn last_lsn{kInvalidLsn};
    TxnStatus status{TxnStatus::active};
};

}  // namespace

std::error_code recover(LogManager& log, BufferPoolManager& pool, RecoveryReport& report) {
    report = RecoveryReport{};
    pool.set_write_barrier(&log.page_write_barrier());

    const Lsn end = log.next_lsn();
    const Lsn checkpoint = log.master_checkpoint();
    report.log_end = end;
    report.checkpoint_lsn = checkpoint;

    // ------------------------------------------------------------------------------------------
    // Analysis
    // ------------------------------------------------------------------------------------------
    std::map<TxnId, TxnEntry> att;
    std::map<PageId, Lsn> dpt;
    TxnId next_txn = 1;
    for (Lsn cursor = checkpoint != kInvalidLsn ? checkpoint : kFirstLsn; cursor < end;) {
        LogRecord record;
        Lsn next = kInvalidLsn;
        if (std::error_code ec = log.read(cursor, record, &next)) {
            return ec;
        }
        ++report.records_analyzed;
        if (record.type == LogRecordType::checkpoint) {
            // Entries already learned from the scan are newer than the checkpoint's.
            for (const AttEntry& entry : record.att) {
                att.try_emplace(entry.txn, TxnEntry{entry.last_lsn, entry.status});
                next_txn = std::max(next_txn, entry.txn + 1);
            }
            for (const DptEntry& entry : record.dpt) {
                dpt.try_emplace(entry.page, entry.rec_lsn);
            }
            next_txn = std::max(next_txn, record.next_txn_id);
        } else {
            next_txn = std::max(next_txn, record.txn + 1);
            TxnEntry& txn = att[record.txn];
            txn.last_lsn = record.lsn;
            switch (record.type) {
                case LogRecordType::commit:
                    txn.status = TxnStatus::committed;
                    break;
                case LogRecordType::abort:
                    txn.status = TxnStatus::aborting;
                    break;
                case LogRecordType::end:
                    att.erase(record.txn);
                    break;
                case LogRecordType::insert_tuple:
                case LogRecordType::update_tuple:
                case LogRecordType::delete_tuple:
                case LogRecordType::clr:
                    dpt.try_emplace(record.page, record.lsn);
                    break;
                default:
                    break;
            }
        }
        cursor = next;
    }
    report.next_txn_id = next_txn;

    // ------------------------------------------------------------------------------------------
    // Redo: repeat history from the oldest change that may not have reached its page.
    // ------------------------------------------------------------------------------------------
    if (!dpt.empty()) {
        Lsn redo_start = end;
        for (const auto& [page, rec_lsn] : dpt) {
            redo_start = std::min(redo_start, rec_lsn);
        }
        report.redo_start = redo_start;
        for (Lsn cursor = redo_start; cursor < end;) {
            LogRecord record;
            Lsn next = kInvalidLsn;
            if (std::error_code ec = log.read(cursor, record, &next)) {
                return ec;
            }
            cursor = next;
            if (!is_tuple_operation(record.type) && record.type != LogRecordType::clr) {
                continue;
            }
            const auto dirty = dpt.find(record.page);
            if (dirty == dpt.end() || record.lsn < dirty->second) {
                continue;
            }
            WritePageGuard guard;
            if (std::error_code ec = pool.fetch_write(record.page, guard)) {
                return ec;
            }
            if (detail::load_le64(guard.data().first(8)) >= record.lsn) {
                ++report.redo_skipped;  // the page was written after this change
                continue;
            }
            SlottedPage page(guard.mutable_data());
            if (std::error_code ec = detail::redo_on_page(page, record)) {
                return ec;
            }
            guard.note_recovery_lsn(record.lsn);
            page.set_lsn(record.lsn);
            ++report.records_redone;
        }
    }

    // ------------------------------------------------------------------------------------------
    // Undo: roll back every loser, largest LSN first across all of them.
    // ------------------------------------------------------------------------------------------
    std::priority_queue<std::pair<Lsn, TxnId>> pending;
    for (auto& [txn, entry] : att) {
        if (entry.status == TxnStatus::committed) {
            LogRecord end_record = LogRecord::make_end(txn);
            end_record.prev_lsn = entry.last_lsn;
            if (std::error_code ec = log.append(end_record)) {
                return ec;
            }
            report.winners.push_back(txn);
        } else {
            pending.emplace(entry.last_lsn, txn);
            report.losers.push_back(txn);
        }
    }
    while (!pending.empty()) {
        const auto [lsn, txn] = pending.top();
        pending.pop();
        LogRecord record;
        if (std::error_code ec = log.read(lsn, record)) {
            return ec;
        }
        TxnEntry& entry = att[txn];
        Lsn next = kInvalidLsn;
        if (is_tuple_operation(record.type)) {
            const detail::ClrAppender append = [&log, &entry](LogRecord& clr) {
                clr.prev_lsn = entry.last_lsn;
                if (std::error_code ec = log.append(clr)) {
                    return ec;
                }
                entry.last_lsn = clr.lsn;
                return std::error_code{};
            };
            if (std::error_code ec = detail::compensate(log, pool, record, append)) {
                return ec;
            }
            ++report.records_undone;
            next = record.prev_lsn;
        } else if (record.type == LogRecordType::clr) {
            next = record.undo_next;
        } else if (record.type != LogRecordType::begin) {
            next = record.prev_lsn;
        }
        if (next != kInvalidLsn) {
            pending.emplace(next, txn);
            continue;
        }
        LogRecord end_record = LogRecord::make_end(txn);
        end_record.prev_lsn = entry.last_lsn;
        if (std::error_code ec = log.append(end_record)) {
            return ec;
        }
    }
    return log.flush_all();
}

}  // namespace blackbox::storage
