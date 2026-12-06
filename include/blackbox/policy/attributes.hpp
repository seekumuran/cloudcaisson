#pragma once

// Attribute vocabulary of bb-policy: sensitivity levels, exact money amounts and the typed
// attribute values that subjects, resources and policy conditions are made of.

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace blackbox::policy {

/// Data classification, ordered: a subject may touch a resource only if its clearance is at
/// least the resource's sensitivity.
enum class Sensitivity : std::uint8_t { public_ = 0, internal = 1, confidential = 2, restricted = 3 };

[[nodiscard]] std::string_view to_string(Sensitivity level) noexcept;
/// "public", "internal", "confidential", "restricted".
[[nodiscard]] std::optional<Sensitivity> parse_sensitivity(std::string_view text) noexcept;

/// An exact decimal: unscaled * 10^-scale. Financial thresholds are compared exactly, never
/// through floating point.
struct Amount {
    std::int64_t unscaled{0};
    std::uint32_t scale{0};

    /// "1234", "-12.50", "0.005". At most 18 fractional digits; the unscaled value must fit
    /// in 64 bits. No exponent, no grouping, no leading '+'.
    [[nodiscard]] static std::optional<Amount> parse(std::string_view text) noexcept;
    [[nodiscard]] std::string to_string() const;
    /// The absolute value; nullopt only for the one value without one (INT64_MIN unscaled).
    [[nodiscard]] std::optional<Amount> magnitude() const noexcept;

    /// Exact numeric comparison across scales (1.50 == 1.5).
    friend int compare(const Amount& a, const Amount& b) noexcept;
    friend bool operator==(const Amount& a, const Amount& b) noexcept { return compare(a, b) == 0; }
    friend bool operator<(const Amount& a, const Amount& b) noexcept { return compare(a, b) < 0; }
    friend bool operator<=(const Amount& a, const Amount& b) noexcept { return compare(a, b) <= 0; }
    friend bool operator>(const Amount& a, const Amount& b) noexcept { return compare(a, b) > 0; }
    friend bool operator>=(const Amount& a, const Amount& b) noexcept { return compare(a, b) >= 0; }
};

/// ISO 4217 style currency code: exactly three ASCII upper-case letters.
[[nodiscard]] bool is_currency_code(std::string_view code) noexcept;

using StringList = std::vector<std::string>;

/// A typed attribute value. monostate is "absent / null".
using AttrValue = std::variant<std::monostate, bool, std::int64_t, Amount, std::string, StringList>;

[[nodiscard]] std::string describe(const AttrValue& value);

/// A set of named attributes (custom subject or resource attributes).
class Attributes {
public:
    void set(std::string name, AttrValue value) { values_[std::move(name)] = std::move(value); }
    /// The value, or nullptr when absent.
    [[nodiscard]] const AttrValue* find(std::string_view name) const noexcept;
    [[nodiscard]] const std::map<std::string, AttrValue, std::less<>>& values() const noexcept { return values_; }
    [[nodiscard]] bool empty() const noexcept { return values_.empty(); }

    friend bool operator==(const Attributes&, const Attributes&) = default;

private:
    std::map<std::string, AttrValue, std::less<>> values_;
};

}  // namespace blackbox::policy
