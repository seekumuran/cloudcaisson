#pragma once

// Internal: Parquet format constants — magic, enum values and the Thrift field ids of the
// parquet.thrift structures the writer and reader use. Field ids are the format's, not ours.

#include <array>
#include <cstddef>
#include <cstdint>

namespace blackbox::storage::parquet::detail {

inline constexpr std::array<std::byte, 4> kMagic = {std::byte{'P'}, std::byte{'A'}, std::byte{'R'}, std::byte{'1'}};
/// Smallest valid file: magic + empty-ish footer length + magic.
inline constexpr std::size_t kMinFileSize = 12;

enum class PageType : std::int32_t {
    data_page = 0,
    index_page = 1,
    dictionary_page = 2,
    data_page_v2 = 3,
};

inline constexpr std::int32_t kCodecUncompressed = 0;
inline constexpr std::int32_t kConvertedUtf8 = 0;

// FileMetaData
inline constexpr std::int16_t kFileVersion = 1;
inline constexpr std::int16_t kFileSchema = 2;
inline constexpr std::int16_t kFileNumRows = 3;
inline constexpr std::int16_t kFileRowGroups = 4;
inline constexpr std::int16_t kFileKeyValue = 5;
inline constexpr std::int16_t kFileCreatedBy = 6;
inline constexpr std::int16_t kFileColumnOrders = 7;

// SchemaElement
inline constexpr std::int16_t kSchemaType = 1;
inline constexpr std::int16_t kSchemaTypeLength = 2;
inline constexpr std::int16_t kSchemaRepetition = 3;
inline constexpr std::int16_t kSchemaName = 4;
inline constexpr std::int16_t kSchemaNumChildren = 5;
inline constexpr std::int16_t kSchemaConvertedType = 6;
inline constexpr std::int16_t kSchemaFieldId = 9;
inline constexpr std::int16_t kSchemaLogicalType = 10;
inline constexpr std::int16_t kLogicalString = 1;  // LogicalType union: STRING

// RowGroup
inline constexpr std::int16_t kRowGroupColumns = 1;
inline constexpr std::int16_t kRowGroupTotalByteSize = 2;
inline constexpr std::int16_t kRowGroupNumRows = 3;
inline constexpr std::int16_t kRowGroupFileOffset = 5;
inline constexpr std::int16_t kRowGroupTotalCompressedSize = 6;

// ColumnChunk
inline constexpr std::int16_t kChunkFilePath = 1;
inline constexpr std::int16_t kChunkFileOffset = 2;
inline constexpr std::int16_t kChunkMetaData = 3;

// ColumnMetaData
inline constexpr std::int16_t kMetaType = 1;
inline constexpr std::int16_t kMetaEncodings = 2;
inline constexpr std::int16_t kMetaPath = 3;
inline constexpr std::int16_t kMetaCodec = 4;
inline constexpr std::int16_t kMetaNumValues = 5;
inline constexpr std::int16_t kMetaUncompressedSize = 6;
inline constexpr std::int16_t kMetaCompressedSize = 7;
inline constexpr std::int16_t kMetaDataPageOffset = 9;
inline constexpr std::int16_t kMetaDictionaryPageOffset = 11;
inline constexpr std::int16_t kMetaStatistics = 12;

// Statistics
inline constexpr std::int16_t kStatsMax = 1;  // deprecated, signed-only ordering
inline constexpr std::int16_t kStatsMin = 2;  // deprecated
inline constexpr std::int16_t kStatsNullCount = 3;
inline constexpr std::int16_t kStatsDistinctCount = 4;
inline constexpr std::int16_t kStatsMaxValue = 5;
inline constexpr std::int16_t kStatsMinValue = 6;

// KeyValue
inline constexpr std::int16_t kKeyValueKey = 1;
inline constexpr std::int16_t kKeyValueValue = 2;

// ColumnOrder union
inline constexpr std::int16_t kColumnOrderTypeOrder = 1;

// PageHeader
inline constexpr std::int16_t kPageType = 1;
inline constexpr std::int16_t kPageUncompressedSize = 2;
inline constexpr std::int16_t kPageCompressedSize = 3;
inline constexpr std::int16_t kPageCrc = 4;
inline constexpr std::int16_t kPageDataHeader = 5;
inline constexpr std::int16_t kPageDictionaryHeader = 7;
inline constexpr std::int16_t kPageDataHeaderV2 = 8;

// DataPageHeader
inline constexpr std::int16_t kDataNumValues = 1;
inline constexpr std::int16_t kDataEncoding = 2;
inline constexpr std::int16_t kDataDefinitionEncoding = 3;
inline constexpr std::int16_t kDataRepetitionEncoding = 4;
inline constexpr std::int16_t kDataStatistics = 5;

// DictionaryPageHeader
inline constexpr std::int16_t kDictNumValues = 1;
inline constexpr std::int16_t kDictEncoding = 2;

}  // namespace blackbox::storage::parquet::detail
