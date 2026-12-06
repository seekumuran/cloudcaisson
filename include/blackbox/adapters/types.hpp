#pragma once

// bb-adapters value types: the strongly typed vocabulary of the Canonical Data Model (CDM).
//
// Every value that crosses an adapter boundary is parsed into one of these types or rejected
// with an Issue. Vendor representations (SAP "/Date(ms)/", Salesforce "+0000" offsets, FBDI
// "YYYY/MM/DD", JSON floating-point amounts, SAP unit "ST") never reach the model:
//   - Decimal is exact (int64 units + scale); amounts are never binary floating point.
//   - Money is an integer count of the currency's ISO 4217 minor units; an amount that is not
//     exact at that precision (0.005 USD, 1.5 JPY) is rejected, never rounded.
//   - CountryCode / CurrencyCode accept only assigned ISO codes.
//   - Date is a proleptic Gregorian civil date; Timestamp is UTC milliseconds and must be
//     parsed from text that states its offset (local times are ambiguous and refused).
//   - Ids are tagged types, so a customer id cannot be passed where an order id is expected.

#include <array>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

namespace blackbox::adapters {

enum class AdapterErrc {
    invalid_argument = 1,
    identity_conflict,  ///< The external key or canonical id is already linked elsewhere.
    corrupt_event,      ///< An encoded event or identity snapshot fails its checks.
    unsupported,        ///< No adapter for this system / format / entity combination.
};

[[nodiscard]] const std::error_category& adapter_category() noexcept;
[[nodiscard]] std::error_code make_error_code(AdapterErrc code) noexcept;

// --- Diagnostics --------------------------------------------------------------------------

enum class Severity : std::uint8_t { warning, error };

/// One finding about a payload. `path` locates it in the vendor document: a JSON Pointer
/// ("/d/to_Item/results/0/Material"), an element path ("/ORDERS05/IDOC/E1EDP01[0]/MENGE") or a
/// CSV position ("invoices.csv:3:5").
struct Issue {
    Severity severity{Severity::error};
    std::string code;
    std::string path;
    std::string message;

    bool operator==(const Issue&) const = default;
};
using Issues = std::vector<Issue>;

[[nodiscard]] bool has_errors(const Issues& issues) noexcept;
void add_error(Issues& issues, std::string code, std::string path, std::string message);
void add_warning(Issues& issues, std::string code, std::string path, std::string message);
[[nodiscard]] std::string to_string(const Issue& issue);

/// A translation result: a value only when there are no errors (warnings may accompany it).
template <typename T>
struct Translated {
    std::optional<T> value;
    Issues issues;

    [[nodiscard]] bool ok() const noexcept { return value.has_value() && !has_errors(issues); }
};

// --- Decimal ------------------------------------------------------------------------------

/// An exact decimal: units / 10^scale, |units| < 2^63, scale <= 18. Equality and ordering
/// are by value (1.50 == 1.5); to_string() keeps the scale.
class Decimal {
public:
    static constexpr std::uint8_t kMaxScale = 18;

    constexpr Decimal() noexcept = default;
    [[nodiscard]] static std::optional<Decimal> of(std::int64_t units, std::uint8_t scale) noexcept;
    [[nodiscard]] static Decimal from_integer(std::int64_t value) noexcept { return Decimal(value, 0); }
    /// "[+-]digits[.digits]" (no exponent, no separators).
    [[nodiscard]] static std::optional<Decimal> parse(std::string_view text) noexcept;
    /// The decimal with at most `max_scale` fraction digits that `value` represents (within
    /// floating-point noise); nullopt if it needs more digits or is out of range.
    [[nodiscard]] static std::optional<Decimal> from_double(double value, std::uint8_t max_scale) noexcept;

    [[nodiscard]] std::int64_t units() const noexcept { return units_; }
    [[nodiscard]] std::uint8_t scale() const noexcept { return scale_; }
    [[nodiscard]] bool is_zero() const noexcept { return units_ == 0; }
    [[nodiscard]] bool is_negative() const noexcept { return units_ < 0; }

    /// The same value at `scale` digits, if that is exact and in range.
    [[nodiscard]] std::optional<Decimal> rescaled(std::uint8_t scale) const noexcept;
    /// The same value without trailing fraction zeros.
    [[nodiscard]] Decimal normalized() const noexcept;
    [[nodiscard]] std::optional<Decimal> plus(const Decimal& other) const noexcept;
    [[nodiscard]] std::optional<Decimal> times(const Decimal& other) const noexcept;
    [[nodiscard]] Decimal negated() const noexcept { return Decimal(-units_, scale_); }

