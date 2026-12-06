#pragma once

// Typed logical query plans, the binder's output.
//
// Every expression (BoundExpr) carries its LogicalType and nullability, and every implicit
// conversion is an explicit BoundCast with implicit = true. Columns are positional:
// BoundColumnRef::index is a position in the row produced by the operator's input (for Join,
// the left row followed by the right row). A correlated subquery reads the row of an enclosing
// query through BoundOuterRef: depth 1 is the query immediately enclosing the subquery, and
// index is a position in the row that query's expressions see at that point.
//
// Each LogicalPlan lists the columns it outputs. Operators:
//   Scan       all columns of a table, in table order
//   Values     constant-shaped rows (also the single empty row of a SELECT without FROM)
//   Filter     rows of input for which predicate is TRUE
//   Project    one column per expression
//   Join       left columns ++ right columns; condition absent for CROSS joins
//   Aggregate  group expressions, then aggregate results; one row if there are no groups
//   Distinct   input with duplicate rows removed
//   Sort       input ordered by keys
//   Limit      at most `limit` rows after skipping `offset`
//   Insert / Update / Delete   DML on a table; output a single BIGINT row count
//   CreateTable                DDL; outputs nothing
//
// Like the AST, all nodes are value types with deep copy and structural equality (source
// positions excluded).

#include "blackbox/storage/sql/ast.hpp"
#include "blackbox/storage/sql/catalog.hpp"
#include "blackbox/storage/sql/types.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace blackbox::storage::sql {

struct BoundExpr;
struct LogicalPlan;
struct PhysicalPlan;  // physical_plan.hpp

// ---------------------------------------------------------------------------------------------
// Bound expressions
// ---------------------------------------------------------------------------------------------

struct BoundConstant {
    Value value;

    bool operator==(const BoundConstant&) const = default;
};

struct BoundColumnRef {
    std::uint32_t index{0};
    std::string name;  ///< For display only: "u.id", "count(*)".

    bool operator==(const BoundColumnRef&) const = default;
};

struct BoundOuterRef {
    std::uint32_t depth{1};
    std::uint32_t index{0};
    std::string name;

    bool operator==(const BoundOuterRef&) const = default;
};

/// `?` number `index` (1-based); its type is in BoundStatement::parameter_types.
struct BoundParameter {
    std::uint32_t index{0};

    bool operator==(const BoundParameter&) const = default;
};

struct BoundUnary {
    UnaryOp op{UnaryOp::negate};
    Box<BoundExpr> operand;

    bool operator==(const BoundUnary&) const = default;
};

/// Arithmetic, comparison or concatenation. Both operands already have the operator's input
/// type (the common type of the two sides).
struct BoundBinary {
    BinaryOp op{BinaryOp::eq};
    Box<BoundExpr> lhs;
    Box<BoundExpr> rhs;

    bool operator==(const BoundBinary&) const = default;
};

struct BoundLogical {
    LogicalOp op{LogicalOp::logical_and};
    std::vector<BoundExpr> operands;

    bool operator==(const BoundLogical&) const = default;
};

struct BoundIsNull {
    Box<BoundExpr> operand;
    bool negated{false};

    bool operator==(const BoundIsNull&) const = default;
};

struct BoundBetween {
    Box<BoundExpr> operand;
    Box<BoundExpr> low;
    Box<BoundExpr> high;
    bool negated{false};

    bool operator==(const BoundBetween&) const = default;
};

struct BoundInList {
    Box<BoundExpr> operand;
    std::vector<BoundExpr> items;
    bool negated{false};

    bool operator==(const BoundInList&) const = default;
};

struct BoundLike {
    Box<BoundExpr> operand;
    Box<BoundExpr> pattern;
    bool negated{false};

    bool operator==(const BoundLike&) const = default;
};

struct BoundWhen {
    Box<BoundExpr> condition;  ///< BOOLEAN, or the operand's type for a simple CASE.
    Box<BoundExpr> result;

    bool operator==(const BoundWhen&) const = default;
};

struct BoundCase {
    std::optional<Box<BoundExpr>> operand;
    std::vector<BoundWhen> whens;
    std::optional<Box<BoundExpr>> else_result;

    bool operator==(const BoundCase&) const = default;
};

