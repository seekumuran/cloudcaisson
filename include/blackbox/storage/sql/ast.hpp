#pragma once

// Strongly typed abstract syntax tree for the bb-storage SQL dialect.
//
// Every node is a plain value type: copyable (deep copy), movable and comparable with ==
// (deep, structural). Source positions are kept on expressions for diagnostics but are not
// part of equality, so a tree compares equal to the tree parsed from its own to_sql().
//
// Names. Unquoted identifiers are folded to lower case; quoted identifiers keep their exact
// spelling. Binding names to catalog objects is the job of a later phase.

#include "blackbox/storage/sql/token.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace blackbox::storage::sql {

/// Owning, never-null (unless moved from) heap box with value semantics. Used for recursive
/// AST edges, so node types can hold their own kind by value.
template <typename T>
class Box {
public:
    Box() : ptr_(std::make_unique<T>()) {}
    Box(T value) : ptr_(std::make_unique<T>(std::move(value))) {}  // NOLINT: implicit by design
    Box(const Box& other) : ptr_(other.ptr_ ? std::make_unique<T>(*other.ptr_) : nullptr) {}
    Box(Box&&) noexcept = default;
    Box& operator=(const Box& other) {
        if (this != &other) {
            ptr_ = other.ptr_ ? std::make_unique<T>(*other.ptr_) : nullptr;
        }
        return *this;
    }
    Box& operator=(Box&&) noexcept = default;
    ~Box() = default;

    [[nodiscard]] T& operator*() noexcept { return *ptr_; }
    [[nodiscard]] const T& operator*() const noexcept { return *ptr_; }
    [[nodiscard]] T* operator->() noexcept { return ptr_.get(); }
    [[nodiscard]] const T* operator->() const noexcept { return ptr_.get(); }
    [[nodiscard]] T* get() noexcept { return ptr_.get(); }
    [[nodiscard]] const T* get() const noexcept { return ptr_.get(); }

    friend bool operator==(const Box& a, const Box& b) {
        if (!a.ptr_ || !b.ptr_) {
            return !a.ptr_ && !b.ptr_;
        }
        return *a.ptr_ == *b.ptr_;
    }

private:
    std::unique_ptr<T> ptr_;
};

struct Expr;
struct SelectStmt;

// ---------------------------------------------------------------------------------------------
// Types
// ---------------------------------------------------------------------------------------------

enum class TypeName : std::uint8_t {
    integer,           ///< INT, INTEGER
    smallint,          ///< SMALLINT
    bigint,            ///< BIGINT
    real,              ///< REAL
    double_precision,  ///< DOUBLE [PRECISION], FLOAT
    decimal,           ///< DECIMAL / NUMERIC [(precision [, scale])]
    boolean,           ///< BOOL, BOOLEAN
    char_,             ///< CHAR / CHARACTER [(length)]
    varchar,           ///< VARCHAR / CHARACTER VARYING [(length)]
    text,              ///< TEXT
    blob,              ///< BLOB, BYTEA
    date,              ///< DATE
    timestamp,         ///< TIMESTAMP
};

[[nodiscard]] std::string_view to_string(TypeName name) noexcept;

struct DataType {
    TypeName name{TypeName::integer};
    std::optional<std::uint32_t> length;  ///< CHAR/VARCHAR length, or DECIMAL precision.
    std::optional<std::uint32_t> scale;   ///< DECIMAL scale; only set together with length.

    bool operator==(const DataType&) const = default;
};

// ---------------------------------------------------------------------------------------------
// Expressions
// ---------------------------------------------------------------------------------------------

struct NullValue {
    bool operator==(const NullValue&) const = default;
};

/// Literal value. Integers are int64; NULL, booleans, doubles, strings and byte strings.
struct Literal {
    std::variant<NullValue, bool, std::int64_t, double, std::string, std::vector<std::uint8_t>> value;

    bool operator==(const Literal&) const = default;
};

/// [table.]column
struct ColumnRef {
    std::optional<std::string> table;
    std::string column;

    bool operator==(const ColumnRef&) const = default;
};

/// `?`, numbered left to right from 1 within one statement.
struct Parameter {
    std::uint32_t index{0};

    bool operator==(const Parameter&) const = default;
};

enum class UnaryOp : std::uint8_t { negate, plus, logical_not };

