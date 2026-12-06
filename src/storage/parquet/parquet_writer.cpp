#include "blackbox/storage/parquet/parquet_writer.hpp"

#include "encoding.hpp"
#include "format.hpp"
#include "thrift_compact.hpp"

#include <algorithm>
#include <cstring>
#include <limits>
#include <set>
#include <string_view>
#include <unordered_map>

namespace blackbox::storage::parquet {

using detail::CompactWriter;
using detail::CType;

// ----------------------------------------------------------------------------------------------
// Small public helpers
// ----------------------------------------------------------------------------------------------

const char* to_string(PhysicalType type) noexcept {
    switch (type) {
        case PhysicalType::int32: return "INT32";
        case PhysicalType::int64: return "INT64";
        case PhysicalType::byte_array: return "BYTE_ARRAY";
    }
    return "UNKNOWN";
}

const char* to_string(Encoding encoding) noexcept {
    switch (encoding) {
        case Encoding::plain: return "PLAIN";
        case Encoding::plain_dictionary: return "PLAIN_DICTIONARY";
        case Encoding::rle: return "RLE";
        case Encoding::bit_packed: return "BIT_PACKED";
        case Encoding::rle_dictionary: return "RLE_DICTIONARY";
    }
    return "UNKNOWN";
}

Value text_value(std::string_view text) noexcept { return std::as_bytes(std::span(text.data(), text.size())); }

OwnedValue owned_text(std::string_view text) {
    const auto bytes = std::as_bytes(std::span(text.data(), text.size()));
    return std::vector<std::byte>(bytes.begin(), bytes.end());
}

std::error_code validate_schema(const Schema& schema) {
    if (schema.columns.empty()) {
        return StorageErrc::invalid_argument;
    }
    std::set<std::string> names;
    std::set<std::int32_t> ids;
    for (const Column& column : schema.columns) {
        if (column.field_id && (*column.field_id < 0 || !ids.insert(*column.field_id).second)) {
            return StorageErrc::invalid_argument;
        }
        if (column.name.empty() || !names.insert(column.name).second) {
            return StorageErrc::invalid_argument;
        }
        if (column.type != PhysicalType::int32 && column.type != PhysicalType::int64 &&
            column.type != PhysicalType::byte_array) {
            return StorageErrc::invalid_argument;
        }
        if (column.utf8 && column.type != PhysicalType::byte_array) {
            return StorageErrc::invalid_argument;
        }
    }
    return {};
}

std::error_code MemoryByteSink::append(std::span<const std::byte> data) {
    bytes_.insert(bytes_.end(), data.begin(), data.end());
    return {};
}

std::error_code MemoryByteSink::sync() {
    synced_ = true;
    return {};
}

std::unique_ptr<StorageByteSink> StorageByteSink::open(LogStorage& storage, std::error_code& ec) {
    ec = storage.truncate(0);
    if (ec) {
        return nullptr;
    }
    return std::unique_ptr<StorageByteSink>(new StorageByteSink(storage));
}

std::error_code StorageByteSink::append(std::span<const std::byte> data) {
    if (std::error_code ec = storage_.write_at(offset_, data)) {
        return ec;
    }
    offset_ += data.size();
    return {};
}

std::error_code StorageByteSink::sync() { return storage_.sync(); }

// ----------------------------------------------------------------------------------------------
// Buffers and statistics
// ----------------------------------------------------------------------------------------------

namespace {

/// Statistics over a set of non-null values, already in their Parquet byte encoding.
struct Stats {
    bool has_min_max{false};
    std::vector<std::byte> min;
    std::vector<std::byte> max;
    std::int64_t null_count{0};
    std::optional<std::int64_t> distinct_count;
};

void write_stats(CompactWriter& out, std::int16_t id, const Stats& stats) {
    out.field_struct(id);
    out.field_i64(detail::kStatsNullCount, stats.null_count);
    if (stats.distinct_count) {
        out.field_i64(detail::kStatsDistinctCount, *stats.distinct_count);
    }
    if (stats.has_min_max) {
        out.field_binary(detail::kStatsMaxValue, stats.max);
        out.field_binary(detail::kStatsMinValue, stats.min);
    }
    out.end_struct();
}

bool bytes_less(std::span<const std::byte> a, std::span<const std::byte> b) noexcept {
    return std::lexicographical_compare(a.begin(), a.end(), b.begin(), b.end(), [](std::byte x, std::byte y) {
        return static_cast<std::uint8_t>(x) < static_cast<std::uint8_t>(y);
    });
}

std::vector<std::byte> int_stat_bytes(PhysicalType type, std::int64_t value) {
    std::vector<std::byte> out;
    if (type == PhysicalType::int32) {
        detail::put_le32(out, static_cast<std::uint32_t>(static_cast<std::int32_t>(value)));
    } else {
        detail::put_le64(out, static_cast<std::uint64_t>(value));
    }
    return out;
}

}  // namespace

struct ParquetWriter::ColumnBuffer {
    std::vector<std::uint32_t> defined;  // per row: 1 = value present (optional columns only)
    std::vector<std::int64_t> ints;      // int32 / int64 values
    std::vector<std::byte> data;         // byte_array values, concatenated
    std::vector<std::size_t> offsets{0};  // byte_array value i is data[offsets[i], offsets[i + 1])
    std::size_t rows{0};