/// Conversion to the BoundExpr's own type.
struct BoundCast {
    Box<BoundExpr> operand;
    bool implicit{false};  ///< Inserted by the binder rather than written as CAST.

    bool operator==(const BoundCast&) const = default;
};

enum class ScalarFunction : std::uint8_t {
    abs,
    round,
    lower,
    upper,
    trim,
    length,
    octet_length,
    substr,
    coalesce,
    nullif,
    now,
};

[[nodiscard]] std::string_view to_string(ScalarFunction function) noexcept;

struct BoundFunction {
    ScalarFunction function{ScalarFunction::abs};
    std::vector<BoundExpr> args;

    bool operator==(const BoundFunction&) const = default;
};

enum class AggregateFunction : std::uint8_t { count_star, count, sum, avg, min, max };

[[nodiscard]] std::string_view to_string(AggregateFunction function) noexcept;

/// Only inside LogicalAggregate::aggregates; elsewhere an aggregate result is a column
/// reference into the Aggregate operator's output.
struct BoundAggregate {
    AggregateFunction function{AggregateFunction::count_star};
    std::vector<BoundExpr> args;  ///< Empty for count(*), else one argument.
    bool distinct{false};

    bool operator==(const BoundAggregate&) const = default;
};

enum class SubqueryKind : std::uint8_t {
    scalar,  ///< Single column; at most one row (NULL if none).
    exists,  ///< BOOLEAN: the subquery returns a row.
    in,      ///< BOOLEAN: operand [NOT] IN (subquery).
};

struct BoundSubquery {
    SubqueryKind kind{SubqueryKind::scalar};
    Box<LogicalPlan> plan;
    std::optional<Box<BoundExpr>> operand;  ///< For `in`, converted to the subquery column's type.
    bool negated{false};
    /// Set by the optimizer in physical plans: the subquery's physical plan, whose outer
    /// references are positions in the row of the operator evaluating this expression.
    std::shared_ptr<const PhysicalPlan> physical;

    bool operator==(const BoundSubquery&) const = default;
};

using BoundNode =
    std::variant<BoundConstant, BoundColumnRef, BoundOuterRef, BoundParameter, BoundUnary, BoundBinary, BoundLogical,
                 BoundIsNull, BoundBetween, BoundInList, BoundLike, BoundCase, BoundCast, BoundFunction,
                 BoundAggregate, BoundSubquery>;

struct BoundExpr {
    BoundNode node;
    LogicalType type;
    bool nullable{true};
    SourcePos pos;  ///< Not part of equality.

    template <typename T>
    [[nodiscard]] bool is() const noexcept {
        return std::holds_alternative<T>(node);
    }
    template <typename T>
    [[nodiscard]] const T& as() const {
        return std::get<T>(node);
    }

    friend bool operator==(const BoundExpr& a, const BoundExpr& b);
};

// ---------------------------------------------------------------------------------------------
// Operators
// ---------------------------------------------------------------------------------------------

struct OutputColumn {
    std::optional<std::string> qualifier;  ///< Table name or alias, for Scan and derived tables.
    std::string name;
    LogicalType type;
    bool nullable{true};

    bool operator==(const OutputColumn&) const = default;
};

struct LogicalScan {
    std::shared_ptr<const TableSchema> table;
    std::string alias;  ///< The name the query uses: the alias, or the table name.

    friend bool operator==(const LogicalScan& a, const LogicalScan& b) {
        return a.alias == b.alias && (a.table == b.table || (a.table && b.table && *a.table == *b.table));
    }
};

struct LogicalValues {
    std::vector<std::vector<BoundExpr>> rows;

    bool operator==(const LogicalValues&) const = default;
};

struct LogicalFilter {
    Box<LogicalPlan> input;
    BoundExpr predicate;

    bool operator==(const LogicalFilter&) const = default;
};

struct LogicalProject {
    Box<LogicalPlan> input;
    std::vector<BoundExpr> exprs;

    bool operator==(const LogicalProject&) const = default;
};

struct LogicalJoin {
    JoinKind kind{JoinKind::inner};
    Box<LogicalPlan> left;
    Box<LogicalPlan> right;
    std::optional<BoundExpr> condition;

    bool operator==(const LogicalJoin&) const = default;
};

