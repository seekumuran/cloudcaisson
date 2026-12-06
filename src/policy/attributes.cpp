#include "blackbox/policy/attributes.hpp"

#include <cstdlib>
#include <limits>

namespace blackbox::policy {

std::string_view to_string(Sensitivity level) noexcept {
    switch (level) {
        case Sensitivity::public_: return "public";
        case Sensitivity::internal: return "internal";
        case Sensitivity::confidential: return "confidential";
        case Sensitivity::restricted: return "restricted";
    }
    return "unknown";
}

std::optional<Sensitivity> parse_sensitivity(std::string_view text) noexcept {
    if (text == "public") {
        return Sensitivity::public_;
    }
    if (text == "internal") {
        return Sensitivity::internal;
    }
    if (text == "confidential") {
        return Sensitivity::confidential;
    }
    if (text == "restricted") {
        return Sensitivity::restricted;
    }
    return std::nullopt;
}

namespace {

constexpr std::uint32_t kMaxScale = 18;

/// value * 10^power, or nullopt on overflow.
std::optional<std::int64_t> scale_up(std::int64_t value, std::uint32_t power) noexcept {
    constexpr std::int64_t kMax = std::numeric_limits<std::int64_t>::max();
    constexpr std::int64_t kMin = std::numeric_limits<std::int64_t>::min();
    for (std::uint32_t i = 0; i < power; ++i) {
        if (value > kMax / 10 || value < kMin / 10) {
            return std::nullopt;
        }
        value *= 10;
    }
    return value;
}

}  // namespace

std::optional<Amount> Amount::parse(std::string_view text) noexcept {
    std::size_t i = 0;
    const bool negative = !text.empty() && text[0] == '-';
    if (negative) {
        ++i;
    }
    // Accumulate as a negative number so INT64_MIN is representable.
    constexpr std::int64_t kMin = std::numeric_limits<std::int64_t>::min();
    std::int64_t accumulated = 0;
    std::size_t integer_digits = 0;
    std::uint32_t scale = 0;
    bool seen_point = false;
    for (; i < text.size(); ++i) {
        const char c = text[i];
        if (c == '.') {
            if (seen_point || integer_digits == 0) {
                return std::nullopt;
            }
            seen_point = true;
            continue;
        }
        if (c < '0' || c > '9') {
            return std::nullopt;
        }
        const int digit = c - '0';
        if (accumulated < kMin / 10 || accumulated * 10 < kMin + digit) {
            return std::nullopt;
        }
        accumulated = accumulated * 10 - digit;
        if (seen_point) {
            if (++scale > kMaxScale) {
                return std::nullopt;
            }
        } else {
            ++integer_digits;
        }
    }
    if (integer_digits == 0 || (seen_point && scale == 0)) {
        return std::nullopt;
    }
    if (!negative) {
        if (accumulated == kMin) {
            return std::nullopt;
        }
        accumulated = -accumulated;
    }
    return Amount{accumulated, scale};
}

std::string Amount::to_string() const {
    const bool negative = unscaled < 0;
    // Magnitude as unsigned so INT64_MIN prints correctly.
    std::uint64_t magnitude_value = negative ? (~static_cast<std::uint64_t>(unscaled) + 1u)
                                             : static_cast<std::uint64_t>(unscaled);
    std::string digits = std::to_string(magnitude_value);
    if (scale > 0) {
        if (digits.size() <= scale) {
            digits.insert(0, scale - digits.size() + 1, '0');
        }
        digits.insert(digits.size() - scale, 1, '.');
    }
    return negative ? "-" + digits : digits;
}

std::optional<Amount> Amount::magnitude() const noexcept {
    if (unscaled == std::numeric_limits<std::int64_t>::min()) {
        return std::nullopt;
    }
    return Amount{unscaled < 0 ? -unscaled : unscaled, scale};
}

int compare(const Amount& a, const Amount& b) noexcept {
    const auto sign = [](std::int64_t v) { return v < 0 ? -1 : (v > 0 ? 1 : 0); };
    std::int64_t left = a.unscaled;
    std::int64_t right = b.unscaled;
    if (a.scale < b.scale) {
        const auto scaled = scale_up(a.unscaled, b.scale - a.scale);
        if (!scaled) {
            // |a| scaled exceeds every int64, so it exceeds |b| too: a's sign decides.
            return sign(a.unscaled);
        }
        left = *scaled;
    } else if (b.scale < a.scale) {
        const auto scaled = scale_up(b.unscaled, a.scale - b.scale);
        if (!scaled) {
            return -sign(b.unscaled);
        }
        right = *scaled;
    }
    return left < right ? -1 : (left > right ? 1 : 0);
}

bool is_currency_code(std::string_view code) noexcept {
    if (code.size() != 3) {
        return false;
    }
    for (const char c : code) {
        if (c < 'A' || c > 'Z') {
            return false;
        }
    }
    return true;
}

std::string describe(const AttrValue& value) {
    struct Visitor {
        std::string operator()(std::monostate) const { return "null"; }
        std::string operator()(bool v) const { return v ? "true" : "false"; }
        std::string operator()(std::int64_t v) const { return std::to_string(v); }
        std::string operator()(const Amount& v) const { return v.to_string(); }
        std::string operator()(const std::string& v) const { return "'" + v + "'"; }
        std::string operator()(const StringList& v) const {
            std::string out = "[";
            for (std::size_t i = 0; i < v.size(); ++i) {
                out += (i == 0 ? "'" : ", '") + v[i] + "'";
            }
            return out + "]";
        }
    };
    return std::visit(Visitor{}, value);
}

const AttrValue* Attributes::find(std::string_view name) const noexcept {
    const auto it = values_.find(name);
    return it == values_.end() ? nullptr : &it->second;
}

}  // namespace blackbox::policy