    [[nodiscard]] std::size_t values(PhysicalType type) const noexcept {
        return type == PhysicalType::byte_array ? offsets.size() - 1 : ints.size();
    }
    [[nodiscard]] std::span<const std::byte> bytes_at(std::size_t i) const noexcept {
        return std::span(data).subspan(offsets[i], offsets[i + 1] - offsets[i]);
    }
    void clear() {
        defined.clear();
        ints.clear();
        data.clear();
        offsets.assign(1, 0);
        rows = 0;
    }
};

struct ParquetWriter::ChunkMeta {
    std::int64_t start{0};
    std::int64_t data_page_offset{0};
    std::optional<std::int64_t> dictionary_page_offset;
    std::int64_t total_size{0};
    std::int64_t num_values{0};
    std::vector<Encoding> encodings;
    Stats stats;
};

// ----------------------------------------------------------------------------------------------
// Writer
// ----------------------------------------------------------------------------------------------

std::unique_ptr<ParquetWriter> ParquetWriter::open(ByteSink& sink, Schema schema, const WriterOptions& options,
                                                   std::error_code& ec) {
    ec = validate_schema(schema);
    if (ec) {
        return nullptr;
    }
    if (options.row_group_rows == 0 || options.page_bytes == 0 || options.row_group_bytes == 0 ||
        options.row_group_rows > static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max())) {
        ec = StorageErrc::invalid_argument;
        return nullptr;
    }
    std::unique_ptr<ParquetWriter> writer(new ParquetWriter(sink, std::move(schema), options));
    ec = writer->write(detail::kMagic);
    if (ec) {
        return nullptr;
    }
    return writer;
}

ParquetWriter::ParquetWriter(ByteSink& sink, Schema schema, const WriterOptions& options)
    : sink_(sink), schema_(std::move(schema)), options_(options), columns_(schema_.columns.size()) {}

ParquetWriter::~ParquetWriter() = default;

std::error_code ParquetWriter::write(std::span<const std::byte> bytes) {
    if (failure_) {
        return failure_;
    }
    if (std::error_code ec = sink_.append(bytes)) {
        failure_ = ec;
        return ec;
    }
    offset_ += bytes.size();
    stats_.bytes_written += bytes.size();
    return {};
}

void ParquetWriter::set_metadata(std::string key, std::string value) {
    for (auto& [k, v] : metadata_) {
        if (k == key) {
            v = std::move(value);
            return;
        }
    }
    metadata_.emplace_back(std::move(key), std::move(value));
}