enum class BinaryOp : std::uint8_t {
    eq,
    neq,
    lt,
    lt_eq,
    gt,
    gt_eq,
    add,
    subtract,
    multiply,
    divide,
    modulo,
    concat,
};

[[nodiscard]] std::string_view to_string(UnaryOp op) noexcept;
[[nodiscard]] std::string_view to_string(BinaryOp op) noexcept;

enum class LogicalOp : std::uint8_t { logical_and, logical_or };

[[nodiscard]] std::string_view to_string(LogicalOp op) noexcept;

struct UnaryExpr {
    UnaryOp op{UnaryOp::negate};
    Box<Expr> operand;

    bool operator==(const UnaryExpr&) const = default;
};

struct BinaryExpr {
    BinaryOp op{BinaryOp::eq};
    Box<Expr> lhs;
    Box<Expr> rhs;

    bool operator==(const BinaryExpr&) const = default;
};

/// operand AND operand AND ... (or OR). N-ary, so a long chain is one flat node. Always at
/// least two operands. Explicit parentheses nest: (a AND b) AND c has two operands.
struct LogicalExpr {
    LogicalOp op{LogicalOp::logical_and};
    std::vector<Expr> operands;

    bool operator==(const LogicalExpr&) const = default;
};

/// operand IS [NOT] NULL
struct IsNullExpr {
    Box<Expr> operand;
    bool negated{false};

    bool operator==(const IsNullExpr&) const = default;
};

/// operand [NOT] BETWEEN low AND high
struct BetweenExpr {
    Box<Expr> operand;
    Box<Expr> low;
    Box<Expr> high;
    bool negated{false};

    bool operator==(const BetweenExpr&) const = default;
};

/// operand [NOT] IN (item, ...); at least one item.
struct InListExpr {
    Box<Expr> operand;
    std::vector<Expr> items;
    bool negated{false};

    bool operator==(const InListExpr&) const = default;
};

/// operand [NOT] IN (SELECT ...)
struct InSubqueryExpr {
    Box<Expr> operand;
    Box<SelectStmt> query;
    bool negated{false};

    bool operator==(const InSubqueryExpr&) const = default;
};

/// operand [NOT] LIKE pattern
struct LikeExpr {
    Box<Expr> operand;
    Box<Expr> pattern;
    bool negated{false};

    bool operator==(const LikeExpr&) const = default;
};

/// EXISTS (SELECT ...). NOT EXISTS is a logical_not UnaryExpr around this.
struct ExistsExpr {
    Box<SelectStmt> query;

    bool operator==(const ExistsExpr&) const = default;
};

/// (SELECT ...) used as a value.
struct SubqueryExpr {
    Box<SelectStmt> query;

    bool operator==(const SubqueryExpr&) const = default;
};

/// name([DISTINCT] arg, ...) or name(*). Covers aggregates (count, sum, ...) and scalars.
struct FunctionCall {
    std::string name;
    std::vector<Expr> args;
    bool distinct{false};
    bool star{false};  ///< count(*); args is then empty.

    bool operator==(const FunctionCall&) const = default;
};

struct WhenClause {
    Box<Expr> condition;
    Box<Expr> result;

    bool operator==(const WhenClause&) const = default;
};

/// CASE [operand] WHEN ... THEN ... [ELSE ...] END; at least one WHEN.
struct CaseExpr {
    std::optional<Box<Expr>> operand;
    std::vector<WhenClause> whens;
    std::optional<Box<Expr>> else_result;

    bool operator==(const CaseExpr&) const = default;
};

/// CAST(operand AS type)
struct CastExpr {
    Box<Expr> operand;
    DataType type;

    bool operator==(const CastExpr&) const = default;
};

using ExprNode = std::variant<Literal, ColumnRef, Parameter, UnaryExpr, BinaryExpr, LogicalExpr, IsNullExpr,
                              BetweenExpr, InListExpr, InSubqueryExpr, LikeExpr, ExistsExpr, SubqueryExpr, FunctionCall,
                              CaseExpr, CastExpr>;

struct Expr {
    ExprNode node;
    SourcePos pos;  ///< Where the expression starts. Not part of equality.

    template <typename T>
    [[nodiscard]] bool is() const noexcept {
        return std::holds_alternative<T>(node);
    }
    template <typename T>
    [[nodiscard]] const T& as() const {
        return std::get<T>(node);
    }
    template <typename T>
    [[nodiscard]] T& as() {
        return std::get<T>(node);
    }

