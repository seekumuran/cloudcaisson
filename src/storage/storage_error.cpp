#include "blackbox/storage/storage_error.hpp"

#include <string>

namespace blackbox::storage {

namespace {

class StorageCategory final : public std::error_category {
public:
    [[nodiscard]] const char* name() const noexcept override { return "blackbox.storage"; }

    [[nodiscard]] std::string message(int value) const override {
        switch (static_cast<StorageErrc>(value)) {
            case StorageErrc::invalid_argument: return "invalid argument";
            case StorageErrc::not_found: return "database file not found";
            case StorageErrc::already_exists: return "database file already exists";
            case StorageErrc::file_locked: return "database file is open elsewhere";
            case StorageErrc::not_a_database: return "not a CloudCaisson page file";
            case StorageErrc::unsupported_format: return "unsupported page-file format";
            case StorageErrc::metadata_corrupt: return "page-file metadata is corrupt";
            case StorageErrc::file_truncated: return "page file is shorter than its header says";
            case StorageErrc::file_too_large: return "page file would exceed the maximum page count";
            case StorageErrc::direct_io_unavailable: return "direct I/O is not available for this file";
            case StorageErrc::short_read: return "short read";
            case StorageErrc::page_out_of_range: return "page id is outside the file";
            case StorageErrc::reserved_page: return "page id names a metadata page";
            case StorageErrc::page_not_allocated: return "page is not allocated";
            case StorageErrc::injected_io_error: return "injected I/O error";
            case StorageErrc::simulated_crash: return "simulated crash";
            case StorageErrc::closed: return "disk manager is closed";
            case StorageErrc::page_corrupt: return "page layout is corrupt";
            case StorageErrc::out_of_space: return "not enough free space on the page";
            case StorageErrc::tuple_too_large: return "tuple is larger than a page can hold";
            case StorageErrc::invalid_slot: return "no live tuple in this slot";
            case StorageErrc::no_free_frames: return "every buffer pool frame is pinned";
            case StorageErrc::page_pinned: return "page is pinned";
            case StorageErrc::log_corrupt: return "log record is corrupt";
            case StorageErrc::invalid_lsn: return "LSN does not name a log record";
            case StorageErrc::transaction_not_found: return "no such active transaction";
            case StorageErrc::would_block: return "latch is held; try again";
            case StorageErrc::duplicate_key: return "duplicate key";
            case StorageErrc::key_not_found: return "key not found";
            case StorageErrc::write_conflict: return "write-write conflict";
            case StorageErrc::serialization_failure: return "serialization failure";
            case StorageErrc::transaction_closed: return "transaction is closed";
            case StorageErrc::parquet_corrupt: return "Parquet file is corrupt";
            case StorageErrc::schema_mismatch: return "row does not match the Parquet schema";
            case StorageErrc::commit_conflict: return "Iceberg commit conflict: retries exhausted";
            case StorageErrc::iceberg_corrupt: return "Iceberg metadata or manifest is corrupt";
        }
        return "unknown storage error";
    }
};

}  // namespace

const std::error_category& storage_category() noexcept {
    static const StorageCategory category;
    return category;
}

std::error_code make_error_code(StorageErrc code) noexcept { return {static_cast<int>(code), storage_category()}; }

}  // namespace blackbox::storage
