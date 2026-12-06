#pragma once

// SQL type system: logical types, typed constant values and the conversions between them.
//
// Type families and their implicit (lossless) widening:
//   numeric   SMALLINT < INTEGER < BIGINT < DECIMAL(p,s) < REAL < DOUBLE PRECISION
//   string    CHAR(n), VARCHAR(n) (n = 0: unbounded) and TEXT, all mutually compatible
//   temporal  DATE < TIMESTAMP
//   BOOLEAN and BLOB stand alone.
// NULL converts to every type. `unknown` is the type of a `?` parameter whose type the binder
// has not inferred yet.
//
// Conversion strictness (CastMode):
//   implicit    lossless widening within a family, and string <-> string. Used for operands.
//   assignment  implicit, plus numeric narrowing and TIMESTAMP -> DATE, checked at run time
//               (or at bind time for constants). Strings must fit their target length. Used for
//               INSERT / UPDATE / DEFAULT.
//   explicit_   assignment, plus string <-> numeric / boolean / temporal, boolean <-> integer,
//               and anything except BLOB -> string. Over-long strings are truncated. Used for CAST.
//
// Values: integers of every width are int64, DECIMAL is a scaled int64 (so precision <= 18),
// DATE is days since 1970-01-01 and TIMESTAMP is microseconds since 1970-01-01 00:00:00, both in
// the proleptic Gregorian calendar for years 1..9999.

#include "blackbox/storage/sql/ast.hpp"
#include "blackbox/storage/sql/token.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace blackbox::storage::sql {

enum class TypeId : std::uint8_t {
    unknown,  ///< Untyped parameter, awaiting inference.
    null_,    ///< The type of the NULL literal.
    boolean,
    smallint,
    integer,
    bigint,
    decimal,
    real,
    double_,
    char_,
    varchar,
    text,
    blob,
    date,
    timestamp,
};

inline constexpr std::uint32_t kMaxDecimalPrecision = 18;
inline constexpr std::uint32_t kMaxStringLength = 10U * 1024U * 1024U;

struct LogicalType {
    TypeId id{TypeId::unknown};
    std::uint32_t length{0};  ///< CHAR / VARCHAR length in characters (VARCHAR 0 = unbounded); DECIMAL precision.
    std::uint32_t scale{0};   ///< DECIMAL scale.

    bool operator==(const LogicalType&) const = default;

    [[nodiscard]] static constexpr LogicalType of(TypeId id) noexcept { return LogicalType{id, 0, 0}; }
    [[nodiscard]] static constexpr LogicalType decimal(std::uint32_t precision, std::uint32_t scale) noexcept {
        return LogicalType{TypeId::decimal, precision, scale};
    }
    [[nodiscard]] static constexpr LogicalType varchar(std::uint32_t length) noexcept {
        return LogicalType{TypeId::varchar, length, 0};
    }
    [[nodiscard]] static constexpr LogicalType char_(std::uint32_t length) noexcept {
        return LogicalType{TypeId::char_, length, 0};
    }
};

/// "INTEGER", "VARCHAR(20)", "DECIMAL(10,2)", "NULL", "UNKNOWN".
[[nodiscard]] std::string to_string(const LogicalType& type);

[[nodiscard]] constexpr bool is_integer(TypeId id) noexcept {
    return id == TypeId::smallint || id == TypeId::integer || id == TypeId::bigint;
}
[[nodiscard]] constexpr bool is_numeric(TypeId id) noexcept {
    return is_integer(id) || id == TypeId::decimal || id == TypeId::real || id == TypeId::double_;
}
[[nodiscard]] constexpr bool is_string(TypeId id) noexcept {
    return id == TypeId::char_ || id == TypeId::varchar || id == TypeId::text;
}
[[nodiscard]] constexpr bool is_temporal(TypeId id) noexcept { return id == TypeId::date || id == TypeId::timestamp; }

/// Same family: both numeric, both string, both temporal, or the same type id.
[[nodiscard]] bool same_family(TypeId a, TypeId b) noexcept;

/// Validates a parsed column type and maps it to a LogicalType: DECIMAL defaults to (18, 0)
/// and allows precision 1..18; CHAR defaults to length 1; VARCHAR without length is unbounded;
/// string lengths are capped at kMaxStringLength.
[[nodiscard]] SqlResult<LogicalType> logical_type_from(const DataType& type);