struct LogicalAggregate {
    Box<LogicalPlan> input;
    std::vector<BoundExpr> groups;
    std::vector<BoundExpr> aggregates;  ///< Each a BoundAggregate.

    bool operator==(const LogicalAggregate&) const = default;
};

struct LogicalDistinct {
    Box<LogicalPlan> input;

    bool operator==(const LogicalDistinct&) const = default;
};

struct SortKey {
    BoundExpr expr;
    SortOrder order{SortOrder::ascending};

    bool operator==(const SortKey&) const = default;
};

struct LogicalSort {
    Box<LogicalPlan> input;
    std::vector<SortKey> keys;

    bool operator==(const LogicalSort&) const = default;
};

/// limit / offset are BIGINT constants or parameters, never negative.
struct LogicalLimit {
    Box<LogicalPlan> input;
    std::optional<BoundExpr> limit;
    std::optional<BoundExpr> offset;

    bool operator==(const LogicalLimit&) const = default;
};

/// Inserts the rows of `input`, which has exactly the table's columns in table order (defaults
/// already filled in and values converted to the column types). `checks` are the table's CHECK
/// constraints bound over such a row.
struct LogicalInsert {
    std::shared_ptr<const TableSchema> table;
    Box<LogicalPlan> input;
    std::vector<BoundExpr> checks;

    friend bool operator==(const LogicalInsert& a, const LogicalInsert& b);
};

struct BoundAssignment {
    std::uint32_t column{0};
    BoundExpr value;  ///< Over the input row (the table row), converted to the column's type.

    bool operator==(const BoundAssignment&) const = default;
};

/// Updates every row `input` produces (a Scan of the table, possibly filtered). `checks` are
/// bound over the updated table row.
struct LogicalUpdate {
    std::shared_ptr<const TableSchema> table;
    Box<LogicalPlan> input;
    std::vector<BoundAssignment> assignments;
    std::vector<BoundExpr> checks;

    friend bool operator==(const LogicalUpdate& a, const LogicalUpdate& b);
};

struct LogicalDelete {
    std::shared_ptr<const TableSchema> table;
    Box<LogicalPlan> input;

    friend bool operator==(const LogicalDelete& a, const LogicalDelete& b);
};

/// Validated secondary index, ready for Catalog::create_index(table->name, index).
struct LogicalCreateIndex {
    std::shared_ptr<const TableSchema> table;
    IndexSchema index;
    bool if_not_exists{false};

    friend bool operator==(const LogicalCreateIndex& a, const LogicalCreateIndex& b);
};

/// Validated schema, ready for Catalog::create_table.
struct LogicalCreateTable {
    TableSchema schema;
    bool if_not_exists{false};

    bool operator==(const LogicalCreateTable&) const = default;
};

using PlanNode = std::variant<LogicalScan, LogicalValues, LogicalFilter, LogicalProject, LogicalJoin, LogicalAggregate,
                              LogicalDistinct, LogicalSort, LogicalLimit, LogicalInsert, LogicalUpdate, LogicalDelete,
                              LogicalCreateTable, LogicalCreateIndex>;

struct LogicalPlan {
    PlanNode node;
    std::vector<OutputColumn> columns;

    template <typename T>
    [[nodiscard]] bool is() const noexcept {
        return std::holds_alternative<T>(node);
    }
    template <typename T>
    [[nodiscard]] const T& as() const {
        return std::get<T>(node);
    }

    friend bool operator==(const LogicalPlan& a, const LogicalPlan& b);
};

/// Indented, one operator per line, children below their parent:
///
///     Project [u.name, #1]
///       Aggregate groups=[u.name] aggregates=[count(*)]
///         Filter (u.age >= CAST(18 AS BIGINT))
///           Scan users AS u
[[nodiscard]] std::string explain(const LogicalPlan& plan);

/// One expression in the explain notation.
[[nodiscard]] std::string to_string(const BoundExpr& expr);

/// Same, numbering subqueries "subquery#N" from subqueries.size() + 1 and appending each to
/// `subqueries` so the caller can print their plans.
[[nodiscard]] std::string to_string(const BoundExpr& expr, std::vector<const BoundSubquery*>& subqueries);

}  // namespace blackbox::storage::sql
