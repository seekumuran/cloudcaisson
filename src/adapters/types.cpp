#include "blackbox/adapters/types.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <limits>

namespace blackbox::adapters {

namespace {

class AdapterCategory final : public std::error_category {
public:
    [[nodiscard]] const char* name() const noexcept override { return "blackbox.adapters"; }
    [[nodiscard]] std::string message(int value) const override {
        switch (static_cast<AdapterErrc>(value)) {
            case AdapterErrc::invalid_argument: return "invalid argument";
            case AdapterErrc::identity_conflict: return "the identity is already linked to another record";
            case AdapterErrc::corrupt_event: return "the encoded data is corrupt";
            case AdapterErrc::unsupported: return "no adapter for this system, format and entity";
        }
        return "unknown adapter error";
    }
};

constexpr std::array<std::int64_t, 19> kPow10 = {1LL,
                                                 10LL,
                                                 100LL,
                                                 1'000LL,
                                                 10'000LL,
                                                 100'000LL,
                                                 1'000'000LL,
                                                 10'000'000LL,
                                                 100'000'000LL,
                                                 1'000'000'000LL,
                                                 10'000'000'000LL,
                                                 100'000'000'000LL,
                                                 1'000'000'000'000LL,
                                                 10'000'000'000'000LL,
                                                 100'000'000'000'000LL,
                                                 1'000'000'000'000'000LL,
                                                 10'000'000'000'000'000LL,
                                                 100'000'000'000'000'000LL,
                                                 1'000'000'000'000'000'000LL};

bool checked_mul(std::int64_t a, std::int64_t b, std::int64_t& out) noexcept {
    return !__builtin_mul_overflow(a, b, &out);
}
bool checked_add(std::int64_t a, std::int64_t b, std::int64_t& out) noexcept {
    return !__builtin_add_overflow(a, b, &out);
}

bool is_digit(char c) noexcept { return c >= '0' && c <= '9'; }

bool parse_fixed_digits(std::string_view text, int& out) noexcept {
    if (text.empty()) {
        return false;
    }
    int v = 0;
    for (const char c : text) {
        if (!is_digit(c)) {
            return false;
        }
        v = v * 10 + (c - '0');
    }
    out = v;
    return true;
}

struct CurrencyInfo {
    std::string_view code;
    std::uint8_t minor;
};

// ISO 4217 (active codes CloudCaisson trades in), with their minor units.
constexpr std::array<CurrencyInfo, 40> kCurrencies = {{
    {"AED", 2}, {"AUD", 2}, {"BHD", 3}, {"BRL", 2}, {"CAD", 2}, {"CHF", 2}, {"CLP", 0}, {"CNY", 2},
    {"COP", 2}, {"CZK", 2}, {"DKK", 2}, {"EUR", 2}, {"GBP", 2}, {"HKD", 2}, {"HUF", 2}, {"IDR", 2},
    {"ILS", 2}, {"INR", 2}, {"ISK", 0}, {"JOD", 3}, {"JPY", 0}, {"KRW", 0}, {"KWD", 3}, {"MXN", 2},
    {"MYR", 2}, {"NOK", 2}, {"NZD", 2}, {"OMR", 3}, {"PHP", 2}, {"PLN", 2}, {"SAR", 2}, {"SEK", 2},
    {"SGD", 2}, {"THB", 2}, {"TND", 3}, {"TRY", 2}, {"TWD", 2}, {"USD", 2}, {"VND", 0}, {"ZAR", 2},
}};

// ISO 3166-1 alpha-2: every officially assigned code, two characters each.
constexpr std::string_view kCountries =
    "ADAEAFAGAIALAMAOAQARASATAUAWAXAZBABBBDBEBFBGBHBIBJBLBMBNBOBQBRBSBTBVBWBYBZCACCCDCFCGCHCICKCLCMCNCOCR"
    "CUCVCWCXCYCZDEDJDKDMDODZECEEEGEHERESETFIFJFKFMFOFRGAGBGDGEGFGGGHGIGLGMGNGPGQGRGSGTGUGWGYHKHMHNHRHTHU"
    "IDIEILIMINIOIQIRISITJEJMJOJPKEKGKHKIKMKNKPKRKWKYKZLALBLCLILKLRLSLTLULVLYMAMCMDMEMFMGMHMKMLMMMNMOMPMQ"
    "MRMSMTMUMVMWMXMYMZNANCNENFNGNINLNONPNRNUNZOMPAPEPFPGPHPKPLPMPNPRPSPTPWPYQARERORSRURWSASBSCSDSESGSHSI"
    "SJSKSLSMSNSOSRSSSTSVSXSYSZTCTDTFTGTHTJTKTLTMTNTOTRTTTVTWTZUAUGUMUSUYUZVAVCVEVGVIVNVUWFWSYEYTZAZMZW";

std::int64_t floor_div(std::int64_t a, std::int64_t b) noexcept {
    std::int64_t q = a / b;
    if ((a % b != 0) && ((a < 0) != (b < 0))) {
        --q;
    }
    return q;
}

}  // namespace

const std::error_category& adapter_category() noexcept {
    static const AdapterCategory category;
    return category;
}

std::error_code make_error_code(AdapterErrc code) noexcept { return {static_cast<int>(code), adapter_category()}; }

// --- Diagnostics --------------------------------------------------------------------------

bool has_errors(const Issues& issues) noexcept {
    return std::any_of(issues.begin(), issues.end(), [](const Issue& i) { return i.severity == Severity::error; });
}

void add_error(Issues& issues, std::string code, std::string path, std::string message) {
    issues.push_back(Issue{Severity::error, std::move(code), std::move(path), std::move(message)});
}

void add_warning(Issues& issues, std::string code, std::string path, std::string message) {
    issues.push_back(Issue{Severity::warning, std::move(code), std::move(path), std::move(message)});
}

std::string to_string(const Issue& issue) {
    return std::string(issue.severity == Severity::error ? "error " : "warning ") + issue.code + " at " +
           (issue.path.empty() ? "/" : issue.path) + ": " + issue.message;
}

// --- Decimal ------------------------------------------------------------------------------

std::optional<Decimal> Decimal::of(std::int64_t units, std::uint8_t scale) noexcept {
    if (scale > kMaxScale || units == std::numeric_limits<std::int64_t>::min()) {
        return std::nullopt;
    }
    return Decimal(units, scale);
}

std::optional<Decimal> Decimal::parse(std::string_view text) noexcept {
    std::size_t i = 0;
    bool negative = false;
    if (i < text.size() && (text[i] == '+' || text[i] == '-')) {
        negative = text[i] == '-';
        ++i;
    }
    std::int64_t units = 0;
    std::uint8_t scale = 0;
    bool digits = false;
    bool point = false;
    bool fraction_digit = false;
    for (; i < text.size(); ++i) {
        const char c = text[i];
        if (c == '.') {
            if (point || !digits) {  // a point needs digits on both sides
                return std::nullopt;
            }
            point = true;
            continue;
        }
        if (!is_digit(c)) {
            return std::nullopt;
        }
        digits = true;
        if (point) {
            fraction_digit = true;
            if (scale == kMaxScale) {
                return std::nullopt;
            }
            ++scale;
        }
        if (!checked_mul(units, 10, units) || !checked_add(units, c - '0', units)) {
            return std::nullopt;
        }
    }
    if (!digits || (point && !fraction_digit)) {
        return std::nullopt;
    }
    return Decimal(negative ? -units : units, scale);
}

std::optional<Decimal> Decimal::from_double(double value, std::uint8_t max_scale) noexcept {
    if (!std::isfinite(value)) {
        return std::nullopt;
    }
    // The decimal with the fewest fraction digits whose nearest double IS `value` (the
    // shortest round trip). A JSON number "12345678901.23" parses to the double nearest that
    // decimal, so this recovers exactly the text that was sent. Candidates are integers below
    // 2^53 and powers of ten up to 10^18 are exact doubles, so candidate / 10^s is correctly
    // rounded and the comparison is exact (no tolerance that could absorb a cent).
    constexpr double kExactIntegers = 9007199254740992.0;  // 2^53
    const std::uint8_t limit = std::min(max_scale, kMaxScale);
    for (std::uint8_t s = 0; s <= limit; ++s) {
        const auto pow = static_cast<double>(kPow10[s]);
        const double rounded = std::nearbyint(value * pow);
        if (!(std::fabs(rounded) < kExactIntegers)) {
            return std::nullopt;
        }
        for (const double candidate : {rounded, rounded - 1.0, rounded + 1.0}) {
            if (candidate / pow == value) {
                return Decimal(static_cast<std::int64_t>(candidate), s);
            }
        }
    }
    return std::nullopt;
}

std::optional<Decimal> Decimal::rescaled(std::uint8_t scale) const noexcept {
    if (scale > kMaxScale) {
        return std::nullopt;
    }
    if (scale >= scale_) {
        std::int64_t units = 0;
        if (!checked_mul(units_, kPow10[scale - scale_], units)) {
            return std::nullopt;
        }
        return Decimal(units, scale);
    }
    const std::int64_t divisor = kPow10[scale_ - scale];
    if (units_ % divisor != 0) {
        return std::nullopt;
    }
    return Decimal(units_ / divisor, scale);
}

Decimal Decimal::normalized() const noexcept {
    Decimal d = *this;
    while (d.scale_ > 0 && d.units_ % 10 == 0) {
        d.units_ /= 10;
        --d.scale_;
    }
    return d;
}

std::optional<Decimal> Decimal::plus(const Decimal& other) const noexcept {
    const std::uint8_t scale = std::max(scale_, other.scale_);
    const std::optional<Decimal> a = rescaled(scale);
    const std::optional<Decimal> b = other.rescaled(scale);
    std::int64_t sum = 0;
    if (!a || !b || !checked_add(a->units_, b->units_, sum) || sum == std::numeric_limits<std::int64_t>::min()) {
        return std::nullopt;
    }
    return Decimal(sum, scale);
}

std::optional<Decimal> Decimal::times(const Decimal& other) const noexcept {
    const Decimal a = normalized();
    const Decimal b = other.normalized();
    std::int64_t product = 0;
    if (!checked_mul(a.units_, b.units_, product) || product == std::numeric_limits<std::int64_t>::min()) {
        return std::nullopt;
    }
    const unsigned scale = static_cast<unsigned>(a.scale_) + b.scale_;
    if (scale <= kMaxScale) {
        return Decimal(product, static_cast<std::uint8_t>(scale));
    }
    // Too many fraction digits: exact only if the extra ones are zeros.
    const std::int64_t divisor = kPow10[scale - kMaxScale];
    if (product % divisor != 0) {
        return std::nullopt;
    }
    return Decimal(product / divisor, kMaxScale);
}

std::string Decimal::to_string() const {
    const bool negative = units_ < 0;
    const auto magnitude = negative ? static_cast<std::uint64_t>(0) - static_cast<std::uint64_t>(units_)
                                    : static_cast<std::uint64_t>(units_);
    std::string digits = std::to_string(magnitude);
    if (digits.size() <= scale_) {
        digits.insert(0, static_cast<std::size_t>(scale_) + 1 - digits.size(), '0');
    }
    if (scale_ > 0) {
        digits.insert(digits.size() - scale_, 1, '.');
    }
    return negative ? "-" + digits : digits;
}

int Decimal::compare(const Decimal& other) const noexcept {
    const Decimal* a = this;
    const Decimal* b = &other;
    int flip = 1;
    if (a->scale_ > b->scale_) {
        std::swap(a, b);
        flip = -1;
    }
    std::int64_t lifted = 0;
    if (!checked_mul(a->units_, kPow10[b->scale_ - a->scale_], lifted)) {
        // |a| exceeds the int64 range at b's scale, so |a| > |b|: a's sign decides.
        return flip * (a->units_ < 0 ? -1 : 1);
    }
    const int c = lifted < b->units_ ? -1 : (lifted > b->units_ ? 1 : 0);
    return flip * c;
}

// --- Currency and money -------------------------------------------------------------------

std::optional<CurrencyCode> CurrencyCode::parse(std::string_view code) noexcept {
    for (const CurrencyInfo& info : kCurrencies) {
        if (info.code == code) {
            CurrencyCode c;
            std::copy(code.begin(), code.end(), c.code_.begin());
            c.minor_ = info.minor;
            return c;
        }
    }
    return std::nullopt;
}

std::optional<Money> Money::of(const Decimal& amount, CurrencyCode currency) noexcept {
    const std::optional<Decimal> exact = amount.rescaled(currency.minor_units());
    if (!exact) {
        return std::nullopt;
    }
    return of_minor(exact->units(), currency);
}

Decimal Money::amount() const noexcept {
    return Decimal::of(minor_, currency_.minor_units()).value_or(Decimal{});
}

std::optional<Money> Money::plus(const Money& other) const noexcept {
    std::int64_t sum = 0;
    if (!(currency_ == other.currency_) || !checked_add(minor_, other.minor_, sum)) {
        return std::nullopt;
    }
    return of_minor(sum, currency_);
}

std::string Money::to_string() const { return amount().to_string() + " " + std::string(currency_.code()); }

// --- Country ------------------------------------------------------------------------------

std::optional<CountryCode> CountryCode::parse(std::string_view code) noexcept {
    if (code.size() != 2) {
        return std::nullopt;
    }
    std::array<char, 2> upper{};
    for (std::size_t i = 0; i < 2; ++i) {
        const char c = code[i];
        if (c >= 'a' && c <= 'z') {
            upper[i] = static_cast<char>(c - 'a' + 'A');
        } else if (c >= 'A' && c <= 'Z') {
            upper[i] = c;
        } else {
            return std::nullopt;
        }
    }
    for (std::size_t i = 0; i + 1 < kCountries.size(); i += 2) {
        if (kCountries[i] == upper[0] && kCountries[i + 1] == upper[1]) {
            CountryCode c;
            c.code_ = upper;
            return c;
        }
    }
    return std::nullopt;
}

std::size_t CountryCode::assigned_count() noexcept { return kCountries.size() / 2; }

// --- Date ---------------------------------------------------------------------------------

std::optional<Date> Date::make(int year, unsigned month, unsigned day) noexcept {
    if (year < 1 || year > 9999) {
        return std::nullopt;
    }
    const std::chrono::year_month_day ymd{std::chrono::year{year}, std::chrono::month{month}, std::chrono::day{day}};
    if (!ymd.ok()) {
        return std::nullopt;
    }
    Date d;
    d.year_ = year;
    d.month_ = month;
    d.day_ = day;
    return d;
}

std::optional<Date> Date::parse_compact(std::string_view text) noexcept {
    int y = 0;
    int m = 0;
    int d = 0;
    if (text.size() != 8 || !parse_fixed_digits(text.substr(0, 4), y) || !parse_fixed_digits(text.substr(4, 2), m) ||
        !parse_fixed_digits(text.substr(6, 2), d)) {
        return std::nullopt;
    }
    return make(y, static_cast<unsigned>(m), static_cast<unsigned>(d));
}

std::optional<Date> Date::parse_separated(std::string_view text, char separator) noexcept {
    int y = 0;
    int m = 0;
    int d = 0;
    if (text.size() != 10 || text[4] != separator || text[7] != separator ||
        !parse_fixed_digits(text.substr(0, 4), y) || !parse_fixed_digits(text.substr(5, 2), m) ||
        !parse_fixed_digits(text.substr(8, 2), d)) {
        return std::nullopt;
    }
    return make(y, static_cast<unsigned>(m), static_cast<unsigned>(d));
}

std::optional<Date> Date::parse_iso(std::string_view text) noexcept { return parse_separated(text, '-'); }

Date Date::from_days(std::int64_t days_since_epoch) noexcept {
    const std::chrono::sys_days sd{std::chrono::days{days_since_epoch}};
    const std::chrono::year_month_day ymd{sd};
    Date d;
    d.year_ = static_cast<int>(ymd.year());
    d.month_ = static_cast<unsigned>(ymd.month());
    d.day_ = static_cast<unsigned>(ymd.day());
    return d;
}

std::int64_t Date::days_since_epoch() const noexcept {
    const std::chrono::year_month_day ymd{std::chrono::year{year_}, std::chrono::month{month_}, std::chrono::day{day_}};
    return std::chrono::sys_days{ymd}.time_since_epoch().count();
}

std::string Date::separated(char separator) const {
    std::array<char, 16> buffer{};
    const int n = std::snprintf(buffer.data(), buffer.size(), "%04d%c%02u%c%02u", year_, separator, month_, separator,
                                day_);
    return std::string(buffer.data(), static_cast<std::size_t>(n));
}

std::string Date::iso() const { return separated('-'); }

std::string Date::compact() const {
    std::array<char, 16> buffer{};
    const int n = std::snprintf(buffer.data(), buffer.size(), "%04d%02u%02u", year_, month_, day_);
    return std::string(buffer.data(), static_cast<std::size_t>(n));
}

// --- Timestamp ----------------------------------------------------------------------------

std::optional<Timestamp> Timestamp::parse_iso8601(std::string_view text) noexcept {
    // YYYY-MM-DDTHH:MM:SS
    if (text.size() < 20 || text[10] != 'T' || text[13] != ':' || text[16] != ':') {
        return std::nullopt;
    }
    const std::optional<Date> date = Date::parse_iso(text.substr(0, 10));
    int hh = 0;
    int mm = 0;
    int ss = 0;
    if (!date || !parse_fixed_digits(text.substr(11, 2), hh) || !parse_fixed_digits(text.substr(14, 2), mm) ||
        !parse_fixed_digits(text.substr(17, 2), ss) || hh > 23 || mm > 59 || ss > 59) {
        return std::nullopt;
    }
    std::size_t i = 19;
    std::int64_t millis = 0;
    if (i < text.size() && text[i] == '.') {
        ++i;
        int digits = 0;
        while (i < text.size() && is_digit(text[i])) {
            if (digits < 3) {
                millis = millis * 10 + (text[i] - '0');
            }
            ++digits;
            ++i;
        }
        if (digits == 0) {
            return std::nullopt;
        }
        for (int d = digits; d < 3; ++d) {
            millis *= 10;
        }
    }
    if (i >= text.size()) {
        return std::nullopt;  // no offset: ambiguous local time
    }
    std::int64_t offset_minutes = 0;
    if (text[i] == 'Z') {
        ++i;
    } else if (text[i] == '+' || text[i] == '-') {
        const int sign = text[i] == '-' ? -1 : 1;
        ++i;
        int oh = 0;
        int om = 0;
        const std::string_view rest = text.substr(i);
        if (rest.size() == 5 && rest[2] == ':' && parse_fixed_digits(rest.substr(0, 2), oh) &&
            parse_fixed_digits(rest.substr(3, 2), om)) {
            i += 5;
        } else if (rest.size() == 4 && parse_fixed_digits(rest.substr(0, 2), oh) &&
                   parse_fixed_digits(rest.substr(2, 2), om)) {
            i += 4;
        } else {
            return std::nullopt;
        }
        if (oh > 23 || om > 59) {
            return std::nullopt;
        }
        offset_minutes = sign * (oh * 60 + om);
    } else {
        return std::nullopt;
    }
    if (i != text.size()) {
        return std::nullopt;
    }
    const std::int64_t seconds = date->days_since_epoch() * 86'400 + hh * 3'600 + mm * 60 + ss - offset_minutes * 60;
    return from_unix_ms(seconds * 1'000 + millis);
}

std::optional<Timestamp> Timestamp::parse_odata_v2(std::string_view text) noexcept {
    constexpr std::string_view kPrefix = "/Date(";
    constexpr std::string_view kSuffix = ")/";
    if (!text.starts_with(kPrefix) || !text.ends_with(kSuffix)) {
        return std::nullopt;
    }
    std::string_view body = text.substr(kPrefix.size(), text.size() - kPrefix.size() - kSuffix.size());
    // An optional "+mmmm" / "-mmmm" offset (minutes) follows; the milliseconds are UTC regardless.
    const std::size_t sign = body.find_first_of("+-", 1);
    if (sign != std::string_view::npos) {
        int ignored = 0;
        if (!parse_fixed_digits(body.substr(sign + 1), ignored)) {
            return std::nullopt;
        }
        body = body.substr(0, sign);
    }
    bool negative = false;
    if (!body.empty() && body.front() == '-') {
        negative = true;
        body.remove_prefix(1);
    }
    if (body.empty() || body.size() > 15) {
        return std::nullopt;
    }
    std::int64_t ms = 0;
    for (const char c : body) {
        if (!is_digit(c)) {
            return std::nullopt;
        }
        ms = ms * 10 + (c - '0');
    }
    return from_unix_ms(negative ? -ms : ms);
}

std::string Timestamp::iso() const {
    const std::int64_t days = floor_div(ms_, 86'400'000);
    const std::int64_t in_day = ms_ - days * 86'400'000;
    const Date d = Date::from_days(days);
    std::array<char, 40> buffer{};
    const int n = std::snprintf(buffer.data(), buffer.size(), "%sT%02lld:%02lld:%02lld.%03lldZ", d.iso().c_str(),
                                static_cast<long long>(in_day / 3'600'000), static_cast<long long>(in_day / 60'000 % 60),
                                static_cast<long long>(in_day / 1'000 % 60), static_cast<long long>(in_day % 1'000));
    return std::string(buffer.data(), static_cast<std::size_t>(n));
}

Date Timestamp::utc_date() const noexcept { return Date::from_days(floor_div(ms_, 86'400'000)); }

// --- Email --------------------------------------------------------------------------------

std::optional<EmailAddress> EmailAddress::parse(std::string_view text) {
    const std::size_t at = text.find('@');
    if (at == std::string_view::npos || text.find('@', at + 1) != std::string_view::npos) {
        return std::nullopt;
    }
    const std::string_view local = text.substr(0, at);
    const std::string_view domain = text.substr(at + 1);
    constexpr std::string_view kLocalSpecials = "!#$%&'*+/=?^_`{|}~.-";
    if (local.empty() || local.size() > 64 || local.front() == '.' || local.back() == '.' ||
        local.find("..") != std::string_view::npos) {
        return std::nullopt;
    }
    for (const char c : local) {
        const bool alnum = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || is_digit(c);
        if (!alnum && kLocalSpecials.find(c) == std::string_view::npos) {
            return std::nullopt;
        }
    }
    if (domain.empty() || domain.size() > 253) {
        return std::nullopt;
    }
    std::string lowered;
    std::size_t labels = 0;
    std::size_t start = 0;
    while (start <= domain.size()) {
        const std::size_t dot = std::min(domain.find('.', start), domain.size());
        const std::string_view label = domain.substr(start, dot - start);
        if (label.empty() || label.size() > 63 || label.front() == '-' || label.back() == '-') {
            return std::nullopt;
        }
        for (const char c : label) {
            const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || is_digit(c) || c == '-';
            if (!ok) {
                return std::nullopt;
            }
        }
        ++labels;
        start = dot + 1;
    }
    if (labels < 2) {
        return std::nullopt;
    }
    for (const char c : domain) {
        lowered.push_back(c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c);
    }
    EmailAddress e;
    e.value_ = std::string(local) + "@" + lowered;
    return e;
}

// --- Units --------------------------------------------------------------------------------

std::string_view rec20_code(UnitOfMeasure unit) noexcept {
    switch (unit) {
        case UnitOfMeasure::each: return "C62";
        case UnitOfMeasure::kilogram: return "KGM";
        case UnitOfMeasure::gram: return "GRM";
        case UnitOfMeasure::litre: return "LTR";
        case UnitOfMeasure::metre: return "MTR";
        case UnitOfMeasure::hour: return "HUR";
        case UnitOfMeasure::box: return "XBX";
        case UnitOfMeasure::pallet: return "XPX";
    }
    return "C62";
}

std::optional<UnitOfMeasure> unit_from_rec20(std::string_view code) noexcept {
    for (std::uint8_t u = 0; u <= kMaxUnitOfMeasure; ++u) {
        if (rec20_code(static_cast<UnitOfMeasure>(u)) == code) {
            return static_cast<UnitOfMeasure>(u);
        }
    }
    return std::nullopt;
}

}  // namespace blackbox::adapters
