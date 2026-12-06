#pragma once

// bb-nl2sql: structured query intent, the common input of the compiler.
//
// An Intent says *what* is asked in vocabulary terms (entity, fields, measures, filters, time
// window, ordering, limit) without SQL. It comes from one of two front ends:
//
//   * an English question, parsed deterministically against a lexicon derived from the live
//     catalog (Compiler::parse_question), or
//   * structured intent JSON (parse_intent_json), e.g. emitted by an upstream assistant's tool
//     call. The JSON form names an "operation", which must be "read": anything else is
//     refused as a mutation before any name is resolved.
//
// Names in an Intent are phrases ("amount", "customer name", "payments.amount"); the compiler
// resolves them against the catalog into the IR (ir.hpp). An Intent can only express reads:
// there is no field through which an insert, update, delete or DDL could be requested.
//
// JSON form (strict; unknown keys are errors):
//
//   {"operation": "read", "entity": "payments",
//    "fields": ["status"],
//    "measures": [{"aggregate": "sum", "field": "amount"}, {"aggregate": "count"}],
//    "group_by": ["currency"],
//    "filters": [{"field": "status", "op": "eq", "values": ["approved"]}],
//    "time": {"range": "last", "count": 30, "unit": "day"},
//    "sort": [{"measure": 0, "descending": true}, {"field": "currency"}],
//    "limit": 10, "distinct": false}
//
// Aggregates: count, count_distinct, sum, avg, min, max. Operators: eq, ne, lt, le, gt, ge,
// between, in, not_in, contains, starts_with, ends_with, is_null, is_not_null. Time ranges:
// last (count, unit), this (unit), previous (unit), today, yesterday, since (from), before
// (to), after (from), on (from), between (from, to), year (count); dates are YYYY-MM-DD.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace blackbox::nl2sql {

/// A byte range of the question (or JSON text) a diagnostic or phrase refers to.
struct Span {
    std::size_t offset{0};
    std::size_t length{0};

    bool operator==(const Span&) const = default;
};

enum class Errc : std::uint8_t {
    mutation_blocked = 1,      ///< The request would write or change schema: refused outright.
    not_understood,            ///< A word or construct the grammar does not accept.
    invalid_intent,            ///< Malformed structured intent.
    unknown_entity,
    ambiguous_entity,
    unknown_field,
    ambiguous_field,
    no_join_path,              ///< The field's table is not reachable many-to-one from the entity.
    ambiguous_join_path,
    type_mismatch,             ///< An aggregate or operator that the column's type does not support.
    invalid_value,             ///< A value that does not convert to the column's type.
    limit_exceeded,
    table_not_permitted,       ///< No row-level policy covers the table: fail closed.
    column_denied,             ///< The column may not be referenced at all.
    invalid_policy,            ///< The security policy does not fit the live catalog.
    catalog_validation_failed, ///< The generated SQL does not bind against the live catalog.
    stale_catalog,             ///< The catalog changed since the query was compiled.
    unsupported,
    execution_failed,          ///< The database refused or failed the compiled query.
};

[[nodiscard]] std::string_view to_string(Errc code) noexcept;

struct Diagnostic {
    Errc code{Errc::not_understood};
    std::string message;
    Span span;  ///< Into the question or intent text, when known.
};

template <typename T>
using Result = std::variant<T, Diagnostic>;

enum class Aggregate : std::uint8_t { count, count_distinct, sum, avg, min, max };

enum class CompareOp : std::uint8_t {
    eq,
    ne,
    lt,
    le,
    gt,
    ge,
    between,
    in,
    not_in,
    contains,
    starts_with,
    ends_with,
    is_null,
    is_not_null,
};

[[nodiscard]] std::string_view to_string(Aggregate aggregate) noexcept;
[[nodiscard]] std::string_view to_string(CompareOp op) noexcept;

/// A vocabulary phrase naming a table or column.
struct Phrase {
    std::string text;  ///< Normalized: lower case, single spaces.
    Span span;

    bool operator==(const Phrase&) const = default;
};

/// A literal as written; typed against its column during lowering.
struct IntentValue {
    std::string text;
    /// Quoted in the question (or given as a JSON string): compared exactly. Bare words are
    /// compared case-insensitively against text columns.
    bool exact{true};
    Span span;

    bool operator==(const IntentValue&) const = default;
};

struct Measure {
    Aggregate aggregate{Aggregate::count};
    std::optional<Phrase> field;  ///< Absent for count(*).
    Span span;

    bool operator==(const Measure&) const = default;
};

struct Filter {
    Phrase field;
    CompareOp op{CompareOp::eq};
    std::vector<IntentValue> values;
    Span span;

    bool operator==(const Filter&) const = default;
};

enum class TimeUnit : std::uint8_t { day, week, month, year };

struct TimeRange {
    enum class Kind : std::uint8_t { last, this_, previous, today, yesterday, since, before, after, on, between, year };
    Kind kind{Kind::last};
    std::uint32_t count{1};       ///< last: N units; year: the year.
    TimeUnit unit{TimeUnit::day};
    std::string from;             ///< YYYY-MM-DD
    std::string to;               ///< YYYY-MM-DD
    std::optional<Phrase> field;  ///< The date/time column; default: the entity's time column.
    Span span;

    bool operator==(const TimeRange&) const = default;
};

struct Sort {
    std::optional<Phrase> field;          ///< Sort by a column ...
    std::optional<std::size_t> measure;   ///< ... or by measures[measure] ...
    bool by_time{false};                  ///< ... or by the entity's time column ("latest 10").
    bool descending{false};

    bool operator==(const Sort&) const = default;
};

struct Intent {
    std::optional<Phrase> entity;
    std::vector<Phrase> fields;      ///< Listed columns; with measures they become groupings.
    std::vector<Measure> measures;
    std::vector<Phrase> group_by;
    std::vector<Filter> filters;
    std::optional<TimeRange> time;
    std::vector<Sort> sort;
    std::optional<std::uint64_t> limit;
    bool distinct{false};

    bool operator==(const Intent&) const = default;
};

/// Parses structured intent JSON (see the header comment).
[[nodiscard]] Result<Intent> parse_intent_json(std::string_view json);

/// Canonical one-line rendering, for logs and tests.
[[nodiscard]] std::string to_string(const Intent& intent);

}  // namespace blackbox::nl2sql
