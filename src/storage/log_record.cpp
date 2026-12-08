#include "blackbox/storage/log_record.hpp"

#include "blackbox/storage/storage_error.hpp"

#include "checksum.hpp"

#include <utility>

namespace blackbox::storage {

namespace {

constexpr std::size_t kSize = 0;
constexpr std::size_t kChecksum = 4;
constexpr std::size_t kType = 8;
constexpr std::size_t kClrAction = 9;
constexpr std::size_t kSlot = 10;
constexpr std::size_t kLsn = 16;
constexpr std::size_t kPrevLsn = 24;
constexpr std::size_t kTxn = 32;
constexpr std::size_t kPage = 40;
constexpr std::size_t kUndoNext = 48;
static_assert(kUndoNext + 8 == kLogRecordHeaderSize);

constexpr std::size_t kAttEntrySize = 24;
constexpr std::size_t kDptEntrySize = 16;

bool has_images(LogRecordType type) noexcept { return is_tuple_operation(type) || type == LogRecordType::clr; }

std::uint32_t record_checksum(std::span<const std::byte> record) noexcept {
    return detail::crc32c_extend(detail::crc32c(record.first(4)), record.subspan(8));
}

void put_bytes(std::vector<std::byte>& out, std::span<const std::byte> bytes) {
    out.insert(out.end(), bytes.begin(), bytes.end());
}

template <typename T>
void put_le(std::vector<std::byte>& out, T value) {
    for (std::size_t i = 0; i < sizeof(T); ++i) {
        out.push_back(static_cast<std::byte>((static_cast<std::uint64_t>(value) >> (8 * i)) & 0xFFu));
    }
}

}  // namespace

const char* to_string(LogRecordType type) noexcept {
    switch (type) {
        case LogRecordType::begin: return "BEGIN";
        case LogRecordType::insert_tuple: return "INSERT";
        case LogRecordType::update_tuple: return "UPDATE";
        case LogRecordType::delete_tuple: return "DELETE";
        case LogRecordType::commit: return "COMMIT";
        case LogRecordType::abort: return "ABORT";
        case LogRecordType::clr: return "CLR";
        case LogRecordType::end: return "END";
        case LogRecordType::checkpoint: return "CHECKPOINT";
    }
    return "?";
}

// ----------------------------------------------------------------------------------------------
// Factories
// ----------------------------------------------------------------------------------------------

namespace {
LogRecord simple(LogRecordType type, TxnId txn) {
    LogRecord record;
    record.type = type;
    record.txn = txn;
    return record;
}
}  // namespace

LogRecord LogRecord::make_begin(TxnId txn) { return simple(LogRecordType::begin, txn); }
LogRecord LogRecord::make_commit(TxnId txn) { return simple(LogRecordType::commit, txn); }
LogRecord LogRecord::make_abort(TxnId txn) { return simple(LogRecordType::abort, txn); }
LogRecord LogRecord::make_end(TxnId txn) { return simple(LogRecordType::end, txn); }

LogRecord LogRecord::make_insert(TxnId txn, PageId page, SlotId slot, std::span<const std::byte> after) {
    LogRecord record = simple(LogRecordType::insert_tuple, txn);
    record.page = page;
    record.slot = slot;
    record.after.assign(after.begin(), after.end());
    return record;
}

LogRecord LogRecord::make_update(TxnId txn, PageId page, SlotId slot, std::span<const std::byte> before,
                                 std::span<const std::byte> after) {
    LogRecord record = simple(LogRecordType::update_tuple, txn);
    record.page = page;
    record.slot = slot;
    record.before.assign(before.begin(), before.end());
    record.after.assign(after.begin(), after.end());
    return record;
}

LogRecord LogRecord::make_delete(TxnId txn, PageId page, SlotId slot, std::span<const std::byte> before) {
    LogRecord record = simple(LogRecordType::delete_tuple, txn);
    record.page = page;
    record.slot = slot;
    record.before.assign(before.begin(), before.end());
    return record;
}

LogRecord LogRecord::make_clr(TxnId txn, PageId page, SlotId slot, LogRecordType action,
                              std::span<const std::byte> image, Lsn undo_next) {
    LogRecord record = simple(LogRecordType::clr, txn);
    record.page = page;
    record.slot = slot;
    record.clr_action = action;
    record.after.assign(image.begin(), image.end());
    record.undo_next = undo_next;
    return record;
}

LogRecord LogRecord::make_checkpoint(std::vector<AttEntry> att, std::vector<DptEntry> dpt, TxnId next_txn_id) {
    LogRecord record = simple(LogRecordType::checkpoint, 0);
    record.att = std::move(att);
    record.dpt = std::move(dpt);
    record.next_txn_id = next_txn_id;
    return record;
}

// ----------------------------------------------------------------------------------------------
// Encoding
// ----------------------------------------------------------------------------------------------

std::size_t LogRecord::encoded_size() const noexcept {
    if (has_images(type)) {
        return kLogRecordHeaderSize + 8 + before.size() + after.size();
    }
    if (type == LogRecordType::checkpoint) {
        return kLogRecordHeaderSize + 16 + att.size() * kAttEntrySize + dpt.size() * kDptEntrySize;
    }
    return kLogRecordHeaderSize;
}

void LogRecord::encode(std::vector<std::byte>& out) const {
    const std::size_t start = out.size();
    const std::size_t size = encoded_size();
    out.reserve(start + size);
    put_le(out, static_cast<std::uint32_t>(size));
    put_le(out, std::uint32_t{0});  // checksum, filled in below
    put_le(out, static_cast<std::uint8_t>(type));
    put_le(out, static_cast<std::uint8_t>(type == LogRecordType::clr ? clr_action : LogRecordType{}));
    put_le(out, slot);
    put_le(out, std::uint32_t{0});
    put_le(out, lsn);
    put_le(out, prev_lsn);
    put_le(out, txn);
    put_le(out, page);
    put_le(out, undo_next);
    if (has_images(type)) {
        put_le(out, static_cast<std::uint32_t>(before.size()));
        put_le(out, static_cast<std::uint32_t>(after.size()));
        put_bytes(out, before);
        put_bytes(out, after);
    } else if (type == LogRecordType::checkpoint) {
        put_le(out, static_cast<std::uint32_t>(att.size()));
        put_le(out, static_cast<std::uint32_t>(dpt.size()));
        put_le(out, next_txn_id);
        for (const AttEntry& entry : att) {
            put_le(out, entry.txn);
            put_le(out, entry.last_lsn);
            put_le(out, static_cast<std::uint8_t>(entry.status));
            for (int i = 0; i < 7; ++i) {
                put_le(out, std::uint8_t{0});
            }
        }
        for (const DptEntry& entry : dpt) {
            put_le(out, entry.page);
            put_le(out, entry.rec_lsn);
        }
    }
    const std::span<std::byte> record(out.data() + start, size);
    detail::store_le32(record.subspan(kChecksum), record_checksum(record));
}

std::uint32_t peek_log_record_size(std::span<const std::byte> bytes) noexcept { return detail::load_le32(bytes); }

std::error_code decode_log_record(std::span<const std::byte> bytes, Lsn expected_lsn, LogRecord& out) {
    const std::error_code corrupt = StorageErrc::log_corrupt;
    if (bytes.size() < kLogRecordHeaderSize || bytes.size() > kMaxLogRecordSize ||
        detail::load_le32(bytes.subspan(kSize)) != bytes.size() ||
        detail::load_le32(bytes.subspan(kChecksum)) != record_checksum(bytes) ||
        detail::load_le64(bytes.subspan(kLsn)) != expected_lsn) {
        return corrupt;
    }
    const auto type_byte = static_cast<std::uint8_t>(bytes[kType]);
    if (type_byte < static_cast<std::uint8_t>(LogRecordType::begin) ||
        type_byte > static_cast<std::uint8_t>(LogRecordType::checkpoint)) {
        return corrupt;
    }

    LogRecord record;
    record.type = static_cast<LogRecordType>(type_byte);
    record.slot = detail::load_le16(bytes.subspan(kSlot));
    record.lsn = expected_lsn;
    record.prev_lsn = detail::load_le64(bytes.subspan(kPrevLsn));
    record.txn = detail::load_le64(bytes.subspan(kTxn));
    record.page = detail::load_le64(bytes.subspan(kPage));
    record.undo_next = detail::load_le64(bytes.subspan(kUndoNext));
    if (record.type == LogRecordType::clr) {
        record.clr_action = static_cast<LogRecordType>(bytes[kClrAction]);
        if (!is_tuple_operation(record.clr_action)) {
            return corrupt;
        }
    }

    const std::span<const std::byte> body = bytes.subspan(kLogRecordHeaderSize);
    if (has_images(record.type)) {
        if (body.size() < 8) {
            return corrupt;
        }
        const std::size_t before = detail::load_le32(body);
        const std::size_t after = detail::load_le32(body.subspan(4));
        if (body.size() != 8 + before + after || before > kMaxTuplePayload || after > kMaxTuplePayload) {
            return corrupt;
        }
        const auto images = body.subspan(8);
        record.before.assign(images.begin(), images.begin() + static_cast<std::ptrdiff_t>(before));
        record.after.assign(images.begin() + static_cast<std::ptrdiff_t>(before), images.end());
    } else if (record.type == LogRecordType::checkpoint) {
        if (body.size() < 16) {
            return corrupt;
        }
        const std::size_t att = detail::load_le32(body);
        const std::size_t dpt = detail::load_le32(body.subspan(4));
        record.next_txn_id = detail::load_le64(body.subspan(8));
        if (body.size() != 16 + att * kAttEntrySize + dpt * kDptEntrySize) {
            return corrupt;
        }
        std::span<const std::byte> cursor = body.subspan(16);
        for (std::size_t i = 0; i < att; ++i, cursor = cursor.subspan(kAttEntrySize)) {
            const auto status = static_cast<std::uint8_t>(cursor[16]);
            if (status < static_cast<std::uint8_t>(TxnStatus::active) ||
                status > static_cast<std::uint8_t>(TxnStatus::aborting)) {
                return corrupt;
            }
            record.att.push_back(
                AttEntry{detail::load_le64(cursor), detail::load_le64(cursor.subspan(8)), static_cast<TxnStatus>(status)});
        }
        for (std::size_t i = 0; i < dpt; ++i, cursor = cursor.subspan(kDptEntrySize)) {
            record.dpt.push_back(DptEntry{detail::load_le64(cursor), detail::load_le64(cursor.subspan(8))});
        }
    } else if (!body.empty()) {
        return corrupt;
    }
    out = std::move(record);
    return {};
}

}  // namespace blackbox::storage