/// The narrowest type both arguments widen to implicitly, or nullopt. Numeric: wider of two
/// integers; DECIMAL with integers/decimals keeps the larger scale and integer digits (capped
/// at 18 digits); anything with REAL/DOUBLE is DOUBLE (REAL with REAL or SMALLINT stays REAL).
/// Strings: TEXT unless identical. Temporal: TIMESTAMP if either is. NULL / unknown yield the other.
[[nodiscard]] std::optional<LogicalType> common_type(const LogicalType& a, const LogicalType& b);

enum class CastMode : std::uint8_t { implicit, assignment, explicit_ };

/// Whether values of `from` may be converted to `to` under `mode` (individual values may still
/// fail a range or length check).
[[nodiscard]] bool can_cast(const LogicalType& from, const LogicalType& to, CastMode mode) noexcept;

// ---------------------------------------------------------------------------------------------
// Values
// ---------------------------------------------------------------------------------------------

/// DECIMAL value: unscaled * 10^-scale.
struct Decimal {
    std::int64_t unscaled{0};
    std::uint32_t scale{0};

    bool operator==(const Decimal&) const = default;
};

struct Date {
    std::int32_t days{0};  ///< Since 1970-01-01.

    bool operator==(const Date&) const = default;
};

struct Timestamp {
    std::int64_t micros{0};  ///< Since 1970-01-01 00:00:00.

    bool operator==(const Timestamp&) const = default;
};

/// A typed constant. Which alternative holds a value of each type:
///   NULL -> NullValue; BOOLEAN -> bool; SMALLINT/INTEGER/BIGINT -> int64; DECIMAL -> Decimal;
///   REAL/DOUBLE -> double; CHAR/VARCHAR/TEXT -> string; BLOB -> bytes; DATE -> Date;
///   TIMESTAMP -> Timestamp.
using Value = std::variant<NullValue, bool, std::int64_t, double, Decimal, std::string, std::vector<std::uint8_t>,
                           Date, Timestamp>;

[[nodiscard]] inline bool is_null(const Value& value) noexcept { return std::holds_alternative<NullValue>(value); }

/// Converts a constant of type `from` to type `to`. Fails with type_mismatch if the types
/// cannot be converted under `mode`, and with invalid_value if this value cannot (out of range,
/// too long, malformed text). The error position is left at its default for the caller to set.
[[nodiscard]] SqlResult<Value> cast_value(const Value& value, const LogicalType& from, const LogicalType& to,
                                          CastMode mode);

/// SQL literal text for a constant: NULL, TRUE, 42, 1.5, 12.30, 'it''s', X'0A', DATE '2024-01-31',
/// TIMESTAMP '2024-01-31 12:00:00'.
[[nodiscard]] std::string format_value(const Value& value);

/// Three-way comparison (-1, 0, 1) of two non-NULL constants: numbers of any width, DECIMAL
/// scale or floating type against each other, strings and blobs bytewise, booleans (false <
/// true), and dates / timestamps against each other. nullopt if either is NULL or the kinds are
/// not comparable.
[[nodiscard]] std::optional<int> compare_values(const Value& a, const Value& b);

/// Where a value sits on a number line (numbers as themselves, booleans 0/1, dates in days,
/// timestamps in days with fractions); nullopt for strings, blobs and NULL. Used for range
/// selectivity estimates.
[[nodiscard]] std::optional<double> numeric_position(const Value& value) noexcept;

/// Number of Unicode code points in UTF-8 text (bytes that are not continuation bytes).
[[nodiscard]] std::size_t utf8_length(std::string_view text) noexcept;

/// 'YYYY-MM-DD' (years 0001..9999) -> days since the epoch.
[[nodiscard]] std::optional<Date> parse_date(std::string_view text) noexcept;
/// 'YYYY-MM-DD[( |T)HH:MM[:SS[.ffffff]]]' -> microseconds since the epoch.
[[nodiscard]] std::optional<Timestamp> parse_timestamp(std::string_view text) noexcept;
[[nodiscard]] std::string format_date(Date date);
[[nodiscard]] std::string format_timestamp(Timestamp timestamp);
[[nodiscard]] std::string format_decimal(Decimal value);

}  // namespace blackbox::storage::sql
