#pragma once

// Catalog Manager: the schema of every table.
//
// Tables are immutable TableSchema snapshots shared through shared_ptr<const TableSchema>.
// A binder or executor holds the snapshot it resolved and is unaffected by later DDL. The
// catalog's version() increases on every change so cached plans can be invalidated.
//
// The catalog checks structural integrity: unique names, column indexes in range, foreign keys
// naming existing tables and columns, and no dropping a table that others reference. Semantic
// validation of a CREATE TABLE (types, defaults, CHECK expressions, foreign keys matching a key
// of the referenced table) is the binder's job (binder.hpp), and the binder emits a ready
// TableSchema for create_table().
//
// Persistence. serialize() produces a self-contained little-endian blob:
//
//   magic "BBCATLG1" | u32 format | u32 next_table_id | u64 version | u32 table_count | table*
//   | u32 crc32c(everything before)
//   table  := u32 id | str name | u32 n | column*n | u8 has_pk [key] | u32 n | key*n
//             | u32 n | check*n | u32 n | fk*n | u32 n | index*n        (index list: format 2+)
//   column := str name | u8 type_id | u32 length | u32 scale | u8 flags(1 = nullable,
//             2 = has default) | [str default_sql]
//   key    := opt_str name | u32 n | u32 column*n
//   check  := opt_str name | str condition_sql
//   fk     := opt_str name | u32 n | u32 column*n | u32 referenced_table | u32 m | u32 column*m
//   index  := str name | u8 unique | u32 n | u32 column*n
//   str    := u32 length | bytes;   opt_str := u8 present | [str]
//
// Expressions (DEFAULT, CHECK) are stored as canonical SQL text and re-parsed on load.
// deserialize() verifies the checksum and every bound and invariant before replacing the
// catalog's contents; on any error the catalog is left unchanged.
//
// All members are thread-safe.

#include "blackbox/storage/sql/ast.hpp"
#include "blackbox/storage/sql/token.hpp"
#include "blackbox/storage/sql/types.hpp"

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <shared_mutex>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace blackbox::storage::sql {

using TableId = std::uint32_t;

/// In a ForeignKeySchema being created, refers to the table itself (whose id is not yet known).
inline constexpr TableId kSelfReference = 0;

struct ColumnSchema {
    std::string name;
    LogicalType type;
    bool nullable{true};
    std::optional<Expr> default_value;  ///< Validated constant expression; absent means NULL.

    bool operator==(const ColumnSchema&) const = default;
};

/// PRIMARY KEY or UNIQUE: column indexes into TableSchema::columns.
struct KeySchema {
    std::optional<std::string> name;
    std::vector<std::uint32_t> columns;

    bool operator==(const KeySchema&) const = default;
};

struct CheckSchema {
    std::optional<std::string> name;
    Expr condition;  ///< Validated boolean expression over the table's columns.

    bool operator==(const CheckSchema&) const = default;
};

struct ForeignKeySchema {
    std::optional<std::string> name;
    std::vector<std::uint32_t> columns;
    TableId referenced_table{kSelfReference};
    std::vector<std::uint32_t> referenced_columns;  ///< Same length as `columns`.

    bool operator==(const ForeignKeySchema&) const = default;
};

/// Secondary index created with CREATE INDEX. PRIMARY KEY and UNIQUE constraints are indexed
/// implicitly and are not listed here. Index names are unique across the catalog.
struct IndexSchema {
    std::string name;
    std::vector<std::uint32_t> columns;  ///< Key columns, most significant first.
    bool unique{false};

    bool operator==(const IndexSchema&) const = default;
};

struct TableSchema {
    TableId id{0};
    std::string name;
    std::vector<ColumnSchema> columns;
    std::optional<KeySchema> primary_key;
    std::vector<KeySchema> unique_keys;
    std::vector<CheckSchema> checks;
    std::vector<ForeignKeySchema> foreign_keys;
    std::vector<IndexSchema> indexes;

    /// The secondary index named exactly `index_name`, or null.
    [[nodiscard]] const IndexSchema* find_index(std::string_view index_name) const noexcept;

    /// Index of the column named exactly `name`.
    [[nodiscard]] std::optional<std::uint32_t> find_column(std::string_view name) const noexcept;

    bool operator==(const TableSchema&) const = default;
};

class Catalog {
public:
    Catalog() = default;
    Catalog(const Catalog&) = delete;
    Catalog& operator=(const Catalog&) = delete;

    /// Adds a table and returns its new id; `schema.id` is ignored and kSelfReference foreign
    /// keys are bound to the new id. With `if_not_exists`, an existing table of that name is
    /// not an error: its id is returned and nothing changes.
    [[nodiscard]] SqlResult<TableId> create_table(TableSchema schema, bool if_not_exists = false);

    /// Removes a table and returns its id. Fails with dependent_objects if another table's
    /// foreign key references it. With `if_exists`, a missing table returns id 0.
    [[nodiscard]] SqlResult<TableId> drop_table(std::string_view name, bool if_exists = false);

    /// Adds a secondary index to `table` (replacing its snapshot) and returns the table's id.
    /// With `if_not_exists`, an existing index of that name is not an error.
    [[nodiscard]] SqlResult<TableId> create_index(std::string_view table, IndexSchema index,
                                                  bool if_not_exists = false);

    /// Removes a secondary index and returns its table's id. With `if_exists`, a missing index
    /// returns id 0.
    [[nodiscard]] SqlResult<TableId> drop_index(std::string_view index_name, bool if_exists = false);

    /// The table that owns the secondary index `index_name`.
    [[nodiscard]] std::shared_ptr<const TableSchema> find_index_table(std::string_view index_name) const;

    [[nodiscard]] std::shared_ptr<const TableSchema> find_table(std::string_view name) const;
    [[nodiscard]] std::shared_ptr<const TableSchema> find_table(TableId id) const;

    /// Every table, in id order.
    [[nodiscard]] std::vector<std::shared_ptr<const TableSchema>> tables() const;

    [[nodiscard]] std::uint64_t version() const;

    [[nodiscard]] std::vector<std::byte> serialize() const;

    /// Replaces the catalog's contents with a serialized catalog; returns the table count.
    [[nodiscard]] SqlResult<std::size_t> deserialize(std::span<const std::byte> bytes);

private:
    using TableMap = std::map<std::string, std::shared_ptr<const TableSchema>, std::less<>>;

    [[nodiscard]] static std::optional<SqlError> validate(const TableSchema& schema, const TableMap& tables);

    mutable std::shared_mutex mutex_;
    TableMap tables_;  // By name.
    TableId next_id_{1};
    std::uint64_t version_{0};
};

}  // namespace blackbox::storage::sql