    /// Structural equality; ignores `pos`. Defined out of line, where every node type is complete.
    friend bool operator==(const Expr& a, const Expr& b);
};

// ---------------------------------------------------------------------------------------------
// SELECT
// ---------------------------------------------------------------------------------------------

/// `*` or `table.*` in a select list.
struct Wildcard {
    std::optional<std::string> table;

    bool operator==(const Wildcard&) const = default;
};

/// expr [[AS] alias] in a select list.
struct SelectExpr {
    Expr expr;
    std::optional<std::string> alias;

    bool operator==(const SelectExpr&) const = default;
};

using SelectItem = std::variant<Wildcard, SelectExpr>;

struct TableRef;

/// table [[AS] alias]
struct NamedTable {
    std::string name;
    std::optional<std::string> alias;

    bool operator==(const NamedTable&) const = default;
};

/// (SELECT ...) [AS] alias
struct DerivedTable {
    Box<SelectStmt> query;
    std::string alias;

    bool operator==(const DerivedTable&) const = default;
};

enum class JoinKind : std::uint8_t { inner, left, right, full, cross };

[[nodiscard]] std::string_view to_string(JoinKind kind) noexcept;

struct NoJoinCondition {
    bool operator==(const NoJoinCondition&) const = default;
};

struct JoinOn {
    Expr condition;

    bool operator==(const JoinOn&) const = default;
};

struct JoinUsing {
    std::vector<std::string> columns;

    bool operator==(const JoinUsing&) const = default;
};

/// CROSS joins (and comma-separated FROM items) carry NoJoinCondition; every other kind
/// carries ON or USING.
using JoinCondition = std::variant<NoJoinCondition, JoinOn, JoinUsing>;

struct JoinedTable {
    JoinKind kind{JoinKind::inner};
    Box<TableRef> left;
    Box<TableRef> right;
    JoinCondition condition;

    bool operator==(const JoinedTable&) const = default;
};

struct TableRef {
    std::variant<NamedTable, DerivedTable, JoinedTable> node;

    bool operator==(const TableRef&) const = default;
};

enum class SortOrder : std::uint8_t { ascending, descending };

struct OrderItem {
    Expr expr;
    SortOrder order{SortOrder::ascending};

    bool operator==(const OrderItem&) const = default;
};

struct SelectStmt {
    bool distinct{false};
    std::vector<SelectItem> items;
    std::optional<TableRef> from;
    std::optional<Expr> where;
    std::vector<Expr> group_by;
    std::optional<Expr> having;
    std::vector<OrderItem> order_by;
    std::optional<Expr> limit;
    std::optional<Expr> offset;

    bool operator==(const SelectStmt&) const = default;
};

// ---------------------------------------------------------------------------------------------
// CREATE TABLE
// ---------------------------------------------------------------------------------------------

struct NotNullConstraint {
    bool operator==(const NotNullConstraint&) const = default;
};

struct PrimaryKeyConstraint {
    bool operator==(const PrimaryKeyConstraint&) const = default;
};

struct UniqueConstraint {
    bool operator==(const UniqueConstraint&) const = default;
};

struct DefaultConstraint {
    Expr value;

    bool operator==(const DefaultConstraint&) const = default;
};

struct CheckConstraint {
    Expr condition;

    bool operator==(const CheckConstraint&) const = default;
};

/// REFERENCES table [(column)]
struct ReferencesConstraint {
    std::string table;
    std::optional<std::string> column;

    bool operator==(const ReferencesConstraint&) const = default;
};

using ColumnConstraint = std::variant<NotNullConstraint, PrimaryKeyConstraint, UniqueConstraint, DefaultConstraint,
                                      CheckConstraint, ReferencesConstraint>;

struct ColumnDef {
    std::string name;
    DataType type;
    std::vector<ColumnConstraint> constraints;  ///< In source order.

    bool operator==(const ColumnDef&) const = default;
};

/// PRIMARY KEY (columns)
struct TablePrimaryKey {
    std::vector<std::string> columns;

    bool operator==(const TablePrimaryKey&) const = default;
};

/// UNIQUE (columns)
struct TableUnique {
    std::vector<std::string> columns;

    bool operator==(const TableUnique&) const = default;
};

