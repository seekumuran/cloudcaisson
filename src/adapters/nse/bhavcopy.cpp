// NSE Capital Market bhavcopy parsing (UDiFF and legacy layouts) and sector join.

#include "blackbox/adapters/nse.hpp"

#include "blackbox/adapters/formats.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cstddef>
#include <limits>
#include <set>
#include <string>
#include <system_error>
#include <tuple>
#include <utility>

namespace blackbox::adapters::nse {

namespace {

enum class Field : std::uint8_t {
    trade_date,
    symbol,
    series,
    isin,
    open,
    high,
    low,
    close,
    last,
    prev_close,
    volume,
    traded_value,
    trades,
};
constexpr std::size_t kFields = 13;

/// Header names per layout, indexed by Field. The legacy ISIN column is optional (very old
/// files predate it); every other column is required.
constexpr std::array<std::string_view, kFields> kUdiff{
    "TradDt", "TckrSymb", "SctySrs", "ISIN", "OpnPric", "HghPric", "LwPric",
    "ClsPric", "LastPric", "PrvsClsgPric", "TtlTradgVol", "TtlTrfVal", "TtlNbOfTxsExctd",
};
constexpr std::array<std::string_view, kFields> kLegacy{
    "TIMESTAMP", "SYMBOL", "SERIES", "ISIN", "OPEN", "HIGH", "LOW",
    "CLOSE", "LAST", "PREVCLOSE", "TOTTRDQTY", "TOTTRDVAL", "TOTALTRADES",
};

std::string_view trim(std::string_view s) noexcept {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r')) {
        s.remove_prefix(1);
    }
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) {
        s.remove_suffix(1);
    }
    return s;
}

std::string_view strip_bom(std::string_view text) noexcept {
    return text.starts_with("\xEF\xBB\xBF") ? text.substr(3) : text;
}

std::string upper(std::string_view s) {
    std::string out(s);
    std::transform(out.begin(), out.end(), out.begin(),
                   [](char c) { return static_cast<char>(std::toupper(static_cast<unsigned char>(c))); });
    return out;
}

using Columns = std::array<std::optional<std::size_t>, kFields>;

Columns locate(const csv::Row& header, const std::array<std::string_view, kFields>& names) {
    Columns at{};
    for (std::size_t c = 0; c < header.size(); ++c) {
        const std::string_view name = trim(header[c]);
        for (std::size_t f = 0; f < kFields; ++f) {
            if (name == names[f] && !at[f]) {
                at[f] = c;
            }
        }
    }
    return at;
}

std::vector<std::string_view> missing(const Columns& at, const std::array<std::string_view, kFields>& names,
                                      bool isin_optional) {
    std::vector<std::string_view> out;
    for (std::size_t f = 0; f < kFields; ++f) {
        if (!at[f] && !(isin_optional && static_cast<Field>(f) == Field::isin)) {
            out.push_back(names[f]);
        }
    }
    return out;
}

/// "07-DEC-2026" (legacy TIMESTAMP); month names in any case.
std::optional<Date> parse_dd_mon_yyyy(std::string_view s) noexcept {
    static constexpr std::array<std::string_view, 12> kMonths{"JAN", "FEB", "MAR", "APR", "MAY", "JUN",
                                                              "JUL", "AUG", "SEP", "OCT", "NOV", "DEC"};
    if (s.size() != 11 || s[2] != '-' || s[6] != '-') {
        return std::nullopt;
    }
    unsigned day = 0;
    int year = 0;
    if (std::from_chars(s.data(), s.data() + 2, day).ec != std::errc{} ||
        std::from_chars(s.data() + 7, s.data() + 11, year).ec != std::errc{}) {
        return std::nullopt;
    }
    std::array<char, 3> mon{};
    for (std::size_t i = 0; i < 3; ++i) {
        mon[i] = static_cast<char>(std::toupper(static_cast<unsigned char>(s[3 + i])));
    }
    for (std::size_t m = 0; m < kMonths.size(); ++m) {
        if (std::string_view(mon.data(), 3) == kMonths[m]) {
            return Date::make(year, static_cast<unsigned>(m + 1), day);
        }
    }
    return std::nullopt;
}

