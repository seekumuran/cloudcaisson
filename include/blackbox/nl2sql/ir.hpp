#pragma once

// bb-nl2sql: the Intermediate Representation.
//
// An IrQuery is an Intent resolved and type-checked against one version of the live catalog:
// every name is a concrete table / column with its type, every join follows a foreign key in
// the many-to-one direction (so joins never multiply the entity's rows and aggregates stay
// correct), and every value has been converted to its column's type. Lowering is
// deterministic: the same Intent and catalog give the same IR, and to_string() renders it
// canonically.
//
// The IR is still read-only by construction and still free of security: row-level security
// and masking are injected into the SQL AST built from it (security.hpp), where they also
// apply to hand-written SELECTs.

#include "blackbox/nl2sql/intent.hpp"
#include "blackbox/storage/sql/catalog.hpp"
#include "blackbox/storage/sql/types.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace blackbox::nl2sql {

/// A table in the query: sources[0] is the entity, the others are joined lookups.
struct IrSource {
    std::string table;
    std::string alias;  ///< t0, t1, ...
    storage::sql::TableId id{0};

    bool operator==(const IrSource&) const = default;
};

struct IrColumn {
    std::uint32_t source{0};  ///< Index into IrQuery::sources.
    std::uint32_t column{0};  ///< Column index in that table.
    std::string name;
    storage::sql::LogicalType type;

    bool operator==(const IrColumn&) const = default;
};

/// sources[to] joined on sources[to].to_columns = sources[from].from_columns (a foreign key of
/// `from` referencing a key of `to`). LEFT when any FK column is nullable, so rows without a
/// referenced row are kept.
struct IrJoin {
    std::uint32_t from{0};
    std::uint32_t to{0};
    std::vector<std::uint32_t> from_columns;
    std::vector<std::uint32_t> to_columns;
    bool left{false};

    bool operator==(const IrJoin&) const = default;
};

struct IrMeasure {
    Aggregate aggregate{Aggregate::count};
    std::optional<IrColumn> column;  ///< Absent: count(*).
    std::string label;               ///< Output column name.

    bool operator==(const IrMeasure&) const = default;
};

struct IrPredicate {
    IrColumn column;
    CompareOp op{CompareOp::eq};
    std::vector<storage::sql::Value> values;  ///< Converted to the column's type (text for LIKE patterns).
    bool case_insensitive{false};             ///< Bare words against text: lower(column) = lower(value).

    bool operator==(const IrPredicate&) const = default;
};

struct IrOutput {
    IrColumn column;
    std::string label;

    bool operator==(const IrOutput&) const = default;
};

struct IrOrder {
    std::optional<IrColumn> column;
    std::optional<std::size_t> measure;
    bool descending{false};

    bool operator==(const IrOrder&) const = default;
};

struct IrQuery {
    std::vector<IrSource> sources;
    std::vector<IrJoin> joins;
    std::vector<IrOutput> outputs;       ///< Plain columns (the groupings when there are measures).
    bool all_columns{false};             ///< No fields or measures named: every visible entity column (t0.*).
    std::vector<IrMeasure> measures;
    std::vector<IrPredicate> predicates; ///< ANDed.
    std::vector<IrOrder> order;
    std::uint64_t limit{0};
    bool distinct{false};
    std::uint64_t catalog_version{0};

    bool operator==(const IrQuery&) const = default;
};

/// Canonical multi-line rendering.
[[nodiscard]] std::string to_string(const IrQuery& ir);

}  // namespace blackbox::nl2sql
