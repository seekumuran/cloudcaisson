#pragma once

// Semantic Binder: AST + Catalog -> typed LogicalPlan.
//
// Name resolution
//   * FROM items are visible by alias, or by table name when unaliased; two FROM items may not
//     share a name. Derived tables see no outer columns (no LATERAL).
//   * `t.c` must match a column of FROM item `t`; `c` must match exactly one visible column.
//     JOIN ... USING (c) merges the two `c` columns: an unqualified `c` means the left one (INNER /
//     LEFT), the right one (RIGHT) or coalesce(left, right) (FULL), and `*` lists it once.
//   * Subqueries in expressions see enclosing queries' columns (correlation, via BoundOuterRef).
//   * ORDER BY names select-list output columns first (alias, name or 1-based position), then
//     any expression over the FROM items. GROUP BY accepts positions and output aliases too.
//
// Typing
//   * Every operator checks its operand types and converts both sides to their common type
//     (types.hpp), so the plan is fully typed with explicit casts. A string constant compared
//     with a DATE / TIMESTAMP is parsed as one at bind time.
//   * Constants are converted and range-checked at bind time: INSERT INTO t (small) VALUES
//     (70000) fails here, not at run time.
//   * `?` parameters take the type their context requires (the other comparison operand, the
//     target column, BIGINT for LIMIT, ...). A parameter with no such context is an error.
//
// Aggregation
//   A SELECT aggregates if it has GROUP BY, HAVING or an aggregate call in its select list or
//   ORDER BY. Then every column reference outside an aggregate must be (part of) a GROUP BY
//   expression; aggregates may not nest and may not appear in WHERE, GROUP BY, ON or VALUES.
//   Correlated subqueries are not supported in the select list / HAVING / ORDER BY of an
//   aggregating SELECT (unsupported).
//
// DDL / DML
//   * CREATE TABLE is fully validated: column types, one primary key (its columns become NOT
//     NULL), DEFAULT expressions are constants or functions of no columns that convert to the
//     column type, CHECK expressions are BOOLEAN over the table's own columns, and foreign keys
//     reference an existing table's primary key or a UNIQUE key with compatible column types.
//   * INSERT expands to full table rows: omitted columns get their DEFAULT (or NULL; omitting
//     a NOT NULL column without a default is an error). The plan carries the table's CHECKs.
//   * UPDATE / DELETE scan the table, filter by WHERE, and assign converted values.
//
// Plans are built against catalog snapshots (shared_ptr<const TableSchema>); binding never
// modifies the catalog. Executing a CREATE TABLE plan is Catalog::create_table(plan.schema).

#include "blackbox/storage/sql/ast.hpp"
#include "blackbox/storage/sql/catalog.hpp"
#include "blackbox/storage/sql/logical_plan.hpp"
#include "blackbox/storage/sql/token.hpp"

#include <string_view>
#include <vector>

namespace blackbox::storage::sql {

struct BoundStatement {
    LogicalPlan plan;
    std::vector<LogicalType> parameter_types;  ///< [i] is the type of parameter `?` number i + 1.
};

class Binder {
public:
    explicit Binder(const Catalog& catalog) noexcept : catalog_(catalog) {}

    [[nodiscard]] SqlResult<BoundStatement> bind(const Statement& statement) const;

private:
    const Catalog& catalog_;
};

/// Parses exactly one statement and binds it.
[[nodiscard]] SqlResult<BoundStatement> plan_query(const Catalog& catalog, std::string_view sql);

}  // namespace blackbox::storage::sql
