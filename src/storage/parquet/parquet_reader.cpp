#include "blackbox/storage/parquet/parquet_reader.hpp"

#include "encoding.hpp"
#include "format.hpp"
#include "thrift_compact.hpp"

#include <algorithm>
#include <limits>

namespace blackbox::storage::parquet {

using detail::CompactReader;
using detail::CType;

std::optional<std::string> FileMetadata::value(std::string_view key) const {
    for (const auto& [k, v] : key_value) {
        if (k == key) {
            return v;
        }
    }
    return std::nullopt;
}

namespace {

/// Reads a value of the expected type, or marks the reader failed.
std::int32_t want_i32(CompactReader& in, CType type) {
    if (type != CType::i32) {
        in.fail();
        return 0;
    }
    return in.read_i32();
}

std::int64_t want_i64(CompactReader& in, CType type) {
    if (type != CType::i64) {
        in.fail();
        return 0;
    }
    return in.read_i64();
}

std::string want_string(CompactReader& in, CType type) {
    if (type != CType::binary) {
        in.fail();
        return {};
    }
    return in.read_string();
}

std::vector<std::byte> want_binary(CompactReader& in, CType type) {
    if (type != CType::binary) {
        in.fail();
        return {};
    }
    return in.read_binary();
}

bool want_struct(CompactReader& in, CType type) {
    if (type != CType::structure) {
        in.fail();
        return false;
    }
    in.begin_struct();
    return in.ok();
}

/// Reads a list header that must hold `element`s.
std::size_t want_list(CompactReader& in, CType type, CType element) {
    if (type != CType::list) {
        in.fail();
        return 0;
    }
    CType actual = CType::stop;
    std::size_t size = 0;
    in.read_list(actual, size);
    if (in.ok() && size > 0 && actual != element) {
        in.fail();
        return 0;
    }
    return in.ok() ? size : 0;
}

struct RawStats {
    std::optional<std::vector<std::byte>> min_value;
    std::optional<std::vector<std::byte>> max_value;
    std::optional<std::int64_t> null_count;
    std::optional<std::int64_t> distinct_count;
};

void parse_stats(CompactReader& in, RawStats& out) {
    CType type = CType::stop;
    std::int16_t id = 0;
    while (in.ok() && in.next_field(type, id)) {
        switch (id) {
            case detail::kStatsNullCount: out.null_count = want_i64(in, type); break;
            case detail::kStatsDistinctCount: out.distinct_count = want_i64(in, type); break;
            case detail::kStatsMaxValue: out.max_value = want_binary(in, type); break;
            case detail::kStatsMinValue: out.min_value = want_binary(in, type); break;
            default: in.skip(type); break;
        }
    }
    in.end_struct();
}

std::optional<OwnedValue> stat_value(PhysicalType type, const std::optional<std::vector<std::byte>>& raw, bool& bad) {
    if (!raw) {
        return std::nullopt;
    }
    switch (type) {
        case PhysicalType::int32:
            if (raw->size() != 4) {
                bad = true;
                return std::nullopt;
            }
            return OwnedValue{static_cast<std::int32_t>(detail::get_le32(*raw))};
        case PhysicalType::int64:
            if (raw->size() != 8) {
                bad = true;
                return std::nullopt;
            }
            return OwnedValue{static_cast<std::int64_t>(detail::get_le64(*raw))};
        case PhysicalType::byte_array: return OwnedValue{*raw};
    }
    bad = true;
    return std::nullopt;
}

struct PageHeader {
    std::int32_t type{-1};
    std::int32_t uncompressed_size{-1};
    std::int32_t compressed_size{-1};
    std::optional<std::int32_t> crc;
    // data page v1
    bool has_data{false};
    std::int32_t num_values{-1};
    std::int32_t encoding{-1};
    std::int32_t definition_encoding{-1};
    // dictionary page
    bool has_dictionary{false};
    std::int32_t dictionary_values{-1};
    std::int32_t dictionary_encoding{-1};
};

void parse_page_header(CompactReader& in, PageHeader& out) {
    in.begin_struct();
    CType type = CType::stop;
    std::int16_t id = 0;
    while (in.ok() && in.next_field(type, id)) {
        switch (id) {
            case detail::kPageType: out.type = want_i32(in, type); break;
            case detail::kPageUncompressedSize: out.uncompressed_size = want_i32(in, type); break;
            case detail::kPageCompressedSize: out.compressed_size = want_i32(in, type); break;
            case detail::kPageCrc: out.crc = want_i32(in, type); break;
            case detail::kPageDataHeader:
                if (!want_struct(in, type)) {
                    break;
                }
                out.has_data = true;
                while (in.ok() && in.next_field(type, id)) {
                    switch (id) {
                        case detail::kDataNumValues: out.num_values = want_i32(in, type); break;
                        case detail::kDataEncoding: out.encoding = want_i32(in, type); break;
                        case detail::kDataDefinitionEncoding: out.definition_encoding = want_i32(in, type); break;
                        default: in.skip(type); break;
                    }
                }
                in.end_struct();
                break;
            case detail::kPageDictionaryHeader:
                if (!want_struct(in, type)) {
                    break;
                }
                out.has_dictionary = true;
                while (in.ok() && in.next_field(type, id)) {
                    switch (id) {
                        case detail::kDictNumValues: out.dictionary_values = want_i32(in, type); break;
                        case detail::kDictEncoding: out.dictionary_encoding = want_i32(in, type); break;
                        default: in.skip(type); break;
                    }
                }
                in.end_struct();
                break;
            default: in.skip(type); break;
        }
    }
    in.end_struct();
}

/// Decodes `count` PLAIN values from the front of `in`; `used` receives the bytes consumed.
bool decode_plain(PhysicalType type, std::span<const std::byte> in, std::size_t count, std::vector<OwnedValue>& out,
                  std::size_t& used) {
    std::size_t pos = 0;
    for (std::size_t i = 0; i < count; ++i) {
        switch (type) {
            case PhysicalType::int32:
                if (in.size() - pos < 4) {
                    return false;
                }
                out.emplace_back(static_cast<std::int32_t>(detail::get_le32(in.subspan(pos))));
                pos += 4;
                break;
            case PhysicalType::int64:
                if (in.size() - pos < 8) {
                    return false;
                }
                out.emplace_back(static_cast<std::int64_t>(detail::get_le64(in.subspan(pos))));
                pos += 8;
                break;
            case PhysicalType::byte_array: {
                if (in.size() - pos < 4) {
                    return false;
                }
                const std::uint32_t length = detail::get_le32(in.subspan(pos));
                pos += 4;
                if (length > in.size() - pos) {
                    return false;
                }
                const auto bytes = in.subspan(pos, length);
                out.emplace_back(std::vector<std::byte>(bytes.begin(), bytes.end()));
                pos += length;
                break;
            }
        }
    }
    used = pos;
    return true;
}

}  // namespace

// ----------------------------------------------------------------------------------------------
// Footer
// ----------------------------------------------------------------------------------------------

std::unique_ptr<ParquetReader> ParquetReader::open(std::span<const std::byte> file, std::error_code& ec) {
    std::unique_ptr<ParquetReader> reader(new ParquetReader(file));
    ec = reader->parse_footer();
    if (ec) {
        return nullptr;
    }
    return reader;
}

std::error_code ParquetReader::parse_footer() {
    const std::size_t size = file_.size();
    if (size < detail::kMinFileSize || !std::equal(detail::kMagic.begin(), detail::kMagic.end(), file_.begin()) ||
        !std::equal(detail::kMagic.begin(), detail::kMagic.end(), file_.end() - 4)) {
        return StorageErrc::parquet_corrupt;
    }
    const std::uint32_t footer_size = detail::get_le32(file_.subspan(size - 8));
    if (footer_size > size - detail::kMinFileSize) {
        return StorageErrc::parquet_corrupt;
    }
    data_end_ = size - 8 - footer_size;
    CompactReader in(file_.subspan(data_end_, footer_size));

    struct RawChunk {
        std::int32_t type{-1};
        std::vector<Encoding> encodings;
        std::vector<std::string> path;
        std::int32_t codec{-1};
        std::int64_t num_values{-1};
        std::int64_t data_page_offset{-1};
        std::optional<std::int64_t> dictionary_page_offset;
        std::int64_t compressed_size{-1};
        RawStats stats;
        bool has_meta{false};
        bool external{false};
    };
    struct RawGroup {
        std::int64_t num_rows{-1};
        std::vector<RawChunk> chunks;
    };
    struct RawSchemaElement {
        std::optional<std::int32_t> type;
        std::optional<std::int32_t> repetition;
        std::string name;
        std::optional<std::int32_t> num_children;
        std::optional<std::int32_t> converted_type;
        std::optional<std::int32_t> field_id;
        bool logical_string{false};
        bool logical_other{false};
    };
    std::vector<RawSchemaElement> elements;
    std::vector<RawGroup> groups;
    std::optional<std::int64_t> num_rows;

    CType type = CType::stop;
    std::int16_t id = 0;
    in.begin_struct();
    while (in.ok() && in.next_field(type, id)) {
        switch (id) {
            case detail::kFileSchema: {
                const std::size_t count = want_list(in, type, CType::structure);
                for (std::size_t i = 0; i < count && in.ok(); ++i) {
                    RawSchemaElement element;
                    in.begin_struct();
                    while (in.ok() && in.next_field(type, id)) {
                        switch (id) {
                            case detail::kSchemaType: element.type = want_i32(in, type); break;
                            case detail::kSchemaRepetition: element.repetition = want_i32(in, type); break;
                            case detail::kSchemaName: element.name = want_string(in, type); break;
                            case detail::kSchemaNumChildren: element.num_children = want_i32(in, type); break;
                            case detail::kSchemaConvertedType: element.converted_type = want_i32(in, type); break;
                            case detail::kSchemaFieldId: element.field_id = want_i32(in, type); break;
                            case detail::kSchemaLogicalType: {
                                if (!want_struct(in, type)) {
                                    break;
                                }
                                while (in.ok() && in.next_field(type, id)) {
                                    (id == detail::kLogicalString ? element.logical_string : element.logical_other) = true;
                                    in.skip(type);
                                }
                                in.end_struct();
                                break;
                            }
                            default: in.skip(type); break;
                        }
                    }
                    in.end_struct();
                    elements.push_back(std::move(element));
                }
                break;
            }
            case detail::kFileNumRows: num_rows = want_i64(in, type); break;
            case detail::kFileRowGroups: {
                const std::size_t count = want_list(in, type, CType::structure);
                for (std::size_t g = 0; g < count && in.ok(); ++g) {
                    RawGroup group;
                    in.begin_struct();
                    while (in.ok() && in.next_field(type, id)) {
                        if (id == detail::kRowGroupNumRows) {
                            group.num_rows = want_i64(in, type);
                            continue;
                        }
                        if (id != detail::kRowGroupColumns) {
                            in.skip(type);
                            continue;
                        }
                        const std::size_t columns = want_list(in, type, CType::structure);
                        for (std::size_t c = 0; c < columns && in.ok(); ++c) {
                            RawChunk chunk;
                            in.begin_struct();
                            while (in.ok() && in.next_field(type, id)) {
                                if (id == detail::kChunkFilePath) {
                                    chunk.external = true;
                                    in.skip(type);
                                    continue;
                                }
                                if (id != detail::kChunkMetaData) {
                                    in.skip(type);
                                    continue;
                                }
                                if (!want_struct(in, type)) {
                                    break;
                                }
                                chunk.has_meta = true;
                                while (in.ok() && in.next_field(type, id)) {
                                    switch (id) {
                                        case detail::kMetaType: chunk.type = want_i32(in, type); break;
                                        case detail::kMetaEncodings: {
                                            const std::size_t n = want_list(in, type, CType::i32);
                                            for (std::size_t e = 0; e < n && in.ok(); ++e) {
                                                const std::int32_t raw = in.read_i32();
                                                if (raw < 0 || raw > 255) {
                                                    in.fail();
                                                }
                                                chunk.encodings.push_back(static_cast<Encoding>(raw));
                                            }
                                            break;
                                        }
                                        case detail::kMetaPath: {
                                            const std::size_t n = want_list(in, type, CType::binary);
                                            for (std::size_t p = 0; p < n && in.ok(); ++p) {
                                                chunk.path.push_back(in.read_string());
                                            }
                                            break;
                                        }
                                        case detail::kMetaCodec: chunk.codec = want_i32(in, type); break;
                                        case detail::kMetaNumValues: chunk.num_values = want_i64(in, type); break;
                                        case detail::kMetaCompressedSize:
                                            chunk.compressed_size = want_i64(in, type);
                                            break;
                                        case detail::kMetaDataPageOffset:
                                            chunk.data_page_offset = want_i64(in, type);
                                            break;
                                        case detail::kMetaDictionaryPageOffset:
                                            chunk.dictionary_page_offset = want_i64(in, type);
                                            break;
                                        case detail::kMetaStatistics:
                                            if (want_struct(in, type)) {
                                                parse_stats(in, chunk.stats);
                                            }
                                            break;
                                        default: in.skip(type); break;
                                    }
                                }
                                in.end_struct();
                            }
                            in.end_struct();
                            group.chunks.push_back(std::move(chunk));
                        }
                    }
                    in.end_struct();
                    groups.push_back(std::move(group));
                }
                break;
            }
            case detail::kFileKeyValue: {
                const std::size_t count = want_list(in, type, CType::structure);
                for (std::size_t i = 0; i < count && in.ok(); ++i) {
                    std::string key;
                    std::string value;
                    in.begin_struct();
                    while (in.ok() && in.next_field(type, id)) {
                        if (id == detail::kKeyValueKey) {
                            key = want_string(in, type);
                        } else if (id == detail::kKeyValueValue) {
                            value = want_string(in, type);
                        } else {
                            in.skip(type);
                        }
                    }
                    in.end_struct();
                    metadata_.key_value.emplace_back(std::move(key), std::move(value));
                }
                break;
            }
            case detail::kFileCreatedBy: metadata_.created_by = want_string(in, type); break;
            default: in.skip(type); break;
        }
    }
    in.end_struct();
    if (!in.ok() || !num_rows || *num_rows < 0 || elements.empty()) {
        return StorageErrc::parquet_corrupt;
    }

    // --- Schema: a root with N flat leaves ----------------------------------------------------
    const RawSchemaElement& root = elements.front();
    if (!root.num_children || *root.num_children != static_cast<std::int32_t>(elements.size() - 1)) {
        return StorageErrc::unsupported_format;  // nested (or inconsistent) schema
    }
    for (std::size_t i = 1; i < elements.size(); ++i) {
        const RawSchemaElement& leaf = elements[i];
        if (leaf.num_children || !leaf.type || !leaf.repetition) {
            return StorageErrc::unsupported_format;
        }
        Column column;
        column.name = leaf.name;
        switch (*leaf.type) {
            case 1: column.type = PhysicalType::int32; break;
            case 2: column.type = PhysicalType::int64; break;
            case 6: column.type = PhysicalType::byte_array; break;
            default: return StorageErrc::unsupported_format;
        }
        if (*leaf.repetition == 0) {
            column.repetition = Repetition::required;
        } else if (*leaf.repetition == 1) {
            column.repetition = Repetition::optional;
        } else {
            return StorageErrc::unsupported_format;
        }
        column.field_id = leaf.field_id;
        column.utf8 = column.type == PhysicalType::byte_array &&
                      (leaf.logical_string || (leaf.converted_type && *leaf.converted_type == detail::kConvertedUtf8));
        metadata_.schema.columns.push_back(std::move(column));
    }
    if (validate_schema(metadata_.schema)) {
        return StorageErrc::parquet_corrupt;
    }

    // --- Row groups ---------------------------------------------------------------------------
    const std::size_t columns = metadata_.schema.columns.size();
    std::int64_t total = 0;
    for (RawGroup& group : groups) {
        // Pages count values in i32; larger row groups are not something this reader handles.
        if (group.num_rows < 0 || group.num_rows > std::numeric_limits<std::int32_t>::max() ||
            group.chunks.size() != columns) {
            return StorageErrc::parquet_corrupt;
        }
        RowGroupInfo info;
        info.num_rows = group.num_rows;
        for (std::size_t c = 0; c < columns; ++c) {
            RawChunk& chunk = group.chunks[c];
            const Column& column = metadata_.schema.columns[c];
            if (chunk.external) {
                return StorageErrc::unsupported_format;
            }
            if (!chunk.has_meta || chunk.type != static_cast<std::int32_t>(column.type) ||
                chunk.path != std::vector<std::string>{column.name} || chunk.num_values != group.num_rows ||
                chunk.data_page_offset < 0 || chunk.compressed_size < 0) {
                return StorageErrc::parquet_corrupt;
            }
            if (chunk.codec != detail::kCodecUncompressed) {
                return StorageErrc::unsupported_format;
            }
            ColumnChunkInfo out;
            out.encodings = std::move(chunk.encodings);
            out.num_values = chunk.num_values;
            out.data_page_offset = chunk.data_page_offset;
            out.dictionary_page_offset = chunk.dictionary_page_offset;
            out.total_compressed_size = chunk.compressed_size;
            bool bad = false;
            out.statistics.min = stat_value(column.type, chunk.stats.min_value, bad);
            out.statistics.max = stat_value(column.type, chunk.stats.max_value, bad);
            out.statistics.null_count = chunk.stats.null_count;
            out.statistics.distinct_count = chunk.stats.distinct_count;
            if (bad) {
                return StorageErrc::parquet_corrupt;
            }
            info.columns.push_back(std::move(out));
        }
        if (group.num_rows > std::numeric_limits<std::int64_t>::max() - total) {
            return StorageErrc::parquet_corrupt;
        }
        total += group.num_rows;
        metadata_.row_groups.push_back(std::move(info));
    }
    if (total != *num_rows) {
        return StorageErrc::parquet_corrupt;
    }
    metadata_.num_rows = total;
    return {};
}

// ----------------------------------------------------------------------------------------------
// Column chunks
// ----------------------------------------------------------------------------------------------

std::error_code ParquetReader::read_column(std::size_t row_group, std::size_t column_index,
                                           std::vector<OwnedValue>& out) {
    out.clear();
    if (row_group >= metadata_.row_groups.size() || column_index >= metadata_.schema.columns.size()) {
        return StorageErrc::invalid_argument;
    }
    const ColumnChunkInfo& chunk = metadata_.row_groups[row_group].columns[column_index];
    const Column& column = metadata_.schema.columns[column_index];
    const bool optional = column.repetition == Repetition::optional;

    const std::int64_t start64 = chunk.dictionary_page_offset.value_or(chunk.data_page_offset);
    if (start64 < static_cast<std::int64_t>(detail::kMagic.size()) || chunk.total_compressed_size < 0 ||
        static_cast<std::uint64_t>(start64) > data_end_ ||
        static_cast<std::uint64_t>(chunk.total_compressed_size) > data_end_ - static_cast<std::uint64_t>(start64)) {
        return StorageErrc::parquet_corrupt;
    }
    const auto bytes =
        file_.subspan(static_cast<std::size_t>(start64), static_cast<std::size_t>(chunk.total_compressed_size));
    const auto rows = static_cast<std::size_t>(chunk.num_values);

    std::vector<OwnedValue> dictionary;
    bool have_dictionary = false;
    std::size_t pos = 0;
    out.reserve(std::min<std::size_t>(rows, std::size_t{1} << 16));
    while (out.size() < rows) {
        if (pos >= bytes.size()) {
            return StorageErrc::parquet_corrupt;
        }
        CompactReader in(bytes.subspan(pos));
        PageHeader header;
        parse_page_header(in, header);
        if (!in.ok() || header.compressed_size < 0 || header.uncompressed_size != header.compressed_size) {
            return StorageErrc::parquet_corrupt;
        }
        pos += in.position();
        if (static_cast<std::size_t>(header.compressed_size) > bytes.size() - pos) {
            return StorageErrc::parquet_corrupt;
        }
        const auto body = bytes.subspan(pos, static_cast<std::size_t>(header.compressed_size));
        pos += body.size();
        if (header.crc) {
            if (static_cast<std::uint32_t>(*header.crc) != detail::crc32(body)) {
                return StorageErrc::parquet_corrupt;
            }
            ++stats_.checksums_verified;
        }

        switch (static_cast<detail::PageType>(header.type)) {
            case detail::PageType::index_page: continue;
            case detail::PageType::data_page_v2: return StorageErrc::unsupported_format;
            case detail::PageType::dictionary_page: {
                const auto encoding = static_cast<Encoding>(header.dictionary_encoding);
                if (have_dictionary || !out.empty() || !header.has_dictionary || header.dictionary_values < 0 ||
                    (encoding != Encoding::plain && encoding != Encoding::plain_dictionary)) {
                    return StorageErrc::parquet_corrupt;
                }
                std::size_t used = 0;
                if (static_cast<std::size_t>(header.dictionary_values) > body.size() ||
                    !decode_plain(column.type, body, static_cast<std::size_t>(header.dictionary_values), dictionary,
                                  used)) {
                    return StorageErrc::parquet_corrupt;
                }
                have_dictionary = true;
                ++stats_.dictionary_pages;
                continue;
            }
            case detail::PageType::data_page: break;
            default: return StorageErrc::parquet_corrupt;
        }

        if (!header.has_data || header.num_values < 0 ||
            static_cast<std::size_t>(header.num_values) > rows - out.size()) {
            return StorageErrc::parquet_corrupt;
        }
        const auto page_rows = static_cast<std::size_t>(header.num_values);
        std::span<const std::byte> rest = body;
        std::vector<std::uint32_t> levels;
        std::size_t present = page_rows;
        if (optional) {
            if (static_cast<Encoding>(header.definition_encoding) != Encoding::rle || rest.size() < 4) {
                return StorageErrc::parquet_corrupt;
            }
            const std::uint32_t length = detail::get_le32(rest);
            rest = rest.subspan(4);
            std::size_t used = 0;
            if (length > rest.size() || !detail::decode_rle_hybrid(rest.first(length), 1, page_rows, levels, used)) {
                return StorageErrc::parquet_corrupt;
            }
            rest = rest.subspan(length);
            present = static_cast<std::size_t>(std::count(levels.begin(), levels.end(), 1u));
        }

        std::vector<OwnedValue> values;
        const auto encoding = static_cast<Encoding>(header.encoding);
        if (encoding == Encoding::plain) {
            std::size_t used = 0;
            if (!decode_plain(column.type, rest, present, values, used)) {
                return StorageErrc::parquet_corrupt;
            }
        } else if (encoding == Encoding::rle_dictionary || encoding == Encoding::plain_dictionary) {
            if (!have_dictionary || rest.empty()) {
                return StorageErrc::parquet_corrupt;
            }
            const int bit_width = static_cast<int>(rest[0]);
            std::vector<std::uint32_t> indices;
            std::size_t used = 0;
            if (present > 0 && !detail::decode_rle_hybrid(rest.subspan(1), bit_width, present, indices, used)) {
                return StorageErrc::parquet_corrupt;
            }
            for (const std::uint32_t index : indices) {
                if (index >= dictionary.size()) {
                    return StorageErrc::parquet_corrupt;
                }
                values.push_back(dictionary[index]);
            }
        } else {
            return StorageErrc::unsupported_format;
        }

        std::size_t next = 0;
        for (std::size_t r = 0; r < page_rows; ++r) {
            if (optional && levels[r] == 0) {
                out.emplace_back(std::monostate{});
            } else {
                out.push_back(std::move(values[next++]));
            }
        }
        ++stats_.data_pages;
    }
    return {};
}

std::error_code ParquetReader::read_rows(std::vector<std::vector<OwnedValue>>& rows) {
    rows.clear();
    const std::size_t columns = metadata_.schema.columns.size();
    for (std::size_t g = 0; g < metadata_.row_groups.size(); ++g) {
        // Decode first, so row storage only grows by what the pages actually hold.
        std::vector<std::vector<OwnedValue>> by_column(columns);
        for (std::size_t c = 0; c < columns; ++c) {
            if (std::error_code ec = read_column(g, c, by_column[c])) {
                rows.clear();
                return ec;
            }
        }
        const std::size_t count = by_column.front().size();
        for (std::size_t r = 0; r < count; ++r) {
            std::vector<OwnedValue> row(columns);
            for (std::size_t c = 0; c < columns; ++c) {
                row[c] = std::move(by_column[c][r]);
            }
            rows.push_back(std::move(row));
        }
    }
    return {};
}

}  // namespace blackbox::storage::parquet