/// CHECK (condition)
struct TableCheck {
    Expr condition;

    bool operator==(const TableCheck&) const = default;
};

/// FOREIGN KEY (columns) REFERENCES table [(columns)]
struct TableForeignKey {
    std::vector<std::string> columns;
    std::string referenced_table;
    std::vector<std::string> referenced_columns;  ///< Empty: the referenced table's primary key.

    bool operator==(const TableForeignKey&) const = default;
};

struct TableConstraint {
    std::optional<std::string> name;  ///< CONSTRAINT name
    std::variant<TablePrimaryKey, TableUnique, TableCheck, TableForeignKey> node;

    bool operator==(const TableConstraint&) const = default;
};

struct CreateTableStmt {
    std::string name;
    bool if_not_exists{false};
    std::vector<ColumnDef> columns;  ///< At least one.
    std::vector<TableConstraint> constraints;

    bool operator==(const CreateTableStmt&) const = default;
};

// ---------------------------------------------------------------------------------------------
// INSERT / UPDATE / DELETE
// ---------------------------------------------------------------------------------------------

/// VALUES (row), (row), ...; every row has the same, non-zero width.
struct ValuesSource {
    std::vector<std::vector<Expr>> rows;

    bool operator==(const ValuesSource&) const = default;
};

struct InsertStmt {
    std::string table;
    std::vector<std::string> columns;  ///< Empty: all columns in table order.
    std::variant<ValuesSource, SelectStmt> source;

    bool operator==(const InsertStmt&) const = default;
};

struct Assignment {
    std::string column;
    Expr value;

    bool operator==(const Assignment&) const = default;
};

struct UpdateStmt {
    std::string table;
    std::vector<Assignment> assignments;  ///< At least one.
    std::optional<Expr> where;

    bool operator==(const UpdateStmt&) const = default;
};

struct DeleteStmt {
    std::string table;
    std::optional<Expr> where;

    bool operator==(const DeleteStmt&) const = default;
};

/// CREATE [UNIQUE] INDEX [IF NOT EXISTS] name ON table (column, ...)
struct CreateIndexStmt {
    std::string name;
    std::string table;
    std::vector<std::string> columns;  ///< At least one.
    bool unique{false};
    bool if_not_exists{false};

    bool operator==(const CreateIndexStmt&) const = default;
};

/// BEGIN / START TRANSACTION [ISOLATION LEVEL ...], COMMIT, ROLLBACK. Executed by a session,
/// never bound into a plan.
struct TransactionStmt {
    enum class Kind : std::uint8_t { begin, commit, rollback };
    Kind kind{Kind::begin};
    bool serializable{false};  ///< ISOLATION LEVEL SERIALIZABLE (BEGIN only).

    bool operator==(const TransactionStmt&) const = default;
};

using Statement =
    std::variant<CreateTableStmt, InsertStmt, UpdateStmt, DeleteStmt, SelectStmt, CreateIndexStmt, TransactionStmt>;

// ---------------------------------------------------------------------------------------------
// Printing
// ---------------------------------------------------------------------------------------------
//
// Canonical SQL text: keywords upper case, names quoted only where needed, and the fewest
// parentheses that keep the tree's shape (or every compound expression parenthesised, with
// PrintOptions::fully_parenthesize). parse(to_sql(ast)) == ast for every tree the parser
// produces, under the same ParserOptions.

struct PrintOptions {
    /// Wrap every non-primary expression in parentheses: "((a + b) * c)". Makes the tree
    /// shape explicit, at the cost of one nesting level per tree level when re-parsed.
    bool fully_parenthesize{false};
};

[[nodiscard]] std::string to_sql(const Statement& statement, const PrintOptions& options = {});
[[nodiscard]] std::string to_sql(const SelectStmt& select, const PrintOptions& options = {});
[[nodiscard]] std::string to_sql(const Expr& expr, const PrintOptions& options = {});
[[nodiscard]] std::string to_sql(const TableRef& table, const PrintOptions& options = {});
[[nodiscard]] std::string to_sql(const DataType& type);

/// `name` as SQL: bare if it is a lower-case unquoted name that is not a reserved keyword,
/// otherwise double-quoted with embedded quotes doubled.
[[nodiscard]] std::string quote_identifier(std::string_view name);

}  // namespace blackbox::storage::sql
