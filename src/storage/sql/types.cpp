#include "blackbox/storage/sql/types.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <limits>
#include <string>
#include <system_error>
#include <type_traits>

namespace blackbox::storage::sql {
namespace {

constexpr std::array<std::int64_t, 19> kPow10 = [] {
    std::array<std::int64_t, 19> table{};
    std::int64_t value = 1;
    for (std::size_t i = 0; i < table.size(); ++i) {
        table[i] = value;
        if (i + 1 < table.size()) {
            value *= 10;
        }
    }
    return table;
}();

constexpr std::int64_t kMicrosPerSecond = 1'000'000;
constexpr std::int64_t kMicrosPerDay = 86'400 * kMicrosPerSecond;

SqlError value_error(std::string message) { return SqlError{SqlErrc::invalid_value, std::move(message), {}}; }

int numeric_rank(TypeId id) noexcept {
    switch (id) {
        case TypeId::smallint: return 1;
        case TypeId::integer: return 2;
        case TypeId::bigint: return 3;
        case TypeId::decimal: return 4;
        case TypeId::real: return 5;
        case TypeId::double_: return 6;
        default: return 0;
    }
}

std::uint32_t integer_digits(TypeId id) noexcept {
    switch (id) {
        case TypeId::smallint: return 5;
        case TypeId::integer: return 10;
        default: return 19;
    }
}

std::string_view trim(std::string_view text) noexcept {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '\n' || text.front() == '\r')) {
        text.remove_prefix(1);
    }
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\n' || text.back() == '\r')) {
        text.remove_suffix(1);
    }
    return text;
}

char ascii_lower(char c) noexcept { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c; }

bool iequals(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (ascii_lower(a[i]) != ascii_lower(b[i])) {
            return false;
        }
    }
    return true;
}

/// Divides by 10^digits, rounding half away from zero.
std::int64_t round_div_pow10(std::int64_t value, std::uint32_t digits) noexcept {
    if (digits == 0) {
        return value;
    }
    if (digits > 18) {
        return 0;
    }
    const std::int64_t factor = kPow10[digits];
    std::int64_t quotient = value / factor;
    const std::int64_t remainder = value % factor;
    const std::int64_t twice = remainder < 0 ? -remainder : remainder;
    if (twice >= factor - twice) {  // |remainder| * 2 >= factor, without overflow
        quotient += value < 0 ? -1 : 1;
    }
    return quotient;
}

/// value * 10^digits, or nullopt on overflow.
std::optional<std::int64_t> mul_pow10(std::int64_t value, std::uint32_t digits) noexcept {
    if (value == 0) {
        return 0;
    }
    if (digits > 18) {
        return std::nullopt;
    }
    const std::int64_t factor = kPow10[digits];
    if (value > std::numeric_limits<std::int64_t>::max() / factor ||
        value < std::numeric_limits<std::int64_t>::min() / factor) {
        return std::nullopt;
    }
    return value * factor;
}

std::optional<std::int64_t> rescale(std::int64_t unscaled, std::uint32_t from_scale, std::uint32_t to_scale) noexcept {
    if (to_scale >= from_scale) {
        return mul_pow10(unscaled, to_scale - from_scale);
    }
    return round_div_pow10(unscaled, from_scale - to_scale);
}

/// Rounds a double to int64 (half away from zero), or nullopt if out of range.
std::optional<std::int64_t> round_double(double value) noexcept {
    if (!std::isfinite(value)) {
        return std::nullopt;
    }
    const double rounded = std::round(value);
    if (!(rounded >= -9223372036854775808.0 && rounded < 9223372036854775808.0)) {
        return std::nullopt;
    }
    return static_cast<std::int64_t>(rounded);
}

std::optional<std::int64_t> parse_integer_text(std::string_view text) noexcept {
    text = trim(text);
    if (!text.empty() && text.front() == '+') {
        text.remove_prefix(1);
    }
    std::int64_t value = 0;
    const char* const last = text.data() + text.size();
    const auto [ptr, ec] = std::from_chars(text.data(), last, value);
    if (text.empty() || ec != std::errc{} || ptr != last) {
        return std::nullopt;
    }
    return value;
}

