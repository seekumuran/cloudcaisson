#pragma once

// CDC → Iceberg: lands the committed-transaction stream (cdc.hpp) in an Iceberg table as
// Parquet data files (cdc_parquet.hpp), one atomic "append" snapshot per file.
//
// Exactly-once: each snapshot's summary carries `blackbox.cdc.end-lsn`, the CDC position its
// file ends at, and that summary is published by the same atomic metadata commit as the file.
// So the table itself is the checkpoint: after a crash, open() reads the position back from
// the newest snapshot that has it, and the CDC reader resumes there. A data file written
// before a failed commit is unreferenced and harmless; its deterministic name
// (cdc-<first commit LSN>-<end LSN>.parquet) means a retry rewrites the same bytes.
//
// Queries see whole transactions only (files never split one), and each snapshot is a
// consistent point-in-time view of the change log up to its end-lsn.

#include "blackbox/storage/cdc.hpp"
#include "blackbox/storage/iceberg/catalog.hpp"
#include "blackbox/storage/parquet/cdc_parquet.hpp"

#include <cstdint>
#include <memory>
#include <mutex>
#include <system_error>
#include <vector>

namespace blackbox::storage::iceberg {

struct CdcIcebergOptions {
    /// File sizing and Parquet options. resume_lsn is ignored: the table decides it.
    parquet::CdcParquetOptions parquet;
    /// Properties for a table this writer creates.
    Properties table_properties;
    CommitOptions commit;
};

struct CdcIcebergStats {
    std::uint64_t files_committed{0};
    std::uint64_t rows_committed{0};
    std::uint64_t commit_attempts{0};
};

class CdcIcebergWriter {
public:
    static constexpr const char* kPositionKey = "blackbox.cdc.end-lsn";

    /// Opens (creating if needed) the table with the CDC Parquet schema and reads the resume
    /// position. Fails with schema_mismatch if an existing table has a different schema.
    static std::error_code open(Catalog& catalog, const TableIdentifier& id, const CdcIcebergOptions& options,
                                std::unique_ptr<CdcIcebergWriter>& out);
    ~CdcIcebergWriter();
    CdcIcebergWriter(const CdcIcebergWriter&) = delete;
    CdcIcebergWriter& operator=(const CdcIcebergWriter&) = delete;

    /// Where the CDC reader must resume: every transaction committed before it is in the table.
    [[nodiscard]] Lsn resume_position() const;

    /// Buffers a transaction; commits a snapshot whenever a file fills up. Errors are sticky.
    std::error_code consume(const CommittedTransaction& txn);
    [[nodiscard]] CdcSink sink();
    /// Closes the open file, if any, and commits it.
    std::error_code flush();

    [[nodiscard]] std::error_code error() const;
    [[nodiscard]] CdcIcebergStats stats() const;
    /// The table handle (its metadata is the writer's last commit). Not thread-safe against
    /// concurrent consume()/flush().
    [[nodiscard]] Table& table() noexcept { return *table_; }

    /// The position recorded by the newest snapshot (walking parents) that has one.
    static Lsn position_of(const TableMetadata& metadata);

private:
    struct Pending {
        std::vector<std::byte> bytes;
        parquet::CdcParquetFile file;
    };

    CdcIcebergWriter(Catalog& catalog, std::unique_ptr<Table> table, const CdcIcebergOptions& options, Lsn position);
    std::error_code commit_pending();

    Catalog& catalog_;
    std::unique_ptr<Table> table_;
    CommitOptions commit_options_;

    mutable std::mutex mutex_;
    std::shared_ptr<std::vector<std::byte>> buffer_;  // the open file's bytes
    std::vector<Pending> pending_;                    // closed, not yet committed
    std::unique_ptr<parquet::CdcParquetExporter> exporter_;
    Lsn position_;
    std::error_code failure_;
    CdcIcebergStats stats_;
};

}  // namespace blackbox::storage::iceberg