std::error_code ParquetWriter::append_row(std::span<const Value> row) {
    if (closed_) {
        return StorageErrc::closed;
    }
    if (failure_) {
        return failure_;
    }
    if (row.size() != schema_.columns.size()) {
        return StorageErrc::schema_mismatch;
    }
    std::size_t added = 0;
    for (std::size_t c = 0; c < row.size(); ++c) {
        const Column& column = schema_.columns[c];
        const Value& value = row[c];
        if (std::holds_alternative<std::monostate>(value)) {
            if (column.repetition != Repetition::optional) {
                return StorageErrc::schema_mismatch;
            }
            continue;
        }
        switch (column.type) {
            case PhysicalType::int32:
                if (!std::holds_alternative<std::int32_t>(value)) {
                    return StorageErrc::schema_mismatch;
                }
                added += 4;
                break;
            case PhysicalType::int64:
                if (!std::holds_alternative<std::int64_t>(value)) {
                    return StorageErrc::schema_mismatch;
                }
                added += 8;
                break;
            case PhysicalType::byte_array: {
                const auto* bytes = std::get_if<std::span<const std::byte>>(&value);
                if (bytes == nullptr ||
                    bytes->size() > static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max())) {
                    return StorageErrc::schema_mismatch;
                }
                added += 4 + bytes->size();
                break;
            }
        }
    }
    // Validated: now the row goes in, all or nothing.
    for (std::size_t c = 0; c < row.size(); ++c) {
        const Column& column = schema_.columns[c];
        ColumnBuffer& buffer = columns_[c];
        const Value& value = row[c];
        const bool present = !std::holds_alternative<std::monostate>(value);
        if (column.repetition == Repetition::optional) {
            buffer.defined.push_back(present ? 1u : 0u);
        }
        ++buffer.rows;
        if (!present) {
            continue;
        }
        if (const auto* i32 = std::get_if<std::int32_t>(&value)) {
            buffer.ints.push_back(*i32);
        } else if (const auto* i64 = std::get_if<std::int64_t>(&value)) {
            buffer.ints.push_back(*i64);
        } else {
            const auto bytes = std::get<std::span<const std::byte>>(value);
            buffer.data.insert(buffer.data.end(), bytes.begin(), bytes.end());
            buffer.offsets.push_back(buffer.data.size());
        }
    }
    ++buffered_rows_;
    buffered_bytes_ += added + row.size();
    if (buffered_rows_ >= options_.row_group_rows || buffered_bytes_ >= options_.row_group_bytes) {
        return flush_row_group();
    }
    return {};
}

std::error_code ParquetWriter::flush_row_group() {
    if (closed_) {
        return StorageErrc::closed;
    }
    if (failure_) {
        return failure_;
    }
    if (buffered_rows_ == 0) {
        return {};
    }
    std::vector<ColumnChunkReport> reports(columns_.size());
    for (std::size_t c = 0; c < columns_.size(); ++c) {
        ChunkMeta meta;
        if (std::error_code ec = write_chunk(c, columns_[c], meta, reports[c])) {
            failure_ = ec;
            return ec;
        }
        row_groups_.push_back(std::move(meta));
        columns_[c].clear();
    }
    row_group_rows_.push_back(buffered_rows_);
    stats_.rows += buffered_rows_;
    ++stats_.row_groups;
    stats_.chunks.push_back(std::move(reports));
    buffered_rows_ = 0;
    buffered_bytes_ = 0;
    return {};
}