std::optional<double> parse_double_text(std::string_view text) noexcept {
    text = trim(text);
    if (!text.empty() && text.front() == '+') {
        text.remove_prefix(1);
    }
    double value = 0.0;
    const char* const last = text.data() + text.size();
    const auto [ptr, ec] = std::from_chars(text.data(), last, value);
    if (text.empty() || ec != std::errc{} || ptr != last || !std::isfinite(value)) {
        return std::nullopt;
    }
    return value;
}

/// Exact decimal text ("-12.345") at `scale`, rounding extra fraction digits half away from zero.
std::optional<std::int64_t> parse_decimal_text(std::string_view text, std::uint32_t scale) noexcept {
    text = trim(text);
    bool negative = false;
    if (!text.empty() && (text.front() == '+' || text.front() == '-')) {
        negative = text.front() == '-';
        text.remove_prefix(1);
    }
    std::int64_t unscaled = 0;
    std::uint32_t fraction_digits = 0;  // Fraction digits kept (at most `scale`).
    bool seen_digit = false;
    bool seen_point = false;
    bool rounding_decided = false;
    bool round_up = false;
    for (const char c : text) {
        if (c == '.') {
            if (seen_point) {
                return std::nullopt;
            }
            seen_point = true;
            continue;
        }
        if (c < '0' || c > '9') {
            return std::nullopt;
        }
        seen_digit = true;
        if (seen_point && fraction_digits == scale) {
            // Beyond the target scale: the first dropped digit decides the rounding.
            if (!rounding_decided) {
                round_up = c >= '5';
                rounding_decided = true;
            }
            continue;
        }
        if (unscaled > (std::numeric_limits<std::int64_t>::max() - 9) / 10) {
            return std::nullopt;
        }
        unscaled = unscaled * 10 + (c - '0');
        if (seen_point) {
            ++fraction_digits;
        }
    }
    if (!seen_digit) {
        return std::nullopt;
    }
    const auto scaled = mul_pow10(unscaled, scale - fraction_digits);
    if (!scaled) {
        return std::nullopt;
    }
    std::int64_t result = *scaled;
    if (round_up) {
        if (result == std::numeric_limits<std::int64_t>::max()) {
            return std::nullopt;
        }
        ++result;
    }
    return negative ? -result : result;
}

std::optional<bool> parse_bool_text(std::string_view text) noexcept {
    text = trim(text);
    for (const std::string_view word : {"true", "t", "yes", "y", "on", "1"}) {
        if (iequals(text, word)) {
            return true;
        }
    }
    for (const std::string_view word : {"false", "f", "no", "n", "off", "0"}) {
        if (iequals(text, word)) {
            return false;
        }
    }
    return std::nullopt;
}

