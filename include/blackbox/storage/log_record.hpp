#pragma once

// Write-ahead log records and their on-disk encoding.
//
// An LSN is the byte offset of a record in the log. The log starts with a 32-byte header,
// so the first LSN is kFirstLsn = 32 and 0 (kInvalidLsn) never names a record.
//
// Record encoding (little-endian):
//   [0, 4)    size          whole record, header included
//   [4, 8)    checksum      CRC-32C of bytes [0, 4) ++ [8, size)
//   [8]       type          LogRecordType
//   [9]       clr_action    for CLRs: the compensating action (insert/update/delete)
//   [10, 12)  slot
//   [12, 16)  zero
//   [16, 24)  lsn           must equal the record's offset (catches stale bytes)
//   [24, 32)  prev_lsn      the transaction's previous record
//   [32, 40)  txn
//   [40, 48)  page
//   [48, 56)  undo_next     CLRs: the next record of the transaction to undo
//   [56, …)   body
//
// Body: tuple records and CLRs: u32 before_len, u32 after_len, before bytes, after bytes.
//       Checkpoints: u32 att_count, u32 dpt_count, u64 next_txn_id, then att_count entries of
//       {u64 txn, u64 last_lsn, u8 status, 7 zero bytes} and dpt_count of {u64 page, u64 rec_lsn}.
//       Other records: no body.
//
// Physiological logging: tuple records name a (page, slot) of a SlottedPage and carry the
// payload images needed to redo (after) and undo (before) them.

#include "blackbox/storage/page.hpp"
#include "blackbox/storage/slotted_page.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <system_error>
#include <vector>

namespace blackbox::storage {

using TxnId = std::uint64_t;

inline constexpr Lsn kInvalidLsn = 0;
inline constexpr std::size_t kLogHeaderSize = 32;
inline constexpr Lsn kFirstLsn = kLogHeaderSize;
inline constexpr std::size_t kLogRecordHeaderSize = 56;
/// Upper bound on one encoded record, so a corrupt size field cannot request a huge read.
inline constexpr std::size_t kMaxLogRecordSize = std::size_t{16} << 20;

enum class LogRecordType : std::uint8_t {
    begin = 1,
    insert_tuple,
    update_tuple,
    delete_tuple,
    commit,
    abort,
    clr,         ///< Compensation log record: redo-only, written while undoing.
    end,         ///< The transaction is finished (committed, or fully rolled back).
    checkpoint,  ///< Fuzzy checkpoint: active transactions and dirty pages.
};

[[nodiscard]] const char* to_string(LogRecordType type) noexcept;
[[nodiscard]] constexpr bool is_tuple_operation(LogRecordType type) noexcept {
    return type == LogRecordType::insert_tuple || type == LogRecordType::update_tuple ||
           type == LogRecordType::delete_tuple;
}

enum class TxnStatus : std::uint8_t {
    active = 1,
    committed,  ///< COMMIT is durable but END was not written yet.
    aborting,   ///< ABORT was written; rollback may be partial.
};

struct AttEntry {
    TxnId txn{0};
    Lsn last_lsn{kInvalidLsn};
    TxnStatus status{TxnStatus::active};
    friend bool operator==(const AttEntry&, const AttEntry&) = default;
};

struct DptEntry {
    PageId page{kInvalidPageId};
    Lsn rec_lsn{kInvalidLsn};
    friend bool operator==(const DptEntry&, const DptEntry&) = default;
};

struct LogRecord {
    LogRecordType type{LogRecordType::begin};
    Lsn lsn{kInvalidLsn};
    Lsn prev_lsn{kInvalidLsn};
    TxnId txn{0};
    PageId page{kInvalidPageId};
    SlotId slot{0};
    std::vector<std::byte> before;  ///< Undo image (delete, update).
    std::vector<std::byte> after;   ///< Redo image (insert, update, CLR).
    LogRecordType clr_action{LogRecordType::begin};
    Lsn undo_next{kInvalidLsn};
    std::vector<AttEntry> att;
    std::vector<DptEntry> dpt;
    TxnId next_txn_id{0};  ///< Checkpoints: the first transaction id not yet handed out.

    [[nodiscard]] static LogRecord make_begin(TxnId txn);
    [[nodiscard]] static LogRecord make_commit(TxnId txn);
    [[nodiscard]] static LogRecord make_abort(TxnId txn);
    [[nodiscard]] static LogRecord make_end(TxnId txn);
    [[nodiscard]] static LogRecord make_insert(TxnId txn, PageId page, SlotId slot, std::span<const std::byte> after);
    [[nodiscard]] static LogRecord make_update(TxnId txn, PageId page, SlotId slot, std::span<const std::byte> before,
                                               std::span<const std::byte> after);
    [[nodiscard]] static LogRecord make_delete(TxnId txn, PageId page, SlotId slot, std::span<const std::byte> before);
    /// `action` is the change the CLR redoes; `image` is the payload it needs (insert/update).
    [[nodiscard]] static LogRecord make_clr(TxnId txn, PageId page, SlotId slot, LogRecordType action,
                                            std::span<const std::byte> image, Lsn undo_next);
    [[nodiscard]] static LogRecord make_checkpoint(std::vector<AttEntry> att, std::vector<DptEntry> dpt,
                                                   TxnId next_txn_id);

    /// The size encode() produces.
    [[nodiscard]] std::size_t encoded_size() const noexcept;
    /// Appends the encoding to `out`. The record's `lsn` must already be set.
    void encode(std::vector<std::byte>& out) const;

    friend bool operator==(const LogRecord&, const LogRecord&) = default;
};

/// Reads the size field of an encoded record (needs at least 4 bytes).
[[nodiscard]] std::uint32_t peek_log_record_size(std::span<const std::byte> bytes) noexcept;

/// Decodes one record from exactly `bytes` (its full encoded size). Fails with
/// StorageErrc::log_corrupt on a bad size, checksum, type, layout, or an LSN other than
/// `expected_lsn`.
std::error_code decode_log_record(std::span<const std::byte> bytes, Lsn expected_lsn, LogRecord& out);

}  // namespace blackbox::storage
