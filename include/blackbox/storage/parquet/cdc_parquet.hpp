#pragma once

// CDC → Parquet: turns the committed-transaction stream (cdc.hpp) into Parquet files.
//
// Row layout: one row per RowChange.
//   commit_lsn   INT64   required   the transaction's COMMIT record
//   end_lsn      INT64   required   the resume position after the transaction
//   txn          INT64   required
//   change_index INT32   required   position of the change inside its transaction
//   lsn          INT64   required   the change's log record
//   op           STRING  required   "INSERT" | "UPDATE" | "DELETE"   (dictionary-encodes to ~2 bits)
//   page         INT64   required
//   slot         INT32   required
//   before       BINARY  optional   null for INSERT
//   after        BINARY  optional   null for DELETE
// Rows are in commit order, so commit_lsn / txn / lsn are sorted, and each row group's min/max
// statistics give its exact LSN range: a reader can prune by LSN without decoding.
//
// Files and exactly-once
// ----------------------
// * A file only ever holds whole transactions. It rolls after the transaction that crosses
//   max_file_rows or max_file_bytes, or when roll() is called.
// * Closing a file writes the footer, with key/value metadata blackbox.cdc.first_commit_lsn,
//   blackbox.cdc.end_lsn and blackbox.cdc.transactions, then syncs the sink. Only then does
//   durable_position() move to the file's end_lsn.
// * After a crash, resume the CDC reader at the last durable_position(). It can also be
//   recovered from the files: the largest end_lsn over every file whose footer is valid. A
//   file that was being written has no footer. The file factory gets the first commit LSN,
//   and the resumed exporter starts its next file at that same LSN, so a factory that names
//   files by it simply overwrites the torn file.
// * Transactions with no row changes write no rows, but still move end_lsn forward.
//
// Thread-safety: consume(), roll() and the accessors may be called from different threads.
// The file-closed callback runs under the exporter's lock and must not call back into it.

#include "blackbox/storage/cdc.hpp"
#include "blackbox/storage/parquet/parquet_writer.hpp"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <system_error>
#include <vector>

namespace blackbox::storage::parquet {

struct CdcParquetFile {
    std::uint64_t index{0};               ///< 0, 1, 2, … per exporter.
    Lsn first_commit_lsn{kInvalidLsn};    ///< COMMIT LSN of the file's first transaction.
    Lsn end_lsn{kInvalidLsn};             ///< Resume position after this file.
    std::uint64_t transactions{0};
    std::uint64_t rows{0};
    std::uint64_t bytes{0};
    friend bool operator==(const CdcParquetFile&, const CdcParquetFile&) = default;
};

/// Opens the sink for a new file. `file` has index and first_commit_lsn set.
using CdcFileFactory = std::function<std::unique_ptr<ByteSink>(const CdcParquetFile& file, std::error_code& ec)>;
using CdcFileClosed = std::function<void(const CdcParquetFile&)>;

struct CdcParquetOptions {
    WriterOptions writer;
    std::uint64_t max_file_rows{4'000'000};
    /// Bytes written + buffered that close a file (checked after each transaction).
    std::uint64_t max_file_bytes{256u << 20};
    /// The position the stream resumes from (what durable_position() reports until a file closes).
    Lsn resume_lsn{kInvalidLsn};
};

struct CdcParquetStats {
    std::uint64_t files_closed{0};
    std::uint64_t transactions{0};
    std::uint64_t rows{0};
    std::uint64_t bytes{0};  ///< In closed files.
};

class CdcParquetExporter {
public:
    /// The schema every exported file has.
    [[nodiscard]] static const Schema& schema();

    CdcParquetExporter(CdcFileFactory factory, CdcParquetOptions options, CdcFileClosed on_closed = {});
    /// Closes the open file, best effort (errors are dropped: the file just stays torn).
    ~CdcParquetExporter();
    CdcParquetExporter(const CdcParquetExporter&) = delete;
    CdcParquetExporter& operator=(const CdcParquetExporter&) = delete;

    /// Appends one committed transaction. After any error the exporter is failed: every later
    /// call returns it, and the open file is never closed.
    std::error_code consume(const CommittedTransaction& txn);
    /// A CdcSink that forwards to consume(); the exporter must outlive its use.
    [[nodiscard]] CdcSink sink();
    /// Closes the open file now, if one is open.
    std::error_code roll();

    /// Every transaction committed before this LSN is in a closed, synced file.
    [[nodiscard]] Lsn durable_position() const;
    [[nodiscard]] std::error_code error() const;
    [[nodiscard]] CdcParquetStats stats() const;

private:
    std::error_code open_file(Lsn first_commit_lsn);
    std::error_code close_file();

    CdcFileFactory factory_;
    CdcParquetOptions options_;
    CdcFileClosed on_closed_;

    mutable std::mutex mutex_;
    std::unique_ptr<ByteSink> sink_;
    std::unique_ptr<ParquetWriter> writer_;
    CdcParquetFile current_;
    std::uint64_t next_index_{0};
    Lsn durable_;
    std::error_code failure_;
    CdcParquetStats stats_;
};

/// Decodes an exported file back into transactions (those with at least one change), checking
/// its schema and metadata. `info`, if given, receives first_commit_lsn, end_lsn, transactions
/// and rows from the footer.
std::error_code decode_cdc_parquet(std::span<const std::byte> file, std::vector<CommittedTransaction>& out,
                                   CdcParquetFile* info = nullptr);

/// File name for a CDC file: "cdc-<first_commit_lsn, 20 digits>.parquet", so names sort by LSN.
[[nodiscard]] std::string cdc_parquet_file_name(Lsn first_commit_lsn);

/// The resume position recorded in a directory of CDC files: the largest end_lsn over files
/// with a valid footer. Torn or foreign files are skipped. `out` is kInvalidLsn if none.
std::error_code latest_cdc_parquet_position(const std::filesystem::path& directory, Lsn& out);

#if defined(_WIN32)
/// A CdcFileFactory writing cdc_parquet_file_name() files into `directory` through
/// FileLogStorage (durable sync on close). Win32 only, like FileLogStorage.
[[nodiscard]] CdcFileFactory directory_file_factory(std::filesystem::path directory);
#endif

}  // namespace blackbox::storage::parquet