std::optional<std::int64_t> parse_count(std::string_view s) noexcept {
    // Some exports write integral counts as "1234.0"; accept a zero fraction only.
    if (const auto dot = s.find('.'); dot != std::string_view::npos) {
        if (s.substr(dot + 1).find_first_not_of('0') != std::string_view::npos) {
            return std::nullopt;
        }
        s = s.substr(0, dot);
    }
    std::int64_t v = 0;
    const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (ec != std::errc{} || end != s.data() + s.size() || s.empty()) {
        return std::nullopt;
    }
    return v;
}

class RowReader {
public:
    RowReader(const csv::Row& row, const Columns& at, const std::array<std::string_view, kFields>& names,
              std::string_view source, std::size_t line, Issues& issues)
        : row_(row), at_(at), names_(names), source_(source), line_(line), issues_(issues) {}

    [[nodiscard]] std::string path(Field f) const {
        return std::string(source_) + ":" + std::to_string(line_) + ":" + std::string(names_[index(f)]);
    }

    [[nodiscard]] std::string_view raw(Field f) const {
        const auto& c = at_[index(f)];
        return c && *c < row_.size() ? trim(row_[*c]) : std::string_view{};
    }

    std::optional<std::string> text(Field f, bool required) {
        const std::string_view v = raw(f);
        if (v.empty()) {
            if (required) {
                fail("missing_field", f, "is empty");
            }
            return std::nullopt;
        }
        return std::string(v);
    }

    std::optional<Money> money(Field f) {
        const std::string_view v = raw(f);
        if (v.empty()) {
            fail("missing_field", f, "is empty");
            return std::nullopt;
        }
        const std::optional<Decimal> d = Decimal::parse(v);
        if (!d) {
            fail("invalid_amount", f, "'" + std::string(v) + "' is not a decimal number");
            return std::nullopt;
        }
        if (d->is_negative()) {
            fail("invalid_value", f, "'" + std::string(v) + "' is negative");
            return std::nullopt;
        }
        static const CurrencyCode inr = *CurrencyCode::parse("INR");
        const std::optional<Money> m = Money::of(*d, inr);
        if (!m) {
            fail("invalid_amount", f, "'" + std::string(v) + "' is not exact in paise");
        }
        return m;
    }

    std::optional<std::int64_t> count(Field f) {
        const std::string_view v = raw(f);
        if (v.empty()) {
            fail("missing_field", f, "is empty");
            return std::nullopt;
        }
        const std::optional<std::int64_t> n = parse_count(v);
        if (!n) {
            fail("invalid_value", f, "'" + std::string(v) + "' is not a whole number");
            return std::nullopt;
        }
        if (*n < 0) {
            fail("invalid_value", f, "'" + std::string(v) + "' is negative");
            return std::nullopt;
        }
        return n;
    }

    void fail(std::string code, Field f, std::string message) {
        add_error(issues_, std::move(code), path(f), std::string(names_[index(f)]) + " " + std::move(message));
        ok_ = false;
    }

    [[nodiscard]] bool ok() const noexcept { return ok_; }

private:
    static std::size_t index(Field f) noexcept { return static_cast<std::size_t>(f); }

    const csv::Row& row_;
    const Columns& at_;
    const std::array<std::string_view, kFields>& names_;
    std::string_view source_;
    std::size_t line_;
    Issues& issues_;
    bool ok_{true};
};

/// Physical line of each parsed row (csv::parse skips blank lines and allows quoted line
/// breaks, so row index + 1 is not always the line).
std::vector<std::size_t> row_lines(std::string_view text) {
    std::vector<std::size_t> lines;
    std::size_t line = 1;
    bool quoted = false;
    bool blank = true;
    std::size_t start = 1;
    for (const char c : text) {
        if (c == '"') {
            quoted = !quoted;
        }
        if (c == '\n' && !quoted) {
            if (!blank) {
                lines.push_back(start);
            }
            ++line;
            start = line;
            blank = true;
            continue;
        }
        if (c == '\n') {
            ++line;
        }
        if (c != '\r' && c != ' ' && c != '\t') {
            blank = false;
        }
    }
    if (!blank) {
        lines.push_back(start);
    }
    return lines;
}

}  // namespace

std::string_view to_string(Layout layout) noexcept {
    return layout == Layout::udiff ? "udiff" : "legacy";
}