    [[nodiscard]] std::string to_string() const;
    [[nodiscard]] int compare(const Decimal& other) const noexcept;
    friend bool operator==(const Decimal& a, const Decimal& b) noexcept { return a.compare(b) == 0; }
    friend std::strong_ordering operator<=>(const Decimal& a, const Decimal& b) noexcept {
        return a.compare(b) <=> 0;
    }

private:
    constexpr Decimal(std::int64_t units, std::uint8_t scale) noexcept : units_(units), scale_(scale) {}
    std::int64_t units_{0};
    std::uint8_t scale_{0};
};

// --- Currency and money -------------------------------------------------------------------

class CurrencyCode {
public:
    /// "XXX" (ISO 4217: no currency). Entities holding it fail validation.
    CurrencyCode() noexcept = default;
    /// An ISO 4217 code from CloudCaisson's table of 40 traded currencies (upper case), with its
    /// minor units. Codes outside the table are rejected rather than guessed at.
    [[nodiscard]] static std::optional<CurrencyCode> parse(std::string_view code) noexcept;
    [[nodiscard]] std::string_view code() const noexcept { return {code_.data(), code_.size()}; }
    [[nodiscard]] std::uint8_t minor_units() const noexcept { return minor_; }
    [[nodiscard]] bool is_none() const noexcept { return code() == "XXX"; }
    bool operator==(const CurrencyCode&) const = default;

private:
    std::array<char, 3> code_{'X', 'X', 'X'};
    std::uint8_t minor_{0};
};

/// An amount as an integer count of the currency's minor units.
class Money {
public:
    Money() noexcept = default;
    /// Exact only: 12.345 USD is rejected (USD has 2 minor units).
    [[nodiscard]] static std::optional<Money> of(const Decimal& amount, CurrencyCode currency) noexcept;
    [[nodiscard]] static Money of_minor(std::int64_t minor, CurrencyCode currency) noexcept {
        Money m;
        m.minor_ = minor;
        m.currency_ = currency;
        return m;
    }
    [[nodiscard]] std::int64_t minor_units() const noexcept { return minor_; }
    [[nodiscard]] CurrencyCode currency() const noexcept { return currency_; }
    /// The amount at exactly the currency's minor-unit scale ("150.00").
    [[nodiscard]] Decimal amount() const noexcept;
    /// nullopt on a currency mismatch or overflow.
    [[nodiscard]] std::optional<Money> plus(const Money& other) const noexcept;
    [[nodiscard]] std::string to_string() const;
    bool operator==(const Money&) const = default;

private:
    std::int64_t minor_{0};
    CurrencyCode currency_{};
};

// --- Places, time, contact ----------------------------------------------------------------

class CountryCode {
public:
    /// "ZZ" (user-assigned: unknown). Entities holding it fail validation.
    CountryCode() noexcept = default;
    /// An officially assigned ISO 3166-1 alpha-2 code; lower case is accepted and upper-cased.
    [[nodiscard]] static std::optional<CountryCode> parse(std::string_view code) noexcept;
    [[nodiscard]] std::string_view code() const noexcept { return {code_.data(), code_.size()}; }
    [[nodiscard]] bool is_unknown() const noexcept { return code() == "ZZ"; }
    bool operator==(const CountryCode&) const = default;
    /// How many assigned codes the table holds (249).
    [[nodiscard]] static std::size_t assigned_count() noexcept;

private:
    std::array<char, 2> code_{'Z', 'Z'};
};

/// A proleptic Gregorian civil date.
class Date {
public:
    Date() noexcept = default;  ///< 1970-01-01
    [[nodiscard]] static std::optional<Date> make(int year, unsigned month, unsigned day) noexcept;
    /// "YYYY-MM-DD".
    [[nodiscard]] static std::optional<Date> parse_iso(std::string_view text) noexcept;
    /// "YYYYMMDD" (SAP DATS, IDoc).
    [[nodiscard]] static std::optional<Date> parse_compact(std::string_view text) noexcept;
    /// "YYYY<sep>MM<sep>DD" (FBDI uses '/').
    [[nodiscard]] static std::optional<Date> parse_separated(std::string_view text, char separator) noexcept;
    [[nodiscard]] static Date from_days(std::int64_t days_since_epoch) noexcept;

