#pragma once

// Tokens, source positions and errors shared by the SQL lexer and parser.

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

namespace blackbox::storage::sql {

/// Position of a byte in the SQL text.
struct SourcePos {
    std::uint32_t line{1};    ///< 1-based.
    std::uint32_t column{1};  ///< 1-based, counted in bytes.
    std::size_t offset{0};    ///< Byte offset into the SQL text.

    bool operator==(const SourcePos&) const = default;
};

enum class TokenKind : std::uint8_t {
    end_of_input,

    // Literals and names.
    identifier,         ///< Unquoted name (also contextual words such as KEY, IF and type names).
    quoted_identifier,  ///< "name" or `name`; the lexeme includes the quotes.
    integer_literal,    ///< 42
    float_literal,      ///< 4.2, .5, 1e9, 3.
    string_literal,     ///< 'text'; the lexeme includes the quotes.
    blob_literal,       ///< X'0A1B'; the lexeme includes the prefix and quotes.
    parameter,          ///< ?

    // Punctuation and operators.
    left_paren,
    right_paren,
    comma,
    semicolon,
    dot,
    star,
    plus,
    minus,
    slash,
    percent,
    concat,  ///< ||
    eq,      ///< =
    neq,     ///< <> or !=
    lt,
    lt_eq,
    gt,
    gt_eq,

    // Reserved keywords. Keep in alphabetical order; the lexer relies on it.
    kw_all,
    kw_and,
    kw_as,
    kw_asc,
    kw_between,
    kw_by,
    kw_case,
    kw_cast,
    kw_check,
    kw_constraint,
    kw_create,
    kw_cross,
    kw_default,
    kw_delete,
    kw_desc,
    kw_distinct,
    kw_else,
    kw_end,
    kw_exists,
    kw_false,
    kw_foreign,
    kw_from,
    kw_full,
    kw_group,
    kw_having,
    kw_in,
    kw_inner,
    kw_insert,
    kw_into,
    kw_is,
    kw_join,
    kw_left,
    kw_like,
    kw_limit,
    kw_not,
    kw_null,
    kw_offset,
    kw_on,
    kw_or,
    kw_order,
    kw_outer,
    kw_primary,
    kw_references,
    kw_right,
    kw_select,
    kw_set,
    kw_table,
    kw_then,
    kw_true,
    kw_unique,
    kw_update,
    kw_using,
    kw_values,
    kw_when,
    kw_where,
};

[[nodiscard]] constexpr bool is_keyword(TokenKind kind) noexcept {
    return kind >= TokenKind::kw_all && kind <= TokenKind::kw_where;
}

/// Human-readable name of a token kind: "SELECT", "'('", "identifier", "end of input".
[[nodiscard]] std::string_view to_string(TokenKind kind) noexcept;

/// Reserved keyword spelled `word` (any case), or TokenKind::identifier if it is not one.
[[nodiscard]] TokenKind keyword_kind(std::string_view word) noexcept;

struct Token {
    TokenKind kind{TokenKind::end_of_input};
    std::string_view lexeme;  ///< Exact source text of the token (a view into the SQL text).
    SourcePos pos;

    bool operator==(const Token&) const = default;
};

enum class SqlErrc : std::uint8_t {
    unexpected_character = 1,  ///< A byte that cannot start any token.
    unterminated_string,       ///< '... without the closing quote.
    unterminated_identifier,   ///< "... or `... without the closing quote.
    unterminated_comment,      ///< /* ... without */.
    empty_identifier,          ///< "" or ``.
    invalid_number,            ///< Malformed numeric literal, or one outside int64 / double range.
    invalid_blob,              ///< X'...' with a non-hex digit or an odd number of digits.
    unexpected_token,          ///< The grammar does not allow this token here.
    nesting_too_deep,          ///< Expressions or subqueries nest deeper than ParserOptions::max_depth.
    invalid_type,              ///< Unknown type name or bad type parameters.
    arity_mismatch,            ///< INSERT rows of different widths, or not matching the column list.

    // Semantic (binder and catalog) errors.
    unknown_table,             ///< No table with that name.
    unknown_column,            ///< No column with that name in scope.
    ambiguous_column,          ///< The name matches columns of more than one table in scope.
    duplicate_table,           ///< CREATE TABLE of an existing table.
    duplicate_column,          ///< A column name repeated in a definition, insert list or SET.
    duplicate_alias,           ///< Two FROM items with the same name or alias.
    type_mismatch,             ///< Operand or value types are incompatible.
    invalid_value,             ///< A constant cannot be converted: out of range, too long, bad date.
    grouping_error,            ///< A column outside GROUP BY used without an aggregate.
    aggregate_misuse,          ///< An aggregate where none is allowed, or nested aggregates.
    unknown_function,          ///< No function with that name.
    invalid_arguments,         ///< Wrong argument count or types for a function.
    invalid_constraint,        ///< A malformed PRIMARY KEY, UNIQUE, CHECK, DEFAULT or FOREIGN KEY.
    not_null_violation,        ///< NULL assigned to a NOT NULL column.
    undetermined_parameter,    ///< A `?` whose type cannot be inferred from its context.
    unsupported,               ///< Valid SQL this engine does not implement.
    dependent_objects,         ///< DROP TABLE of a table other tables reference.
    catalog_corrupt,           ///< A serialized catalog fails its checksum or layout checks.

    // Execution errors.
    unique_violation,          ///< A PRIMARY KEY or UNIQUE constraint would be violated.
    foreign_key_violation,     ///< A FOREIGN KEY would reference a missing row, or orphan one.
    check_violation,           ///< A CHECK constraint evaluated to FALSE.
    division_by_zero,
    cardinality_violation,     ///< A scalar subquery returned more than one row.
    transaction_conflict,      ///< Write conflict or serialization failure; the transaction was rolled back.
    transaction_state,         ///< BEGIN inside a transaction, statements in a failed transaction, ...
    storage_failure,           ///< The storage layer reported an I/O or corruption error.
    permission_denied,         ///< The session's AccessController refused the statement or a row write.
};

[[nodiscard]] std::string_view to_string(SqlErrc code) noexcept;

struct SqlError {
    SqlErrc code{SqlErrc::unexpected_token};
    std::string message;
    SourcePos pos;

    bool operator==(const SqlError&) const = default;
};

/// Renders an error compiler-style with the offending line and a caret:
///
///     3:14: error: expected expression, found FROM
///      3 | SELECT a, b, FROM t
///        |              ^
[[nodiscard]] std::string format_error(const SqlError& error, std::string_view sql);

/// Either a value or an SqlError.
template <typename T>
class SqlResult {
public:
    SqlResult(T value) : state_(std::in_place_index<0>, std::move(value)) {}         // NOLINT: implicit by design
    SqlResult(SqlError error) : state_(std::in_place_index<1>, std::move(error)) {}  // NOLINT: implicit by design

    [[nodiscard]] bool ok() const noexcept { return state_.index() == 0; }
    [[nodiscard]] explicit operator bool() const noexcept { return ok(); }

    /// The value. Throws std::bad_variant_access if this holds an error.
    [[nodiscard]] T& value() & { return std::get<0>(state_); }
    [[nodiscard]] const T& value() const& { return std::get<0>(state_); }
    [[nodiscard]] T&& value() && { return std::get<0>(std::move(state_)); }

    /// The error. Throws std::bad_variant_access if this holds a value.
    [[nodiscard]] const SqlError& error() const& { return std::get<1>(state_); }

private:
    std::variant<T, SqlError> state_;
};

}  // namespace blackbox::storage::sql