std::string_view SectorMap::sector_of(std::string_view symbol, std::string_view isin) const {
    if (const auto it = by_symbol.find(symbol); it != by_symbol.end()) {
        return it->second;
    }
    if (!isin.empty()) {
        if (const auto it = by_isin.find(isin); it != by_isin.end()) {
            return it->second;
        }
    }
    return kUnclassified;
}

SectorMap parse_constituents(std::string_view csv_text, std::string_view source, Issues& issues) {
    SectorMap out;
    const csv::ParseResult parsed = csv::parse(strip_bom(csv_text));
    if (!parsed.error.empty()) {
        add_error(issues, "invalid_csv", std::string(source) + ":" + std::to_string(parsed.line), parsed.error);
        return out;
    }
    if (parsed.rows.empty()) {
        add_error(issues, "unknown_layout", std::string(source) + ":1", "empty constituents file");
        return out;
    }
    const csv::Row& header = parsed.rows.front();
    std::optional<std::size_t> symbol_at;
    std::optional<std::size_t> industry_at;
    std::optional<std::size_t> isin_at;
    for (std::size_t c = 0; c < header.size(); ++c) {
        const std::string_view name = trim(header[c]);
        if (name == "Symbol") {
            symbol_at = c;
        } else if (name == "Industry") {
            industry_at = c;
        } else if (name == "ISIN Code") {
            isin_at = c;
        }
    }
    if (!symbol_at || !industry_at) {
        add_error(issues, "unknown_layout", std::string(source) + ":1",
                  "constituents header needs 'Symbol' and 'Industry' columns");
        return out;
    }
    const std::vector<std::size_t> lines = row_lines(strip_bom(csv_text));
    for (std::size_t r = 1; r < parsed.rows.size(); ++r) {
        const csv::Row& row = parsed.rows[r];
        const std::size_t line = r < lines.size() ? lines[r] : r + 1;
        const std::string_view symbol = *symbol_at < row.size() ? trim(row[*symbol_at]) : std::string_view{};
        const std::string_view industry = *industry_at < row.size() ? trim(row[*industry_at]) : std::string_view{};
        if (symbol.empty() || industry.empty()) {
            add_error(issues, "missing_field", std::string(source) + ":" + std::to_string(line),
                      "constituent row without a symbol or industry");
            continue;
        }
        out.by_symbol.insert_or_assign(upper(symbol), std::string(industry));
        if (isin_at && *isin_at < row.size() && !trim(row[*isin_at]).empty()) {
            out.by_isin.insert_or_assign(upper(trim(row[*isin_at])), std::string(industry));
        }
    }
    return out;
}