std::int64_t days_from_civil(std::int64_t year, std::int64_t month, std::int64_t day) noexcept {
    year -= month <= 2 ? 1 : 0;
    const std::int64_t era = (year >= 0 ? year : year - 399) / 400;
    const std::int64_t yoe = year - era * 400;
    const std::int64_t doy = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
    const std::int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

struct Civil {
    std::int64_t year;
    std::int64_t month;
    std::int64_t day;
};

Civil civil_from_days(std::int64_t days) noexcept {
    days += 719468;
    const std::int64_t era = (days >= 0 ? days : days - 146096) / 146097;
    const std::int64_t doe = days - era * 146097;
    const std::int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const std::int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const std::int64_t mp = (5 * doy + 2) / 153;
    const std::int64_t day = doy - (153 * mp + 2) / 5 + 1;
    const std::int64_t month = mp < 10 ? mp + 3 : mp - 9;
    return Civil{yoe + era * 400 + (month <= 2 ? 1 : 0), month, day};
}

bool is_leap(std::int64_t year) noexcept { return (year % 4 == 0 && year % 100 != 0) || year % 400 == 0; }

std::int64_t days_in_month(std::int64_t year, std::int64_t month) noexcept {
    constexpr std::array<std::int64_t, 12> kDays{31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    return month == 2 && is_leap(year) ? 29 : kDays[static_cast<std::size_t>(month - 1)];
}

/// Fixed-width run of decimal digits.
std::optional<std::int64_t> digits(std::string_view text, std::size_t at, std::size_t count) noexcept {
    if (at + count > text.size()) {
        return std::nullopt;
    }
    std::int64_t value = 0;
    for (std::size_t i = at; i < at + count; ++i) {
        if (text[i] < '0' || text[i] > '9') {
            return std::nullopt;
        }
        value = value * 10 + (text[i] - '0');
    }
    return value;
}

void append_padded(std::string& out, std::int64_t value, std::size_t width) {
    std::string digits_text = std::to_string(value);
    if (digits_text.size() < width) {
        out.append(width - digits_text.size(), '0');
    }
    out += digits_text;
}

std::string format_double(double value) {
    std::array<char, 64> buffer{};
    const auto result = std::to_chars(buffer.data(), buffer.data() + buffer.size(), value);
    std::string text(buffer.data(), result.ptr);
    if (text.find_first_of(".eEn") == std::string::npos) {
        text += ".0";
    }
    return text;
}

/// Keeps the first `count` code points of UTF-8 text.
std::string truncate_utf8(const std::string& text, std::size_t count) {
    std::size_t seen = 0;
    for (std::size_t i = 0; i < text.size(); ++i) {
        if ((static_cast<unsigned char>(text[i]) & 0xC0U) != 0x80U) {
            if (seen == count) {
                return text.substr(0, i);
            }
            ++seen;
        }
    }
    return text;
}

SqlError range_error(const Value& value, const LogicalType& to) {
    return value_error("value " + format_value(value) + " is out of range for type " + to_string(to));
}

SqlResult<Value> to_boolean(const Value& value, const LogicalType& to) {
    if (const auto* b = std::get_if<bool>(&value)) {
        return Value{*b};
    }
    if (const auto* i = std::get_if<std::int64_t>(&value)) {
        return Value{*i != 0};
    }
    if (const auto* s = std::get_if<std::string>(&value)) {
        if (const auto parsed = parse_bool_text(*s)) {
            return Value{*parsed};
        }
        return value_error("invalid input for type BOOLEAN: " + format_value(value));
    }
    return SqlError{SqlErrc::type_mismatch, "cannot convert to " + to_string(to), {}};
}

SqlResult<Value> to_integer(const Value& value, const LogicalType& to) {
    std::optional<std::int64_t> result;
    if (const auto* i = std::get_if<std::int64_t>(&value)) {
        result = *i;
    } else if (const auto* d = std::get_if<Decimal>(&value)) {
        result = round_div_pow10(d->unscaled, d->scale);
    } else if (const auto* f = std::get_if<double>(&value)) {
        result = round_double(*f);
    } else if (const auto* b = std::get_if<bool>(&value)) {
        result = *b ? 1 : 0;
    } else if (const auto* s = std::get_if<std::string>(&value)) {
        result = parse_integer_text(*s);
        if (!result) {
            return value_error("invalid input for type " + to_string(to) + ": " + format_value(value));
        }
    }
    std::int64_t low = std::numeric_limits<std::int64_t>::min();
    std::int64_t high = std::numeric_limits<std::int64_t>::max();
    if (to.id == TypeId::smallint) {
        low = std::numeric_limits<std::int16_t>::min();
        high = std::numeric_limits<std::int16_t>::max();
    } else if (to.id == TypeId::integer) {
        low = std::numeric_limits<std::int32_t>::min();
        high = std::numeric_limits<std::int32_t>::max();
    }
    if (!result || *result < low || *result > high) {
        return range_error(value, to);
    }
    return Value{*result};
}

SqlResult<Value> to_decimal(const Value& value, const LogicalType& to) {
    std::optional<std::int64_t> unscaled;
    if (const auto* i = std::get_if<std::int64_t>(&value)) {
        unscaled = mul_pow10(*i, to.scale);
    } else if (const auto* d = std::get_if<Decimal>(&value)) {
        unscaled = rescale(d->unscaled, d->scale, to.scale);
    } else if (const auto* f = std::get_if<double>(&value)) {
        unscaled = round_double(*f * static_cast<double>(kPow10[to.scale]));
    } else if (const auto* s = std::get_if<std::string>(&value)) {
        unscaled = parse_decimal_text(*s, to.scale);
        if (!unscaled) {
            return value_error("invalid input for type " + to_string(to) + ": " + format_value(value));
        }
    }
    const std::int64_t limit = kPow10[to.length];  // precision <= 18
    if (!unscaled || *unscaled >= limit || *unscaled <= -limit) {
        return range_error(value, to);
    }
    return Value{Decimal{*unscaled, to.scale}};
}

SqlResult<Value> to_floating(const Value& value, const LogicalType& to) {
    std::optional<double> result;
    if (const auto* i = std::get_if<std::int64_t>(&value)) {
        result = static_cast<double>(*i);
    } else if (const auto* d = std::get_if<Decimal>(&value)) {
        result = static_cast<double>(d->unscaled) / static_cast<double>(kPow10[d->scale]);
    } else if (const auto* f = std::get_if<double>(&value)) {
        result = *f;
    } else if (const auto* s = std::get_if<std::string>(&value)) {
        result = parse_double_text(*s);
        if (!result) {
            return value_error("invalid input for type " + to_string(to) + ": " + format_value(value));
        }
    }
    if (!result) {
        return range_error(value, to);
    }
    if (to.id == TypeId::real) {
        if (std::fabs(*result) > static_cast<double>(std::numeric_limits<float>::max())) {
            return range_error(value, to);
        }
        result = static_cast<double>(static_cast<float>(*result));
    }
    return Value{*result};
}

SqlResult<Value> to_text(const Value& value, const LogicalType& to, CastMode mode) {
    std::string text;
    if (const auto* s = std::get_if<std::string>(&value)) {
        text = *s;
    } else if (const auto* i = std::get_if<std::int64_t>(&value)) {
        text = std::to_string(*i);
    } else if (const auto* f = std::get_if<double>(&value)) {
        text = format_double(*f);
    } else if (const auto* d = std::get_if<Decimal>(&value)) {
        text = format_decimal(*d);
    } else if (const auto* b = std::get_if<bool>(&value)) {
        text = *b ? "true" : "false";
    } else if (const auto* date = std::get_if<Date>(&value)) {
        text = format_date(*date);
    } else if (const auto* ts = std::get_if<Timestamp>(&value)) {
        text = format_timestamp(*ts);
    } else {
        return SqlError{SqlErrc::type_mismatch, "cannot convert to " + to_string(to), {}};
    }
    const std::size_t limit = to.id == TypeId::text ? 0 : to.length;
    if (limit != 0 && utf8_length(text) > limit) {
        if (mode == CastMode::explicit_) {
            return Value{truncate_utf8(text, limit)};
        }
        // Trailing spaces beyond the limit are dropped silently, as in standard SQL.
        const std::string kept = truncate_utf8(text, limit);
        if (text.find_first_not_of(' ', kept.size()) != std::string::npos) {
            return value_error("value " + format_value(value) + " is too long for type " + to_string(to));
        }
        return Value{kept};
    }
    return Value{std::move(text)};
}

SqlResult<Value> to_date(const Value& value, const LogicalType& to) {
    if (const auto* date = std::get_if<Date>(&value)) {
        return Value{*date};
    }
    if (const auto* ts = std::get_if<Timestamp>(&value)) {
        std::int64_t days = ts->micros / kMicrosPerDay;
        if (ts->micros % kMicrosPerDay < 0) {
            --days;
        }
        return Value{Date{static_cast<std::int32_t>(days)}};
    }
    if (const auto* s = std::get_if<std::string>(&value)) {
        if (const auto parsed = parse_date(trim(*s))) {
            return Value{*parsed};
        }
        return value_error("invalid input for type DATE: " + format_value(value));
    }
    return SqlError{SqlErrc::type_mismatch, "cannot convert to " + to_string(to), {}};
}

SqlResult<Value> to_timestamp(const Value& value, const LogicalType& to) {
    if (const auto* ts = std::get_if<Timestamp>(&value)) {
        return Value{*ts};
    }
    if (const auto* date = std::get_if<Date>(&value)) {
        return Value{Timestamp{static_cast<std::int64_t>(date->days) * kMicrosPerDay}};
    }
    if (const auto* s = std::get_if<std::string>(&value)) {
        if (const auto parsed = parse_timestamp(trim(*s))) {
            return Value{*parsed};
        }
        return value_error("invalid input for type TIMESTAMP: " + format_value(value));
    }
    return SqlError{SqlErrc::type_mismatch, "cannot convert to " + to_string(to), {}};
}

}  // namespace

std::string to_string(const LogicalType& type) {
    switch (type.id) {
        case TypeId::unknown: return "UNKNOWN";
        case TypeId::null_: return "NULL";
        case TypeId::boolean: return "BOOLEAN";
        case TypeId::smallint: return "SMALLINT";
        case TypeId::integer: return "INTEGER";
        case TypeId::bigint: return "BIGINT";
        case TypeId::decimal:
            return "DECIMAL(" + std::to_string(type.length) + "," + std::to_string(type.scale) + ")";
        case TypeId::real: return "REAL";
        case TypeId::double_: return "DOUBLE PRECISION";
        case TypeId::char_: return "CHAR(" + std::to_string(type.length) + ")";
        case TypeId::varchar: return type.length == 0 ? "VARCHAR" : "VARCHAR(" + std::to_string(type.length) + ")";
        case TypeId::text: return "TEXT";
        case TypeId::blob: return "BLOB";
        case TypeId::date: return "DATE";
        case TypeId::timestamp: return "TIMESTAMP";
    }
    return "UNKNOWN";
}

bool same_family(TypeId a, TypeId b) noexcept {
    return a == b || (is_numeric(a) && is_numeric(b)) || (is_string(a) && is_string(b)) ||
           (is_temporal(a) && is_temporal(b));
}

SqlResult<LogicalType> logical_type_from(const DataType& type) {
    const auto invalid = [](std::string message) { return SqlError{SqlErrc::invalid_type, std::move(message), {}}; };
    switch (type.name) {
        case TypeName::integer: return LogicalType::of(TypeId::integer);
        case TypeName::smallint: return LogicalType::of(TypeId::smallint);
        case TypeName::bigint: return LogicalType::of(TypeId::bigint);
        case TypeName::real: return LogicalType::of(TypeId::real);
        case TypeName::double_precision: return LogicalType::of(TypeId::double_);
        case TypeName::boolean: return LogicalType::of(TypeId::boolean);
        case TypeName::text: return LogicalType::of(TypeId::text);
        case TypeName::blob: return LogicalType::of(TypeId::blob);
        case TypeName::date: return LogicalType::of(TypeId::date);
        case TypeName::timestamp: return LogicalType::of(TypeId::timestamp);
        case TypeName::decimal: {
            const std::uint32_t precision = type.length.value_or(kMaxDecimalPrecision);
            const std::uint32_t scale = type.scale.value_or(0);
            if (precision == 0 || precision > kMaxDecimalPrecision) {
                return invalid("DECIMAL precision must be between 1 and " + std::to_string(kMaxDecimalPrecision));
            }
            if (scale > precision) {
                return invalid("DECIMAL scale must not exceed its precision");
            }
            return LogicalType::decimal(precision, scale);
        }
        case TypeName::char_:
        case TypeName::varchar: {
            const bool is_char = type.name == TypeName::char_;
            const std::uint32_t length = type.length.value_or(is_char ? 1U : 0U);
            if (length > kMaxStringLength) {
                return invalid(std::string(is_char ? "CHAR" : "VARCHAR") + " length must not exceed " +
                               std::to_string(kMaxStringLength));
            }
            return is_char ? LogicalType::char_(length) : LogicalType::varchar(length);
        }
    }
    return invalid("unknown type");
}

std::optional<LogicalType> common_type(const LogicalType& a, const LogicalType& b) {
    if (a.id == TypeId::unknown || a.id == TypeId::null_) {
        return b;
    }
    if (b.id == TypeId::unknown || b.id == TypeId::null_) {
        return a;
    }
    if (a == b) {
        return a;
    }
    if (is_numeric(a.id) && is_numeric(b.id)) {
        if (a.id == TypeId::double_ || b.id == TypeId::double_) {
            return LogicalType::of(TypeId::double_);
        }
        if (a.id == TypeId::real || b.id == TypeId::real) {
            const TypeId other = a.id == TypeId::real ? b.id : a.id;
            return LogicalType::of(other == TypeId::real || other == TypeId::smallint ? TypeId::real : TypeId::double_);
        }
        if (a.id == TypeId::decimal || b.id == TypeId::decimal) {
            const auto int_digits = [](const LogicalType& t) {
                return t.id == TypeId::decimal ? t.length - t.scale : integer_digits(t.id);
            };
            const auto scale_of = [](const LogicalType& t) { return t.id == TypeId::decimal ? t.scale : 0U; };
            const std::uint32_t scale = std::max(scale_of(a), scale_of(b));
            const std::uint32_t whole = std::max(int_digits(a), int_digits(b));
            return LogicalType::decimal(std::min(kMaxDecimalPrecision, whole + scale), scale);
        }
        return numeric_rank(a.id) >= numeric_rank(b.id) ? a : b;
    }
    if (is_string(a.id) && is_string(b.id)) {
        return LogicalType::of(TypeId::text);
    }
    if (is_temporal(a.id) && is_temporal(b.id)) {
        return LogicalType::of(TypeId::timestamp);
    }
    return std::nullopt;
}

bool can_cast(const LogicalType& from, const LogicalType& to, CastMode mode) noexcept {
    if (from.id == TypeId::unknown || from.id == TypeId::null_ || from == to) {
        return true;
    }
    if (to.id == TypeId::unknown || to.id == TypeId::null_) {
        return false;
    }
    const bool assignment = mode != CastMode::implicit;
    const bool explicit_cast = mode == CastMode::explicit_;
    if (is_numeric(from.id) && is_numeric(to.id)) {
        return assignment || numeric_rank(to.id) >= numeric_rank(from.id);
    }
    if (is_string(from.id) && is_string(to.id)) {
        return true;
    }
    if (from.id == TypeId::date && to.id == TypeId::timestamp) {
        return true;
    }
    if (from.id == TypeId::timestamp && to.id == TypeId::date) {
        return assignment;
    }
    if (from.id == to.id) {
        return true;
    }
    if (!explicit_cast) {
        return false;
    }
    if (is_string(to.id)) {
        return from.id != TypeId::blob;
    }
    if (is_string(from.id)) {
        return to.id != TypeId::blob;
    }
    return (from.id == TypeId::boolean && is_integer(to.id)) || (is_integer(from.id) && to.id == TypeId::boolean);
}

SqlResult<Value> cast_value(const Value& value, const LogicalType& from, const LogicalType& to, CastMode mode) {
    if (is_null(value)) {
        return Value{NullValue{}};
    }
    if (!can_cast(from, to, mode)) {
        return SqlError{SqlErrc::type_mismatch, "cannot convert " + to_string(from) + " to " + to_string(to), {}};
    }
    switch (to.id) {
        case TypeId::boolean: return to_boolean(value, to);
        case TypeId::smallint:
        case TypeId::integer:
        case TypeId::bigint: return to_integer(value, to);
        case TypeId::decimal: return to_decimal(value, to);
        case TypeId::real:
        case TypeId::double_: return to_floating(value, to);
        case TypeId::char_:
        case TypeId::varchar:
        case TypeId::text: return to_text(value, to, mode);
        case TypeId::blob:
            if (std::holds_alternative<std::vector<std::uint8_t>>(value)) {
                return value;
            }
            break;
        case TypeId::date: return to_date(value, to);
        case TypeId::timestamp: return to_timestamp(value, to);
        case TypeId::unknown:
        case TypeId::null_: break;
    }
    return SqlError{SqlErrc::type_mismatch, "cannot convert " + to_string(from) + " to " + to_string(to), {}};
}

namespace {

template <typename T>
int three_way(const T& a, const T& b) {
    return a < b ? -1 : (b < a ? 1 : 0);
}

}  // namespace

std::optional<double> numeric_position(const Value& value) noexcept {
    if (const auto* i = std::get_if<std::int64_t>(&value)) {
        return static_cast<double>(*i);
    }
    if (const auto* f = std::get_if<double>(&value)) {
        return *f;
    }
    if (const auto* d = std::get_if<Decimal>(&value)) {
        return static_cast<double>(d->unscaled) / static_cast<double>(kPow10[std::min<std::uint32_t>(d->scale, 18)]);
    }
    if (const auto* b = std::get_if<bool>(&value)) {
        return *b ? 1.0 : 0.0;
    }
    if (const auto* date = std::get_if<Date>(&value)) {
        return static_cast<double>(date->days);
    }
    if (const auto* ts = std::get_if<Timestamp>(&value)) {
        return static_cast<double>(ts->micros) / static_cast<double>(kMicrosPerDay);
    }
    return std::nullopt;
}

std::optional<int> compare_values(const Value& a, const Value& b) {
    if (is_null(a) || is_null(b)) {
        return std::nullopt;
    }
    const auto exact = [](const Value& v) -> std::optional<Decimal> {
        if (const auto* i = std::get_if<std::int64_t>(&v)) {
            return Decimal{*i, 0};
        }
        if (const auto* d = std::get_if<Decimal>(&v)) {
            return *d;
        }
        return std::nullopt;
    };
    const auto da = exact(a);
    const auto db = exact(b);
    if (da && db) {
        const std::uint32_t scale = std::max(da->scale, db->scale);
        const auto ua = rescale(da->unscaled, da->scale, scale);
        const auto ub = rescale(db->unscaled, db->scale, scale);
        if (ua && ub) {
            return three_way(*ua, *ub);
        }
    }
    const bool a_number = da || std::holds_alternative<double>(a);
    const bool b_number = db || std::holds_alternative<double>(b);
    if (a_number && b_number) {
        return three_way(*numeric_position(a), *numeric_position(b));
    }
    const bool a_time = std::holds_alternative<Date>(a) || std::holds_alternative<Timestamp>(a);
    const bool b_time = std::holds_alternative<Date>(b) || std::holds_alternative<Timestamp>(b);
    if (a_time && b_time) {
        const auto micros = [](const Value& v) {
            if (const auto* date = std::get_if<Date>(&v)) {
                return static_cast<std::int64_t>(date->days) * kMicrosPerDay;
            }
            return std::get<Timestamp>(v).micros;
        };
        return three_way(micros(a), micros(b));
    }
    if (a.index() != b.index()) {
        return std::nullopt;
    }
    if (const auto* s = std::get_if<std::string>(&a)) {
        return three_way(*s, std::get<std::string>(b));
    }
    if (const auto* bytes = std::get_if<std::vector<std::uint8_t>>(&a)) {
        return three_way(*bytes, std::get<std::vector<std::uint8_t>>(b));
    }
    if (const auto* flag = std::get_if<bool>(&a)) {
        return three_way(*flag, std::get<bool>(b));
    }
    return std::nullopt;
}

std::size_t utf8_length(std::string_view text) noexcept {
    std::size_t count = 0;
    for (const char c : text) {
        if ((static_cast<unsigned char>(c) & 0xC0U) != 0x80U) {
            ++count;
        }
    }
    return count;
}

std::optional<Date> parse_date(std::string_view text) noexcept {
    if (text.size() != 10 || text[4] != '-' || text[7] != '-') {
        return std::nullopt;
    }
    const auto year = digits(text, 0, 4);
    const auto month = digits(text, 5, 2);
    const auto day = digits(text, 8, 2);
    if (!year || !month || !day || *year < 1 || *month < 1 || *month > 12 || *day < 1 ||
        *day > days_in_month(*year, *month)) {
        return std::nullopt;
    }
    return Date{static_cast<std::int32_t>(days_from_civil(*year, *month, *day))};
}

std::optional<Timestamp> parse_timestamp(std::string_view text) noexcept {
    const auto date = parse_date(text.substr(0, std::min<std::size_t>(10, text.size())));
    if (!date) {
        return std::nullopt;
    }
    std::int64_t micros = static_cast<std::int64_t>(date->days) * kMicrosPerDay;
    if (text.size() == 10) {
        return Timestamp{micros};
    }
    if (text[10] != ' ' && text[10] != 'T') {
        return std::nullopt;
    }
    const auto hour = digits(text, 11, 2);
    const auto minute = digits(text, 14, 2);
    if (text.size() < 16 || text[13] != ':' || !hour || !minute || *hour > 23 || *minute > 59) {
        return std::nullopt;
    }
    std::int64_t second = 0;
    std::int64_t fraction = 0;
    std::size_t at = 16;
    if (at < text.size()) {
        const auto parsed_second = digits(text, at + 1, 2);
        if (text[at] != ':' || !parsed_second || *parsed_second > 59) {
            return std::nullopt;
        }
        second = *parsed_second;
        at += 3;
        if (at < text.size()) {
            if (text[at] != '.' || at + 1 == text.size() || text.size() - at - 1 > 6) {
                return std::nullopt;
            }
            const std::size_t count = text.size() - at - 1;
            const auto parsed_fraction = digits(text, at + 1, count);
            if (!parsed_fraction) {
                return std::nullopt;
            }
            fraction = *parsed_fraction * kPow10[6 - count];
        }
    }
    micros += ((*hour * 60 + *minute) * 60 + second) * kMicrosPerSecond + fraction;
    return Timestamp{micros};
}

std::string format_date(Date date) {
    const Civil civil = civil_from_days(date.days);
    std::string out;
    append_padded(out, civil.year, 4);
    out += '-';
    append_padded(out, civil.month, 2);
    out += '-';
    append_padded(out, civil.day, 2);
    return out;
}

std::string format_timestamp(Timestamp timestamp) {
    std::int64_t days = timestamp.micros / kMicrosPerDay;
    std::int64_t rest = timestamp.micros % kMicrosPerDay;
    if (rest < 0) {
        rest += kMicrosPerDay;
        --days;
    }
    std::string out = format_date(Date{static_cast<std::int32_t>(days)});
    const std::int64_t seconds = rest / kMicrosPerSecond;
    const std::int64_t fraction = rest % kMicrosPerSecond;
    out += ' ';
    append_padded(out, seconds / 3600, 2);
    out += ':';
    append_padded(out, seconds / 60 % 60, 2);
    out += ':';
    append_padded(out, seconds % 60, 2);
    if (fraction != 0) {
        out += '.';
        append_padded(out, fraction, 6);
    }
    return out;
}

std::string format_decimal(Decimal value) {
    const bool negative = value.unscaled < 0;
    // Work on the magnitude as unsigned so INT64_MIN is representable.
    std::uint64_t magnitude = negative ? 0U - static_cast<std::uint64_t>(value.unscaled)
                                       : static_cast<std::uint64_t>(value.unscaled);
    std::string digits_text = std::to_string(magnitude);
    if (value.scale > 0) {
        if (digits_text.size() <= value.scale) {
            digits_text.insert(0, value.scale - digits_text.size() + 1, '0');
        }
        digits_text.insert(digits_text.size() - value.scale, 1, '.');
    }
    return negative ? "-" + digits_text : digits_text;
}

std::string format_value(const Value& value) {
    return std::visit(
        [](const auto& v) -> std::string {
            using V = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<V, NullValue>) {
                return "NULL";
            } else if constexpr (std::is_same_v<V, bool>) {
                return v ? "TRUE" : "FALSE";
            } else if constexpr (std::is_same_v<V, std::int64_t>) {
                return std::to_string(v);
            } else if constexpr (std::is_same_v<V, double>) {
                return format_double(v);
            } else if constexpr (std::is_same_v<V, Decimal>) {
                return format_decimal(v);
            } else if constexpr (std::is_same_v<V, std::string>) {
                std::string out = "'";
                for (const char c : v) {
                    out += c;
                    if (c == '\'') {
                        out += '\'';
                    }
                }
                return out + "'";
            } else if constexpr (std::is_same_v<V, std::vector<std::uint8_t>>) {
                constexpr std::string_view hex = "0123456789ABCDEF";
                std::string out = "X'";
                for (const std::uint8_t byte : v) {
                    out += hex[byte >> 4];
                    out += hex[byte & 0x0FU];
                }
                return out + "'";
            } else if constexpr (std::is_same_v<V, Date>) {
                return "DATE '" + format_date(v) + "'";
            } else {
                static_assert(std::is_same_v<V, Timestamp>);
                return "TIMESTAMP '" + format_timestamp(v) + "'";
            }
        },
        value);
}

}  // namespace blackbox::storage::sql