    [[nodiscard]] int year() const noexcept { return year_; }
    [[nodiscard]] unsigned month() const noexcept { return month_; }
    [[nodiscard]] unsigned day() const noexcept { return day_; }
    [[nodiscard]] std::int64_t days_since_epoch() const noexcept;
    [[nodiscard]] std::string iso() const;
    [[nodiscard]] std::string compact() const;
    [[nodiscard]] std::string separated(char separator) const;
    auto operator<=>(const Date&) const = default;

private:
    int year_{1970};
    unsigned month_{1};
    unsigned day_{1};
};

/// An instant: UTC milliseconds since the Unix epoch.
class Timestamp {
public:
    Timestamp() noexcept = default;
    [[nodiscard]] static Timestamp from_unix_ms(std::int64_t ms) noexcept {
        Timestamp t;
        t.ms_ = ms;
        return t;
    }
    /// "YYYY-MM-DDTHH:MM:SS[.fraction](Z|+HH:MM|-HH:MM|+HHMM|-HHMM)". A missing offset is
    /// refused. Fractions beyond milliseconds are truncated.
    [[nodiscard]] static std::optional<Timestamp> parse_iso8601(std::string_view text) noexcept;
    /// OData V2 "/Date(<ms>)/" or "/Date(<ms>+<minutes>)/" (the ms are UTC either way).
    [[nodiscard]] static std::optional<Timestamp> parse_odata_v2(std::string_view text) noexcept;

    [[nodiscard]] std::int64_t unix_ms() const noexcept { return ms_; }
    /// "YYYY-MM-DDTHH:MM:SS.mmmZ".
    [[nodiscard]] std::string iso() const;
    [[nodiscard]] Date utc_date() const noexcept;
    auto operator<=>(const Timestamp&) const = default;

private:
    std::int64_t ms_{0};
};

class EmailAddress {
public:
    /// A pragmatic RFC 5321 address: one '@', a dot-atom local part (<= 64), and a domain of
    /// at least two LDH labels (<= 253). The domain is lower-cased.
    [[nodiscard]] static std::optional<EmailAddress> parse(std::string_view text);
    [[nodiscard]] const std::string& value() const noexcept { return value_; }
    bool operator==(const EmailAddress&) const = default;

private:
    std::string value_;
};

// --- Quantities ---------------------------------------------------------------------------

/// Units of measure, rendered as UN/ECE Recommendation 20 codes.
enum class UnitOfMeasure : std::uint8_t { each = 0, kilogram, gram, litre, metre, hour, box, pallet };
inline constexpr std::uint8_t kMaxUnitOfMeasure = 7;
[[nodiscard]] std::string_view rec20_code(UnitOfMeasure unit) noexcept;
[[nodiscard]] std::optional<UnitOfMeasure> unit_from_rec20(std::string_view code) noexcept;

struct Quantity {
    Decimal value;
    UnitOfMeasure unit{UnitOfMeasure::each};

    bool operator==(const Quantity&) const = default;
};

// --- Identifiers --------------------------------------------------------------------------

/// A tagged identifier: 1-128 printable, non-space ASCII characters.
template <typename Tag>
class Id {
public:
    Id() = default;
    [[nodiscard]] static std::optional<Id> make(std::string_view value) {
        if (value.empty() || value.size() > 128) {
            return std::nullopt;
        }
        for (const char c : value) {
            if (c < 0x21 || c > 0x7E) {
                return std::nullopt;
            }
        }
        Id id;
        id.value_ = std::string(value);
        return id;
    }
    [[nodiscard]] const std::string& value() const noexcept { return value_; }
    [[nodiscard]] bool empty() const noexcept { return value_.empty(); }
    auto operator<=>(const Id&) const = default;

private:
    std::string value_;
};

struct CustomerTag {};
struct SalesOrderTag {};
struct WorkerTag {};
struct SupplierInvoiceTag {};
struct ProductTag {};
using CustomerId = Id<CustomerTag>;
using SalesOrderId = Id<SalesOrderTag>;
using WorkerId = Id<WorkerTag>;
using SupplierInvoiceId = Id<SupplierInvoiceTag>;
using ProductId = Id<ProductTag>;

}  // namespace blackbox::adapters

template <>
struct std::is_error_code_enum<blackbox::adapters::AdapterErrc> : std::true_type {};