std::error_code ParquetWriter::write_chunk(std::size_t column_index, ColumnBuffer& buffer, ChunkMeta& meta,
                                           ColumnChunkReport& report) {
    const Column& column = schema_.columns[column_index];
    const PhysicalType type = column.type;
    const bool optional = column.repetition == Repetition::optional;
    const std::size_t value_count = buffer.values(type);

    const auto plain_size = [&](std::size_t i) -> std::size_t {
        switch (type) {
            case PhysicalType::int32: return 4;
            case PhysicalType::int64: return 8;
            case PhysicalType::byte_array: return 4 + (buffer.offsets[i + 1] - buffer.offsets[i]);
        }
        return 0;
    };
    const auto put_plain = [&](std::size_t i, std::vector<std::byte>& out) {
        switch (type) {
            case PhysicalType::int32:
                detail::put_le32(out, static_cast<std::uint32_t>(static_cast<std::int32_t>(buffer.ints[i])));
                break;
            case PhysicalType::int64: detail::put_le64(out, static_cast<std::uint64_t>(buffer.ints[i])); break;
            case PhysicalType::byte_array: {
                const auto bytes = buffer.bytes_at(i);
                detail::put_le32(out, static_cast<std::uint32_t>(bytes.size()));
                out.insert(out.end(), bytes.begin(), bytes.end());
                break;
            }
        }
    };
    // Statistics over non-null values [first, last) plus `nulls`.
    const auto stats_for = [&](std::size_t first, std::size_t last, std::int64_t nulls) {
        Stats stats;
        stats.null_count = nulls;
        if (first == last) {
            return stats;
        }
        if (type == PhysicalType::byte_array) {
            std::size_t lo = first;
            std::size_t hi = first;
            for (std::size_t i = first + 1; i < last; ++i) {
                if (bytes_less(buffer.bytes_at(i), buffer.bytes_at(lo))) {
                    lo = i;
                }
                if (bytes_less(buffer.bytes_at(hi), buffer.bytes_at(i))) {
                    hi = i;
                }
            }
            const auto min = buffer.bytes_at(lo);
            const auto max = buffer.bytes_at(hi);
            if (min.size() <= options_.max_statistics_bytes && max.size() <= options_.max_statistics_bytes) {
                stats.has_min_max = true;
                stats.min.assign(min.begin(), min.end());
                stats.max.assign(max.begin(), max.end());
            }
        } else {
            const auto [lo, hi] = std::minmax_element(buffer.ints.begin() + static_cast<std::ptrdiff_t>(first),
                                                      buffer.ints.begin() + static_cast<std::ptrdiff_t>(last));
            stats.has_min_max = true;
            stats.min = int_stat_bytes(type, *lo);
            stats.max = int_stat_bytes(type, *hi);
        }
        return stats;
    };

    // --- Dictionary decision -------------------------------------------------------------------
    std::size_t plain_total = 0;
    for (std::size_t i = 0; i < value_count; ++i) {
        plain_total += plain_size(i);
    }
    bool use_dictionary = false;
    std::vector<std::size_t> entries;    // value index of each dictionary entry's first occurrence
    std::vector<std::uint32_t> indices;  // per non-null value
    int bit_width = 1;
    if (options_.dictionary && value_count > 0) {
        std::size_t dictionary_bytes = 0;
        bool overflow = false;
        indices.reserve(value_count);
        // High-cardinality columns (ids, LSNs, blobs) would end up PLAIN anyway: give up once a
        // sample shows mostly distinct values, instead of hashing the whole chunk.
        constexpr std::size_t kSample = 1024;
        const auto add = [&](auto& map, auto key, std::size_t i) {
            const auto [it, inserted] = map.try_emplace(key, static_cast<std::uint32_t>(entries.size()));
            if (inserted) {
                entries.push_back(i);
                dictionary_bytes += plain_size(i);
            }
            indices.push_back(it->second);
            if ((i + 1) % kSample == 0 && entries.size() * 4 > (i + 1) * 3) {
                overflow = true;
            }
        };
        if (type == PhysicalType::byte_array) {
            std::unordered_map<std::string_view, std::uint32_t> map;
            for (std::size_t i = 0; i < value_count && !overflow; ++i) {
                const auto bytes = buffer.bytes_at(i);
                add(map, std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()), i);
                overflow = overflow || dictionary_bytes > options_.max_dictionary_bytes;
            }
        } else {
            std::unordered_map<std::int64_t, std::uint32_t> map;
            for (std::size_t i = 0; i < value_count && !overflow; ++i) {
                add(map, buffer.ints[i], i);
                overflow = overflow || dictionary_bytes > options_.max_dictionary_bytes;
            }
        }
        if (!overflow) {
            bit_width = detail::bit_width_for(static_cast<std::uint32_t>(entries.size() - 1));
            const std::size_t index_bytes = (value_count * static_cast<std::size_t>(bit_width) + 7) / 8 + 16;
            use_dictionary = dictionary_bytes + index_bytes < plain_total;
        }
        if (!use_dictionary) {
            entries.clear();
            indices.clear();
        }
    }

    meta.start = static_cast<std::int64_t>(offset_);
    meta.num_values = static_cast<std::int64_t>(buffer.rows);
    const auto write_page = [&](std::vector<std::byte>& header, std::span<const std::byte> body) {
        report.bytes += header.size() + body.size();
        if (std::error_code ec = write(header)) {
            return ec;
        }
        return write(body);
    };
    const auto page_header = [&](std::vector<std::byte>& header, detail::PageType page_type,
                                 std::span<const std::byte> body) {
        CompactWriter out(header);
        out.begin_struct();
        out.field_i32(detail::kPageType, static_cast<std::int32_t>(page_type));
        out.field_i32(detail::kPageUncompressedSize, static_cast<std::int32_t>(body.size()));
        out.field_i32(detail::kPageCompressedSize, static_cast<std::int32_t>(body.size()));
        if (options_.page_checksums) {
            out.field_i32(detail::kPageCrc, static_cast<std::int32_t>(detail::crc32(body)));
        }
        return out;  // the caller adds the type-specific header and closes the struct
    };

    // --- Dictionary page -------------------------------------------------------------------------
    if (use_dictionary) {
        std::vector<std::byte> body;
        for (const std::size_t i : entries) {
            put_plain(i, body);
        }
        if (body.size() > static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max())) {
            return StorageErrc::invalid_argument;
        }
        std::vector<std::byte> header;
        CompactWriter out = page_header(header, detail::PageType::dictionary_page, body);
        out.field_struct(detail::kPageDictionaryHeader);
        out.field_i32(detail::kDictNumValues, static_cast<std::int32_t>(entries.size()));
        out.field_i32(detail::kDictEncoding, static_cast<std::int32_t>(Encoding::plain));
        out.end_struct();
        out.end_struct();
        meta.dictionary_page_offset = static_cast<std::int64_t>(offset_);
        if (std::error_code ec = write_page(header, body)) {
            return ec;
        }
        report.dictionary_entries = entries.size();
    }

    // --- Data pages ------------------------------------------------------------------------------
    const Encoding value_encoding = use_dictionary ? Encoding::rle_dictionary : Encoding::plain;
    meta.data_page_offset = static_cast<std::int64_t>(offset_);
    const std::size_t page_bits = options_.page_bytes * 8;
    std::size_t row = 0;
    std::size_t value = 0;
    std::int64_t chunk_nulls = 0;
    do {
        // Choose the page's rows: stop once its values' encoded size reaches the target.
        const std::size_t first_row = row;
        const std::size_t first_value = value;
        std::size_t bits = 0;
        while (row < buffer.rows && (row == first_row || bits < page_bits)) {
            const bool present = !optional || buffer.defined[row] != 0;
            if (present) {
                bits += use_dictionary ? static_cast<std::size_t>(bit_width) : plain_size(value) * 8;
                ++value;
            }
            bits += optional ? 1 : 0;
            ++row;
        }
        const std::size_t rows_in_page = row - first_row;
        const auto nulls = static_cast<std::int64_t>(rows_in_page - (value - first_value));
        chunk_nulls += nulls;

        std::vector<std::byte> body;
        if (optional) {
            std::vector<std::byte> levels;
            detail::encode_rle_hybrid(std::span(buffer.defined).subspan(first_row, rows_in_page), 1, levels);
            detail::put_le32(body, static_cast<std::uint32_t>(levels.size()));
            body.insert(body.end(), levels.begin(), levels.end());
        }
        if (use_dictionary) {
            body.push_back(static_cast<std::byte>(bit_width));
            detail::encode_rle_hybrid(std::span(indices).subspan(first_value, value - first_value), bit_width, body);
        } else {
            for (std::size_t i = first_value; i < value; ++i) {
                put_plain(i, body);
            }
        }
        if (body.size() > static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max())) {
            return StorageErrc::invalid_argument;
        }
        std::vector<std::byte> header;
        CompactWriter out = page_header(header, detail::PageType::data_page, body);
        out.field_struct(detail::kPageDataHeader);
        out.field_i32(detail::kDataNumValues, static_cast<std::int32_t>(rows_in_page));
        out.field_i32(detail::kDataEncoding, static_cast<std::int32_t>(value_encoding));
        out.field_i32(detail::kDataDefinitionEncoding, static_cast<std::int32_t>(Encoding::rle));
        out.field_i32(detail::kDataRepetitionEncoding, static_cast<std::int32_t>(Encoding::rle));
        write_stats(out, detail::kDataStatistics, stats_for(first_value, value, nulls));
        out.end_struct();
        out.end_struct();
        if (std::error_code ec = write_page(header, body)) {
            return ec;
        }
        ++report.pages;
    } while (row < buffer.rows);

    meta.total_size = static_cast<std::int64_t>(offset_) - meta.start;
    meta.stats = stats_for(0, value_count, chunk_nulls);
    if (use_dictionary) {
        meta.stats.distinct_count = static_cast<std::int64_t>(entries.size());
        meta.encodings = {Encoding::plain, Encoding::rle_dictionary};
    } else {
        meta.encodings = {Encoding::plain};
    }
    if (optional) {
        meta.encodings.push_back(Encoding::rle);
    }
    report.encoding = value_encoding;
    return {};
}

