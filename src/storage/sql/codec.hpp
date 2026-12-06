#pragma once

// Internal: how SQL tables and indexes are laid out in the MVCC key-value store.
//
//   row          'r' | u32be table id | suffix                 -> encoded row
//   index entry  'x' | u32be table id | u8 name length | name | key(columns) [| suffix] -> suffix
//   catalog      "\0catalog"                                    -> Catalog::serialize()
//
// The suffix identifies a row within its table: key(primary key columns) for tables with a
// PRIMARY KEY (rows are clustered in key order), else a u64be row id. A unique index entry
// with no NULL column omits the suffix, so two rows with the same key collide on the same
// store key (a uniqueness check, and a write-write conflict between concurrent inserters
// even under snapshot isolation). Entries of non-unique indexes, and unique entries with a
// NULL (which never conflict in SQL), append the suffix.
//
// key(values) is memcomparable: comparing encodings bytewise orders like comparing the values,
// NULL first. Per value: 0x00 for NULL, else 0x01 then
//   integers, DECIMAL (unscaled), DATE, TIMESTAMP: 8 bytes big-endian, sign bit flipped;
//   floating point: IEEE bits, all flipped if negative else the sign bit set (-0 as +0);
//   BOOLEAN: 1 byte; strings and blobs: bytes with 0x00 escaped as 0x00 0xFF, then 0x00 0x01.

#include "blackbox/storage/sql/catalog.hpp"
#include "blackbox/storage/sql/types.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace blackbox::storage::sql::detail {

inline constexpr std::string_view kCatalogKey{"\0catalog", 8};

[[nodiscard]] inline std::span<const std::byte> bytes_of(std::string_view text) noexcept {
    return {reinterpret_cast<const std::byte*>(text.data()), text.size()};
}

[[nodiscard]] inline std::string_view text_of(std::span<const std::byte> bytes) noexcept {
    return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

[[nodiscard]] std::string table_prefix(TableId table);
[[nodiscard]] std::string index_prefix(TableId table, std::string_view index_name);

/// The smallest string greater than every string that starts with `prefix`.
[[nodiscard]] std::string prefix_successor(std::string prefix);

/// Appends the memcomparable encoding of one value.
void append_key(std::string& out, const Value& value);

[[nodiscard]] std::string row_id_suffix(std::uint64_t row_id);
[[nodiscard]] std::optional<std::uint64_t> parse_row_id(std::string_view suffix) noexcept;

/// Self-describing row encoding: u16 column count, then per value a type tag and payload.
[[nodiscard]] std::string encode_row(const std::vector<Value>& row);
/// nullopt if the bytes are malformed or the width differs from `columns`.
[[nodiscard]] std::optional<std::vector<Value>> decode_row(std::string_view bytes, std::size_t columns);

}  // namespace blackbox::storage::sql::detail
