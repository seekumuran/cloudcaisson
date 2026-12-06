#include "wal_apply.hpp"

#include "blackbox/storage/storage_error.hpp"

#include <vector>

namespace blackbox::storage::detail {

std::error_code redo_on_page(SlottedPage& page, const LogRecord& record) {
    const bool clr = record.type == LogRecordType::clr;
    const LogRecordType action = clr ? record.clr_action : record.type;
    switch (action) {
        case LogRecordType::insert_tuple:
            return page.insert_at(record.slot, record.after);
        case LogRecordType::update_tuple:
            return page.update(record.slot, record.after);
        case LogRecordType::delete_tuple:
            return page.erase(record.slot);
        default:
            return StorageErrc::log_corrupt;
    }
}

std::error_code compensate(LogManager& log, BufferPoolManager& pool, const LogRecord& record,
                           const ClrAppender& append) {
    LogRecordType action = LogRecordType::begin;
    std::span<const std::byte> image;
    switch (record.type) {
        case LogRecordType::insert_tuple:
            action = LogRecordType::delete_tuple;
            break;
        case LogRecordType::update_tuple:
            action = LogRecordType::update_tuple;
            image = record.before;
            break;
        case LogRecordType::delete_tuple:
            action = LogRecordType::insert_tuple;
            image = record.before;
            break;
        default:
            return StorageErrc::invalid_argument;
    }

    WritePageGuard guard;
    if (std::error_code ec = pool.fetch_write(record.page, guard)) {
        return ec;
    }
    SlottedPage page(guard.mutable_data());
    LogRecord clr = LogRecord::make_clr(record.txn, record.page, record.slot, action, image, record.prev_lsn);
    if (std::error_code ec = redo_on_page(page, clr)) {
        return ec;
    }
    guard.note_recovery_lsn(log.next_lsn());
    if (std::error_code ec = append(clr)) {
        // Unlogged changes must not stay on the page: put the undone change back.
        static_cast<void>(redo_on_page(page, record));
        return ec;
    }
    page.set_lsn(clr.lsn);
    return {};
}

}  // namespace blackbox::storage::detail
