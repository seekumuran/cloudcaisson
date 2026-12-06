#pragma once

// Native Apache Parquet writer (format 2.x, flat schemas, uncompressed codec).
//
// File layout:   "PAR1" | row group 0 | … | row group N-1 | FileMetaData | u32 len | "PAR1"
// Row group:     one column chunk per column, written column after column.
// Column chunk:  [dictionary page] data page … data page
//
// Each page is a Thrift-compact PageHeader followed by its body. Every header carries the
// CRC-32 of its body.
//
// Encodings, chosen per column chunk:
//   * Dictionary: one PLAIN dictionary page holds the distinct values. The data pages hold
//     RLE_DICTIONARY indices: a bit-width byte, then the RLE/bit-packing hybrid. A chunk uses
//     the dictionary only when it fits max_dictionary_bytes and dictionary + indices come out
//     smaller than PLAIN. High-cardinality columns therefore fall back to PLAIN on their own,
//     and building stops early once a 1024-value sample is more than 3/4 distinct.
//   * PLAIN: int32/int64 are little-endian; byte arrays are a u32 length + bytes.
//   * Definition levels (optional columns only): RLE hybrid, bit width 1, with a u32 length
//     prefix (data page v1).
//
// Statistics: min_value / max_value / null_count go on every data page and every column
// chunk. distinct_count goes on dictionary-encoded chunks. Integers compare signed; byte
// arrays compare unsigned-lexicographically, per the footer's TypeDefinedOrder column orders.
// A min or max longer than max_statistics_bytes is left out rather than truncated.
//
// A row group is buffered in memory column by column, then encoded and written in one go
// when it reaches row_group_rows or row_group_bytes. close() writes the footer and syncs the
// sink. A file that was never closed has no footer, and readers reject it.

#include "blackbox/storage/log_storage.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

namespace blackbox::storage::parquet {

/// Parquet physical types this writer supports (values are the format's Type enum).
enum class PhysicalType : std::uint8_t {
    int32 = 1,
    int64 = 2,
    byte_array = 6,
};

enum class Repetition : std::uint8_t {
    required = 0,
    optional = 1,
};

/// Parquet Encoding enum values.
enum class Encoding : std::uint8_t {
    plain = 0,
    plain_dictionary = 2,
    rle = 3,
    bit_packed = 4,
    rle_dictionary = 8,
};

[[nodiscard]] const char* to_string(PhysicalType type) noexcept;
[[nodiscard]] const char* to_string(Encoding encoding) noexcept;

struct Column {
    std::string name;
    PhysicalType type{PhysicalType::int64};
    Repetition repetition{Repetition::required};
    /// byte_array only: annotate as STRING (UTF-8).
    bool utf8{false};
    /// SchemaElement.field_id: how Iceberg and other id-based readers map the column.
    std::optional<std::int32_t> field_id;
    friend bool operator==(const Column&, const Column&) = default;
};

struct Schema {
    std::vector<Column> columns;
    friend bool operator==(const Schema&, const Schema&) = default;
};

/// Checks a schema: at least one column, unique non-empty names, utf8 only on byte_array.
std::error_code validate_schema(const Schema& schema);

/// A cell handed to the writer. monostate is null. Byte arrays are borrowed for the call.
using Value = std::variant<std::monostate, std::int32_t, std::int64_t, std::span<const std::byte>>;
/// A cell read back: byte arrays are owned.
using OwnedValue = std::variant<std::monostate, std::int32_t, std::int64_t, std::vector<std::byte>>;

[[nodiscard]] Value text_value(std::string_view text) noexcept;
[[nodiscard]] OwnedValue owned_text(std::string_view text);

/// Where the file's bytes go: appended in order, then synced once at close().
class ByteSink {
public:
    ByteSink() = default;
    virtual ~ByteSink() = default;
    ByteSink(const ByteSink&) = delete;
    ByteSink& operator=(const ByteSink&) = delete;