Bhavcopy parse_bhavcopy(std::string_view csv_text, std::string_view source, const SectorMap& sectors) {
    Bhavcopy out;
    const std::string_view text = strip_bom(csv_text);
    const csv::ParseResult parsed = csv::parse(text);
    if (!parsed.error.empty()) {
        add_error(out.issues, "invalid_csv", std::string(source) + ":" + std::to_string(parsed.line), parsed.error);
        return out;
    }
    if (parsed.rows.empty()) {
        add_error(out.issues, "unknown_layout", std::string(source) + ":1", "empty file");
        return out;
    }

    const csv::Row& header = parsed.rows.front();
    const Columns udiff = locate(header, kUdiff);
    const Columns legacy = locate(header, kLegacy);
    const auto udiff_missing = missing(udiff, kUdiff, false);
    const auto legacy_missing = missing(legacy, kLegacy, true);
    const std::array<std::string_view, kFields>* names = nullptr;
    const Columns* at = nullptr;
    if (udiff_missing.empty()) {
        out.layout = Layout::udiff;
        names = &kUdiff;
        at = &udiff;
    } else if (legacy_missing.empty()) {
        out.layout = Layout::legacy;
        names = &kLegacy;
        at = &legacy;
    } else {
        // Report against whichever layout the header resembles more.
        const bool closer_to_udiff = udiff_missing.size() <= legacy_missing.size();
        const auto& gaps = closer_to_udiff ? udiff_missing : legacy_missing;
        std::string list;
        for (const std::string_view g : gaps) {
            list += (list.empty() ? "" : ", ") + std::string(g);
        }
        add_error(out.issues, "unknown_layout", std::string(source) + ":1",
                  std::string("not a recognised NSE CM bhavcopy: the header is closest to the ") +
                      (closer_to_udiff ? "UDiFF" : "legacy") + " layout but lacks " + list);
        return out;
    }

    const std::vector<std::size_t> lines = row_lines(text);
    std::set<std::pair<std::string, std::string>> seen;
    for (std::size_t r = 1; r < parsed.rows.size(); ++r) {
        const std::size_t line = r < lines.size() ? lines[r] : r + 1;
        RowReader in(parsed.rows[r], *at, *names, source, line, out.issues);
        EquityBar bar;

        const std::string_view date_text = in.raw(Field::trade_date);
        const std::optional<Date> date =
            *out.layout == Layout::udiff ? Date::parse_iso(date_text) : parse_dd_mon_yyyy(date_text);
        if (!date) {
            in.fail("invalid_date", Field::trade_date, "'" + std::string(date_text) + "' is not a valid date");
        } else {
            bar.trade_date = *date;
            if (out.trade_date && *out.trade_date != *date) {
                in.fail("mixed_dates", Field::trade_date,
                        date->iso() + " differs from the file's trade date " + out.trade_date->iso());
            }
        }
        if (auto s = in.text(Field::symbol, true)) {
            bar.symbol = upper(*s);
        }
        if (auto s = in.text(Field::series, true)) {
            bar.series = upper(*s);
        }
        if (auto s = in.text(Field::isin, false)) {
            bar.isin = upper(*s);
            if (bar.isin.size() != 12) {
                in.fail("invalid_value", Field::isin, "'" + *s + "' is not a 12-character ISIN");
            }
        }
        const auto open = in.money(Field::open);
        const auto high = in.money(Field::high);
        const auto low = in.money(Field::low);
        const auto close = in.money(Field::close);
        const auto last = in.money(Field::last);
        const auto prev = in.money(Field::prev_close);
        const auto volume = in.count(Field::volume);
        const auto value = in.money(Field::traded_value);
        const auto trades = in.count(Field::trades);
        if (high && low && high->minor_units() < low->minor_units()) {
            in.fail("invalid_range", Field::high,
                    high->amount().to_string() + " is below the low " + low->amount().to_string());
        }
        if (close && high && low &&
            (close->minor_units() < low->minor_units() || close->minor_units() > high->minor_units())) {
            in.fail("invalid_range", Field::close,
                    close->amount().to_string() + " is outside [" + low->amount().to_string() + ", " +
                        high->amount().to_string() + "]");
        }
        if (in.ok() && !seen.insert({bar.symbol, bar.series}).second) {
            in.fail("duplicate_row", Field::symbol, bar.symbol + " " + bar.series + " appears twice");
        }
        if (!in.ok()) {
            ++out.rejected_rows;
            continue;
        }
        if (!out.trade_date) {
            out.trade_date = bar.trade_date;
        }
        bar.open = *open;
        bar.high = *high;
        bar.low = *low;
        bar.close = *close;
        bar.last = *last;
        bar.prev_close = *prev;
        bar.volume = *volume;
        bar.traded_value = *value;
        bar.trades = *trades;
        bar.sector = std::string(sectors.sector_of(bar.symbol, bar.isin));
        out.rows.push_back(std::move(bar));
    }
    std::sort(out.rows.begin(), out.rows.end(), [](const EquityBar& a, const EquityBar& b) {
        return std::tie(a.symbol, a.series) < std::tie(b.symbol, b.series);
    });
    return out;
}

std::optional<std::int64_t> change_pct_e4(const EquityBar& bar) noexcept {
    const std::int64_t prev = bar.prev_close.minor_units();
    if (prev == 0) {
        return std::nullopt;
    }
    // (close - prev) / prev * 100 * 10^4, rounded half away from zero, in 128-bit arithmetic.
    __extension__ using i128 = __int128;
    const i128 num = static_cast<i128>(bar.close.minor_units() - prev) * 1'000'000;
    const i128 q = num / prev;
    const i128 r = num % prev;
    i128 rounded = q;
    if (2 * (r < 0 ? -r : r) >= prev) {
        rounded += num < 0 ? -1 : 1;
    }
    if (rounded > std::numeric_limits<std::int64_t>::max() || rounded < std::numeric_limits<std::int64_t>::min()) {
        return std::nullopt;
    }
    return static_cast<std::int64_t>(rounded);
}

}  // namespace blackbox::adapters::nse
