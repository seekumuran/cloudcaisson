#pragma once

// Physical execution plans, the optimizer's output.
//
// Expressions are BoundExprs whose column references are positions in the row the operator
// evaluates them over:
//   * scan filters: the full table row (position = table column index), before projection;
//   * Filter / Project / Sort / TopN / Aggregate / DML: the input row;
//   * hash-join keys: left keys over the left row, right keys over the right row; the residual
//     and nested-loop conditions over the left row followed by the right row.
// Subqueries carry their own physical plan in BoundSubquery::physical, whose outer references
// are positions in the row of the operator evaluating the subquery expression.
//
// Every node records the optimizer's estimates: output rows and cumulative cost (cost model
// units, see optimizer.hpp).

#include "blackbox/storage/sql/ast.hpp"
#include "blackbox/storage/sql/catalog.hpp"
#include "blackbox/storage/sql/logical_plan.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace blackbox::storage::sql {

/// An index the optimizer may use: a secondary index, or the implicit index of a PRIMARY KEY
/// ("<table>_pkey") or UNIQUE constraint (its constraint name, or "<table>_key<n>").
struct IndexRef {
    std::string name;
    std::vector<std::uint32_t> columns;  ///< Table column indexes, most significant first.
    bool unique{false};
    bool primary{false};
};

/// Every index of a table: the PRIMARY KEY (clustered: rows are stored in its order), then the
/// UNIQUE constraints, then the CREATE INDEX indexes.
[[nodiscard]] std::vector<IndexRef> table_indexes(const TableSchema& table);

struct KeyBound {
    BoundExpr value;  ///< A constant, parameter or outer reference (never a column of the scanned table).
    bool inclusive{true};
};

/// Full scan. `filter` is evaluated over the full table row; `columns` lists the table columns
/// output (in this order). `for_update` scans also yield row identities for UPDATE / DELETE.
struct PhysicalSeqScan {
    std::shared_ptr<const TableSchema> table;
    std::string alias;
    std::vector<std::uint32_t> columns;
    std::optional<BoundExpr> filter;
    bool for_update{false};
};

/// Index range scan: rows whose first equal_keys.size() index columns equal `equal_keys` and
/// whose next index column lies within [lower, upper] (each bound optional), followed by the
/// residual `filter` over the full table row. Key values may be of a wider type of the same
/// family than the index column (e.g. an INTEGER key for a SMALLINT column).
struct PhysicalIndexScan {
    std::shared_ptr<const TableSchema> table;
    std::string alias;
    IndexRef index;
    std::vector<BoundExpr> equal_keys;
    std::optional<KeyBound> lower;
    std::optional<KeyBound> upper;
    std::vector<std::uint32_t> columns;
    std::optional<BoundExpr> filter;
    bool for_update{false};
};

struct PhysicalPlan;

struct PhysicalValues {
    std::vector<std::vector<BoundExpr>> rows;
};

struct PhysicalFilter {
    Box<PhysicalPlan> input;
    BoundExpr predicate;
};

struct PhysicalProject {
    Box<PhysicalPlan> input;
    std::vector<BoundExpr> exprs;
};

/// Builds a hash table on the right input, probes it with the left. Output: left row ++ right
/// row. kind is INNER, LEFT or FULL (RIGHT joins are planned as mirrored LEFT joins).
struct PhysicalHashJoin {
    JoinKind kind{JoinKind::inner};
    Box<PhysicalPlan> left;
    Box<PhysicalPlan> right;
    std::vector<BoundExpr> left_keys;
    std::vector<BoundExpr> right_keys;
    std::optional<BoundExpr> residual;
};

struct PhysicalNestedLoopJoin {
    JoinKind kind{JoinKind::inner};
    Box<PhysicalPlan> left;
    Box<PhysicalPlan> right;
    std::optional<BoundExpr> condition;
};

struct PhysicalHashAggregate {
    Box<PhysicalPlan> input;
    std::vector<BoundExpr> groups;
    std::vector<BoundExpr> aggregates;
};

struct PhysicalHashDistinct {
    Box<PhysicalPlan> input;
};

struct PhysicalSort {
    Box<PhysicalPlan> input;
    std::vector<SortKey> keys;
};

/// Sort + Limit fused: keeps only the best offset + limit rows while reading its input.
struct PhysicalTopN {
    Box<PhysicalPlan> input;
    std::vector<SortKey> keys;
    BoundExpr limit;
    std::optional<BoundExpr> offset;
};

struct PhysicalLimit {
    Box<PhysicalPlan> input;
    std::optional<BoundExpr> limit;
    std::optional<BoundExpr> offset;
};

struct PhysicalInsert {
    std::shared_ptr<const TableSchema> table;
    Box<PhysicalPlan> input;  ///< Full table rows in table order.
    std::vector<BoundExpr> checks;
};

struct PhysicalUpdate {
    std::shared_ptr<const TableSchema> table;
    Box<PhysicalPlan> input;  ///< Full table rows (for_update scan).
    std::vector<BoundAssignment> assignments;
    std::vector<BoundExpr> checks;
};

struct PhysicalDelete {
    std::shared_ptr<const TableSchema> table;
    Box<PhysicalPlan> input;  ///< A for_update scan; its columns may be pruned away.
};

struct PhysicalCreateTable {
    TableSchema schema;
    bool if_not_exists{false};
};

struct PhysicalCreateIndex {
    std::shared_ptr<const TableSchema> table;
    IndexSchema index;
    bool if_not_exists{false};
};

using PhysicalNode =
    std::variant<PhysicalSeqScan, PhysicalIndexScan, PhysicalValues, PhysicalFilter, PhysicalProject,
                 PhysicalHashJoin, PhysicalNestedLoopJoin, PhysicalHashAggregate, PhysicalHashDistinct, PhysicalSort,
                 PhysicalTopN, PhysicalLimit, PhysicalInsert, PhysicalUpdate, PhysicalDelete, PhysicalCreateTable,
                 PhysicalCreateIndex>;

struct PhysicalPlan {
    PhysicalNode node;
    std::vector<OutputColumn> columns;
    double rows{0.0};  ///< Estimated output rows.
    double cost{0.0};  ///< Estimated cumulative cost.

    template <typename T>
    [[nodiscard]] bool is() const noexcept {
        return std::holds_alternative<T>(node);
    }
    template <typename T>
    [[nodiscard]] const T& as() const {
        return std::get<T>(node);
    }
};

/// Indented operator tree, like explain(LogicalPlan). With `show_costs`, each line ends with
/// "(rows=R cost=C)".
[[nodiscard]] std::string explain(const PhysicalPlan& plan, bool show_costs = true);

}  // namespace blackbox::storage::sql
