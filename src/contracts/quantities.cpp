#include "blackbox/contracts/quantities.hpp"

#include "text.hpp"

#include <array>
#include <cstdint>
#include <limits>
#include <numeric>
#include <span>
#include <string>
#include <vector>

namespace blackbox::contracts {

namespace {

struct UnitScale {
    std::string_view name;
    std::uint64_t multiplier;
};

constexpr std::array<UnitScale, 11> kByteUnits{{
    {"B", 1},
    {"KB", 1'000},
    {"MB", 1'000'000},
    {"GB", 1'000'000'000},
    {"TB", 1'000'000'000'000},
    {"PB", 1'000'000'000'000'000},
    {"KiB", std::uint64_t{1} << 10u},
    {"MiB", std::uint64_t{1} << 20u},
    {"GiB", std::uint64_t{1} << 30u},
    {"TiB", std::uint64_t{1} << 40u},
    {"PiB", std::uint64_t{1} << 50u},
}};

// Ordered from largest to smallest: parse_duration requires units in this order.
constexpr std::array<UnitScale, 5> kDurationUnits{{
    {"d", 86'400'000},
    {"h", 3'600'000},
    {"m", 60'000},
    {"s", 1'000},
    {"ms", 1},
}};

constexpr bool is_digit(char c) noexcept { return c >= '0' && c <= '9'; }
constexpr bool is_alpha(char c) noexcept { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }

bool checked_mul(std::uint64_t a, std::uint64_t b, std::uint64_t& out) noexcept {
    if (a != 0 && b > std::numeric_limits<std::uint64_t>::max() / a) {
        return false;
    }
    out = a * b;
    return true;
}

bool checked_add(std::uint64_t a, std::uint64_t b, std::uint64_t& out) noexcept {
    if (b > std::numeric_limits<std::uint64_t>::max() - a) {
        return false;
    }
    out = a + b;
    return true;
}

// Reads decimal digits at `pos`. Returns false on overflow.
bool read_digits(std::string_view text, std::size_t& pos, std::uint64_t& value, std::size_t& count) noexcept {
    value = 0;
    count = 0;
    while (pos < text.size() && is_digit(text[pos])) {
        const auto digit = static_cast<std::uint64_t>(text[pos] - '0');
        if (!checked_mul(value, 10, value) || !checked_add(value, digit, value)) {
            return false;
        }
        ++pos;
        ++count;
    }
    return true;
}

std::uint64_t power_of_ten(std::size_t exponent) noexcept {
    std::uint64_t result = 1;
    for (std::size_t i = 0; i < exponent; ++i) {
        result *= 10;
    }
    return result;
}

std::string in_quotes(std::string_view text) {
    return "'" + std::string(text) + "'";
}

const UnitScale* find_unit(std::span<const UnitScale> units, std::string_view name) noexcept {
    for (const UnitScale& unit : units) {
        if (unit.name == name) {
            return &unit;
        }
    }
    return nullptr;
}

std::string unknown_unit(std::string_view kind, std::string_view unit, std::span<const UnitScale> units) {
    std::vector<std::string_view> names;
    std::string list;
    for (const UnitScale& candidate : units) {
        names.push_back(candidate.name);
        if (!list.empty()) {
            list += ", ";
        }
        list += candidate.name;
    }
    std::string message = "unknown " + std::string(kind) + " unit " + in_quotes(unit);
    if (const auto suggestion = detail::closest_match(unit, names)) {
        message += " (did you mean " + in_quotes(*suggestion) + "?)";
    }
    message += "; valid units: " + list;
    return message;
}

}  // namespace

Parsed<std::uint64_t> parse_byte_size(std::string_view text) {
    using Result = Parsed<std::uint64_t>;
    if (text.empty()) {
        return Result::failure("byte size is empty");
    }
    if (text.front() == '-') {
        return Result::failure("byte size " + in_quotes(text) + " cannot be negative");
    }
    std::size_t pos = 0;
    std::uint64_t whole = 0;
    std::size_t whole_digits = 0;
    if (!read_digits(text, pos, whole, whole_digits)) {
        return Result::failure("byte size " + in_quotes(text) + " is too large");
    }
    if (whole_digits == 0) {
        return Result::failure("byte size " + in_quotes(text) + " must start with a number (e.g. '512MiB')");
    }
    std::uint64_t fraction = 0;
    std::size_t fraction_digits = 0;
    if (pos < text.size() && text[pos] == '.') {
        ++pos;
        if (!read_digits(text, pos, fraction, fraction_digits) || fraction_digits > 9) {
            return Result::failure("byte size " + in_quotes(text) + " has too many decimal places (at most 9)");
        }
        if (fraction_digits == 0) {
            return Result::failure("expected digits after '.' in byte size " + in_quotes(text));
        }
    }
    const std::string_view unit_name = text.substr(pos);
    if (!unit_name.empty() && (unit_name.front() == ' ' || unit_name.front() == '\t')) {
        return Result::failure("unexpected whitespace in byte size " + in_quotes(text) +
                               "; write it without spaces, e.g. '16GiB'");
    }
    std::uint64_t multiplier = 1;
    if (!unit_name.empty()) {
        const UnitScale* unit = find_unit(kByteUnits, unit_name);
        if (unit == nullptr) {
            return Result::failure(unknown_unit("byte", unit_name, kByteUnits));
        }
        multiplier = unit->multiplier;
    }

    std::uint64_t total = 0;
    if (!checked_mul(whole, multiplier, total)) {
        return Result::failure("byte size " + in_quotes(text) + " is too large (maximum is 2^64-1 bytes)");
    }
    if (fraction_digits > 0) {
        // fraction / 10^d * multiplier, computed exactly without overflow via the gcd.
        const std::uint64_t scale = power_of_ten(fraction_digits);
        const std::uint64_t common = std::gcd(multiplier, scale);
        const std::uint64_t denominator = scale / common;
        if (fraction % denominator != 0) {
            return Result::failure("byte size " + in_quotes(text) + " is not a whole number of bytes");
        }
        const std::uint64_t extra = (fraction / denominator) * (multiplier / common);
        if (!checked_add(total, extra, total)) {
            return Result::failure("byte size " + in_quotes(text) + " is too large (maximum is 2^64-1 bytes)");
        }
    }
    return Result::success(total);
}

Parsed<std::chrono::milliseconds> parse_duration(std::string_view text) {
    using Result = Parsed<std::chrono::milliseconds>;
    if (text.empty()) {
        return Result::failure("duration is empty");
    }
    if (text.front() == '-') {
        return Result::failure("duration " + in_quotes(text) + " cannot be negative");
    }
    std::size_t pos = 0;
    std::size_t next_rank = 0;
    std::uint64_t total = 0;
    while (pos < text.size()) {
        const std::size_t number_start = pos;
        std::uint64_t value = 0;
        std::size_t digits = 0;
        if (!read_digits(text, pos, value, digits)) {
            return Result::failure("duration " + in_quotes(text) + " is too large");
        }
        if (digits == 0) {
            return Result::failure("expected a number at " + detail::describe_char(text, pos) + " in duration " +
                                   in_quotes(text) + " (e.g. '30s' or '1h30m')");
        }
        if (pos < text.size() && text[pos] == '.') {
            return Result::failure("fractional durations are not supported in " + in_quotes(text) +
                                   "; use a smaller unit (e.g. '1500ms' instead of '1.5s')");
        }
        const std::size_t unit_start = pos;
        while (pos < text.size() && is_alpha(text[pos])) {
            ++pos;
        }
        const std::string_view unit_name = text.substr(unit_start, pos - unit_start);
        if (unit_name.empty()) {
            if (pos < text.size()) {
                return Result::failure("unexpected " + detail::describe_char(text, pos) + " in duration " +
                                       in_quotes(text));
            }
            return Result::failure("missing unit after " + in_quotes(text.substr(number_start)) + " in duration " +
                                   in_quotes(text) + "; valid units: d, h, m, s, ms");
        }
        std::size_t rank = kDurationUnits.size();
        for (std::size_t i = 0; i < kDurationUnits.size(); ++i) {
            if (kDurationUnits[i].name == unit_name) {
                rank = i;
                break;
            }
        }
        if (rank == kDurationUnits.size()) {
            return Result::failure(unknown_unit("duration", unit_name, kDurationUnits));
        }
        if (rank < next_rank) {
            return Result::failure("duration units must each appear once, from largest to smallest (e.g. '1h30m'), in " +
                                   in_quotes(text));
        }
        next_rank = rank + 1;
        std::uint64_t amount = 0;
        if (!checked_mul(value, kDurationUnits[rank].multiplier, amount) || !checked_add(total, amount, total)) {
            return Result::failure("duration " + in_quotes(text) + " is too large");
        }
    }
    if (total > static_cast<std::uint64_t>(std::numeric_limits<std::chrono::milliseconds::rep>::max())) {
        return Result::failure("duration " + in_quotes(text) + " is too large");
    }
    return Result::success(std::chrono::milliseconds{static_cast<std::chrono::milliseconds::rep>(total)});
}

Parsed<std::uint32_t> parse_millicores(std::string_view text) {
    using Result = Parsed<std::uint32_t>;
    const std::string invalid = "invalid CPU quantity " + in_quotes(text) +
                                "; use cores (e.g. '2' or '0.5') or millicores (e.g. '500m')";
    if (text.empty()) {
        return Result::failure("CPU quantity is empty");
    }
    constexpr std::uint64_t kMax = std::numeric_limits<std::uint32_t>::max();
    std::size_t pos = 0;
    std::uint64_t whole = 0;
    std::size_t whole_digits = 0;
    if (!read_digits(text, pos, whole, whole_digits)) {
        return Result::failure("CPU quantity " + in_quotes(text) + " is too large");
    }
    if (whole_digits == 0) {
        return Result::failure(invalid);
    }
    if (pos + 1 == text.size() && text[pos] == 'm') {
        if (whole > kMax) {
            return Result::failure("CPU quantity " + in_quotes(text) + " is too large");
        }
        return Result::success(static_cast<std::uint32_t>(whole));
    }
    std::uint64_t fraction = 0;
    std::size_t fraction_digits = 0;
    if (pos < text.size() && text[pos] == '.') {
        ++pos;
        if (!read_digits(text, pos, fraction, fraction_digits) || fraction_digits == 0) {
            return Result::failure(invalid);
        }
        if (fraction_digits > 3) {
            return Result::failure("CPU quantity " + in_quotes(text) +
                                   " is more precise than one millicore (at most 3 decimal places)");
        }
    }
    if (pos != text.size()) {
        return Result::failure(invalid);
    }
    std::uint64_t millicores = 0;
    if (!checked_mul(whole, 1000, millicores) ||
        !checked_add(millicores, fraction * power_of_ten(3 - fraction_digits), millicores) || millicores > kMax) {
        return Result::failure("CPU quantity " + in_quotes(text) + " is too large");
    }
    return Result::success(static_cast<std::uint32_t>(millicores));
}

std::string format_byte_size(std::uint64_t bytes) {
    if (bytes == 0) {
        return "0B";
    }
    // Binary units from largest to smallest; the first that divides exactly wins.
    for (auto unit = kByteUnits.rbegin(); unit != kByteUnits.rend() && unit->name.size() == 3; ++unit) {
        if (bytes % unit->multiplier == 0) {
            return std::to_string(bytes / unit->multiplier) + std::string(unit->name);
        }
    }
    return std::to_string(bytes) + "B";
}

std::string format_duration(std::chrono::milliseconds value) {
    const auto count = value.count();
    if (count == 0) {
        return "0s";
    }
    std::string out;
    std::uint64_t remaining = 0;
    if (count < 0) {
        out += '-';
        remaining = std::uint64_t{0} - static_cast<std::uint64_t>(count);
    } else {
        remaining = static_cast<std::uint64_t>(count);
    }
    for (const UnitScale& unit : kDurationUnits) {
        const std::uint64_t quantity = remaining / unit.multiplier;
        if (quantity != 0) {
            out += std::to_string(quantity);
            out += unit.name;
            remaining %= unit.multiplier;
        }
    }
    return out;
}

}  // namespace blackbox::contracts
