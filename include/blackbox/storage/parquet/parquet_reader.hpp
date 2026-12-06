#pragma once

// Parquet reader for flat files: what ParquetWriter produces, plus the common variants other
// writers emit for the same shapes (PLAIN_DICTIONARY data pages, index pages, missing CRCs).
//
// It reads INT32 / INT64 / BYTE_ARRAY columns, required or optional, uncompressed, data
// page v1. Anything else (nested schemas, repeated fields, other types, compression codecs,
// data page v2) fails with unsupported_format.
//
// Every offset, length, count and level is bounds-checked against the file. A page header
// CRC that is present is verified. Corruption fails with parquet_corrupt, never with
// undefined behaviour.

#include "blackbox/storage/parquet/parquet_writer.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace blackbox::storage::parquet {

struct ColumnStatistics {
    std::optional<OwnedValue> min;
    std::optional<OwnedValue> max;
    std::optional<std::int64_t> null_count;
    std::optional<std::int64_t> distinct_count;
};

struct ColumnChunkInfo {
    std::vector<Encoding> encodings;
    std::int64_t num_values{0};
    std::int64_t data_page_offset{0};
    std::optional<std::int64_t> dictionary_page_offset;
    std::int64_t total_compressed_size{0};
    ColumnStatistics statistics;
};

struct RowGroupInfo {
    std::int64_t num_rows{0};
    std::vector<ColumnChunkInfo> columns;
};

struct FileMetadata {
    Schema schema;
    std::int64_t num_rows{0};
    std::vector<RowGroupInfo> row_groups;
    std::vector<std::pair<std::string, std::string>> key_value;
    std::string created_by;

    [[nodiscard]] std::optional<std::string> value(std::string_view key) const;
};

struct ReadStats {
    std::uint64_t data_pages{0};
    std::uint64_t dictionary_pages{0};
    std::uint64_t checksums_verified{0};
};

class ParquetReader {
public:
    /// Parses the footer of `file`, which must outlive the reader.
    [[nodiscard]] static std::unique_ptr<ParquetReader> open(std::span<const std::byte> file, std::error_code& ec);

    [[nodiscard]] const FileMetadata& metadata() const noexcept { return metadata_; }
    /// Decodes one column chunk: one value per row (monostate for nulls).
    std::error_code read_column(std::size_t row_group, std::size_t column, std::vector<OwnedValue>& out);
    /// Decodes every row of the file, row-major.
    std::error_code read_rows(std::vector<std::vector<OwnedValue>>& rows);
    [[nodiscard]] const ReadStats& stats() const noexcept { return stats_; }

private:
    explicit ParquetReader(std::span<const std::byte> file) noexcept : file_(file) {}
    std::error_code parse_footer();

    std::span<const std::byte> file_;
    std::size_t data_end_{0};  // first footer byte
    FileMetadata metadata_;
    ReadStats stats_;
};

}  // namespace blackbox::storage::parquet