    virtual std::error_code append(std::span<const std::byte> data) = 0;
    virtual std::error_code sync() = 0;
};

class MemoryByteSink final : public ByteSink {
public:
    std::error_code append(std::span<const std::byte> data) override;
    std::error_code sync() override;
    [[nodiscard]] const std::vector<std::byte>& bytes() const noexcept { return bytes_; }
    [[nodiscard]] bool synced() const noexcept { return synced_; }

private:
    std::vector<std::byte> bytes_;
    bool synced_{false};
};

/// Appends to a LogStorage (for example a FileLogStorage) from offset 0, truncating whatever
/// it held, and makes the bytes durable with LogStorage::sync().
class StorageByteSink final : public ByteSink {
public:
    [[nodiscard]] static std::unique_ptr<StorageByteSink> open(LogStorage& storage, std::error_code& ec);
    std::error_code append(std::span<const std::byte> data) override;
    std::error_code sync() override;

private:
    explicit StorageByteSink(LogStorage& storage) noexcept : storage_(storage) {}
    LogStorage& storage_;
    std::uint64_t offset_{0};
};

struct WriterOptions {
    std::size_t row_group_rows{128 * 1024};
    /// Buffered bytes (values + levels) that also close a row group.
    std::size_t row_group_bytes{64u << 20};
    /// Target encoded size of one data page.
    std::size_t page_bytes{1u << 20};
    bool dictionary{true};
    /// Upper bound on a column chunk's dictionary page.
    std::size_t max_dictionary_bytes{1u << 20};
    std::size_t max_statistics_bytes{4096};
    /// Write the CRC-32 of every page body into its header.
    bool page_checksums{true};
    std::string created_by{"blackbox"};
};

/// Per-column-chunk outcome, for tests and observability.
struct ColumnChunkReport {
    Encoding encoding{Encoding::plain};  ///< Data-page value encoding.
    std::size_t pages{0};                ///< Data pages (the dictionary page not included).
    std::size_t dictionary_entries{0};
    std::uint64_t bytes{0};              ///< Headers + bodies.
};

struct WriterStats {
    std::uint64_t rows{0};
    std::uint64_t row_groups{0};
    std::uint64_t bytes_written{0};
    std::vector<std::vector<ColumnChunkReport>> chunks;  ///< [row group][column]
};

class ParquetWriter {
public:
    /// Validates the options and schema and writes the leading magic.
    [[nodiscard]] static std::unique_ptr<ParquetWriter> open(ByteSink& sink, Schema schema, const WriterOptions& options,
                                                             std::error_code& ec);
    ~ParquetWriter();
    ParquetWriter(const ParquetWriter&) = delete;
    ParquetWriter& operator=(const ParquetWriter&) = delete;

    /// Appends one row: one value per column, matching its type; null only where optional.
    /// Fails with schema_mismatch otherwise (the row is not added).
    std::error_code append_row(std::span<const Value> row);
    /// Encodes and writes the buffered rows as a row group, if there are any.
    std::error_code flush_row_group();
    /// Adds (or replaces) a footer key/value pair. Takes effect at close().
    void set_metadata(std::string key, std::string value);
    /// Flushes the last row group, writes the footer and syncs the sink. Later calls fail with
    /// StorageErrc::closed.
    std::error_code close();

    [[nodiscard]] const Schema& schema() const noexcept { return schema_; }
    [[nodiscard]] std::uint64_t buffered_rows() const noexcept { return buffered_rows_; }
    [[nodiscard]] std::size_t buffered_bytes() const noexcept { return buffered_bytes_; }
    [[nodiscard]] const WriterStats& stats() const noexcept { return stats_; }

private:
    struct ColumnBuffer;
    struct ChunkMeta;

    ParquetWriter(ByteSink& sink, Schema schema, const WriterOptions& options);
    std::error_code write(std::span<const std::byte> bytes);
    std::error_code write_chunk(std::size_t column, ColumnBuffer& buffer, ChunkMeta& meta, ColumnChunkReport& report);
    std::error_code write_footer();

    ByteSink& sink_;
    Schema schema_;
    WriterOptions options_;
    std::vector<ColumnBuffer> columns_;
    std::vector<ChunkMeta> row_groups_;  // flattened [row group][column]
    std::vector<std::uint64_t> row_group_rows_;
    std::vector<std::pair<std::string, std::string>> metadata_;
    std::uint64_t buffered_rows_{0};
    std::size_t buffered_bytes_{0};
    std::uint64_t offset_{0};
    std::error_code failure_;
    bool closed_{false};
    WriterStats stats_;
};

}  // namespace blackbox::storage::parquet