std::error_code ParquetWriter::write_footer() {
    const std::size_t columns = schema_.columns.size();
    std::vector<std::byte> footer;
    CompactWriter out(footer);
    out.begin_struct();
    out.field_i32(detail::kFileVersion, 2);

    out.field_list(detail::kFileSchema, CType::structure, columns + 1);
    out.list_struct();
    out.field_string(detail::kSchemaName, "schema");
    out.field_i32(detail::kSchemaNumChildren, static_cast<std::int32_t>(columns));
    out.end_struct();
    for (const Column& column : schema_.columns) {
        out.list_struct();
        out.field_i32(detail::kSchemaType, static_cast<std::int32_t>(column.type));
        out.field_i32(detail::kSchemaRepetition, static_cast<std::int32_t>(column.repetition));
        out.field_string(detail::kSchemaName, column.name);
        if (column.utf8) {
            out.field_i32(detail::kSchemaConvertedType, detail::kConvertedUtf8);
        }
        if (column.field_id) {
            out.field_i32(detail::kSchemaFieldId, *column.field_id);
        }
        if (column.utf8) {
            out.field_struct(detail::kSchemaLogicalType);
            out.field_struct(detail::kLogicalString);
            out.end_struct();
            out.end_struct();
        }
        out.end_struct();
    }

    std::int64_t total_rows = 0;
    for (const std::uint64_t rows : row_group_rows_) {
        total_rows += static_cast<std::int64_t>(rows);
    }
    out.field_i64(detail::kFileNumRows, total_rows);

    out.field_list(detail::kFileRowGroups, CType::structure, row_group_rows_.size());
    for (std::size_t g = 0; g < row_group_rows_.size(); ++g) {
        const auto chunks = std::span(row_groups_).subspan(g * columns, columns);
        std::int64_t total_size = 0;
        for (const ChunkMeta& chunk : chunks) {
            total_size += chunk.total_size;
        }
        out.list_struct();
        out.field_list(detail::kRowGroupColumns, CType::structure, columns);
        for (std::size_t c = 0; c < columns; ++c) {
            const ChunkMeta& chunk = chunks[c];
            const Column& column = schema_.columns[c];
            out.list_struct();
            out.field_i64(detail::kChunkFileOffset, chunk.start);
            out.field_struct(detail::kChunkMetaData);
            out.field_i32(detail::kMetaType, static_cast<std::int32_t>(column.type));
            out.field_list(detail::kMetaEncodings, CType::i32, chunk.encodings.size());
            for (const Encoding encoding : chunk.encodings) {
                out.list_i32(static_cast<std::int32_t>(encoding));
            }
            out.field_list(detail::kMetaPath, CType::binary, 1);
            out.list_string(column.name);
            out.field_i32(detail::kMetaCodec, detail::kCodecUncompressed);
            out.field_i64(detail::kMetaNumValues, chunk.num_values);
            out.field_i64(detail::kMetaUncompressedSize, chunk.total_size);
            out.field_i64(detail::kMetaCompressedSize, chunk.total_size);
            out.field_i64(detail::kMetaDataPageOffset, chunk.data_page_offset);
            if (chunk.dictionary_page_offset) {
                out.field_i64(detail::kMetaDictionaryPageOffset, *chunk.dictionary_page_offset);
            }
            write_stats(out, detail::kMetaStatistics, chunk.stats);
            out.end_struct();  // ColumnMetaData
            out.end_struct();  // ColumnChunk
        }
        out.field_i64(detail::kRowGroupTotalByteSize, total_size);
        out.field_i64(detail::kRowGroupNumRows, static_cast<std::int64_t>(row_group_rows_[g]));
        out.field_i64(detail::kRowGroupFileOffset, chunks.front().start);
        out.field_i64(detail::kRowGroupTotalCompressedSize, total_size);
        out.end_struct();
    }

    if (!metadata_.empty()) {
        out.field_list(detail::kFileKeyValue, CType::structure, metadata_.size());
        for (const auto& [key, value] : metadata_) {
            out.list_struct();
            out.field_string(detail::kKeyValueKey, key);
            out.field_string(detail::kKeyValueValue, value);
            out.end_struct();
        }
    }
    out.field_string(detail::kFileCreatedBy, options_.created_by);
    out.field_list(detail::kFileColumnOrders, CType::structure, columns);
    for (std::size_t c = 0; c < columns; ++c) {
        out.list_struct();
        out.field_struct(detail::kColumnOrderTypeOrder);
        out.end_struct();
        out.end_struct();
    }
    out.end_struct();

    if (footer.size() > std::numeric_limits<std::uint32_t>::max()) {
        return StorageErrc::invalid_argument;
    }
    detail::put_le32(footer, static_cast<std::uint32_t>(footer.size()));
    footer.insert(footer.end(), detail::kMagic.begin(), detail::kMagic.end());
    return write(footer);
}

std::error_code ParquetWriter::close() {
    if (closed_) {
        return StorageErrc::closed;
    }
    if (std::error_code ec = flush_row_group()) {
        return ec;
    }
    if (std::error_code ec = write_footer()) {
        return ec;
    }
    if (std::error_code ec = sink_.sync()) {
        failure_ = ec;
        return ec;
    }
    closed_ = true;
    return {};
}

}  // namespace blackbox::storage::parquet
