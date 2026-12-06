#pragma once

#include <system_error>
#include <type_traits>

namespace blackbox::storage {

enum class StorageErrc {
    invalid_argument = 1,
    not_found,           ///< The database file does not exist and create_if_missing is false.
    already_exists,      ///< The database file exists and error_if_exists is true.
    file_locked,         ///< Another DiskManager (in any process) has the file open.
    not_a_database,      ///< The file does not start with the CloudCaisson page-file magic.
    unsupported_format,  ///< Unknown format version, page size or bitmap geometry.
    metadata_corrupt,    ///< The header or a free-page bitmap page fails its checksum or invariants.
    file_truncated,      ///< The file is shorter than the page count recorded in its header.
    file_too_large,      ///< Growing the file would exceed the maximum page count.
    direct_io_unavailable,  ///< DirectIo::required, but the volume cannot do unbuffered I/O at 8 KiB.
    short_read,          ///< The OS returned fewer bytes than a whole page.
    page_out_of_range,   ///< The page id is not inside the file.
    reserved_page,       ///< The page id names the header or a bitmap page.
    page_not_allocated,  ///< Read, write or free of a page that is not allocated.
    injected_io_error,   ///< A FaultInjector failed this operation.
    simulated_crash,     ///< A FaultInjector simulated power loss; the DiskManager is now dead.
    closed,              ///< The DiskManager was closed.
    page_corrupt,        ///< A page's internal layout is inconsistent (SlottedPage::validate).
    out_of_space,        ///< The page cannot hold the tuple, even after compaction.
    tuple_too_large,     ///< The tuple can never fit on one page.
    invalid_slot,        ///< The slot id is out of range or names a deleted tuple.
    no_free_frames,      ///< Every buffer-pool frame is pinned.
    page_pinned,         ///< The page cannot be deleted while it is pinned.
    log_corrupt,         ///< A log record fails its checksum or layout checks.
    invalid_lsn,         ///< The LSN does not name a record in the log.
    transaction_not_found,  ///< Unknown transaction, or one not in a state that allows the call.
    would_block,         ///< A try-latch found the latch taken.
    duplicate_key,       ///< The index already holds this key.
    key_not_found,       ///< The index does not hold this key.
    write_conflict,      ///< Another transaction committed a write to the same key after our snapshot.
    serialization_failure,  ///< Data this serializable transaction read changed before it could commit.
    transaction_closed,  ///< The transaction already committed or aborted.
    parquet_corrupt,     ///< A Parquet file fails its magic, footer, page or encoding checks.
    schema_mismatch,     ///< A row does not match the Parquet schema (arity, type or nullability).
    commit_conflict,     ///< An Iceberg commit kept losing the race for the next metadata version.
    iceberg_corrupt,     ///< Iceberg table metadata, a manifest list or a manifest is malformed.
};

[[nodiscard]] const std::error_category& storage_category() noexcept;
[[nodiscard]] std::error_code make_error_code(StorageErrc code) noexcept;

}  // namespace blackbox::storage

template <>
struct std::is_error_code_enum<blackbox::storage::StorageErrc> : std::true_type {};
