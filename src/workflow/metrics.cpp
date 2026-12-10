#include "blackbox/workflow/metrics.hpp"

#include "blackbox/adapters/formats.hpp"

#include <algorithm>
#include <utility>
#include <variant>
#include <vector>

namespace blackbox::workflow {

namespace {

std::string_view trim(std::string_view s) noexcept {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r')) {
        s.remove_prefix(1);
    }
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) {
        s.remove_suffix(1);
    }
    return s;
}

const std::string* string_field(const adapters::Record& r, std::string_view name) {
    const auto it = r.find(name);
    return it == r.end() ? nullptr : std::get_if<std::string>(&it->second);
}

const std::int64_t* int_field(const adapters::Record& r, std::string_view name) {
    const auto it = r.find(name);
    return it == r.end() ? nullptr : std::get_if<std::int64_t>(&it->second);
}

}  // namespace

DividendTable parse_dividends(std::string_view csv_text, std::string_view source, adapters::Issues& issues) {
    DividendTable out;
    const adapters::csv::ParseResult parsed = adapters::csv::parse(csv_text);
    if (!parsed.error.empty()) {
        adapters::add_error(issues, "bad_csv", std::string(source) + ":" + std::to_string(parsed.line), parsed.error);
        return out;
    }
    if (parsed.rows.empty()) {
        adapters::add_error(issues, "empty_file", std::string(source), "no header row");
        return out;
    }
    std::optional<std::size_t> sym_col;
    std::optional<std::size_t> div_col;
    const adapters::csv::Row& header = parsed.rows.front();
    for (std::size_t c = 0; c < header.size(); ++c) {
        const std::string_view name = trim(header[c]);
        if (name == "symbol" && !sym_col) {
            sym_col = c;
        } else if (name == "annual_dividend_per_share" && !div_col) {
            div_col = c;
        }
    }
    if (!sym_col || !div_col) {
        adapters::add_error(issues, "unknown_layout", std::string(source),
                            "expected columns \"symbol\" and \"annual_dividend_per_share\"");
        return out;
    }
    for (std::size_t line = 1; line < parsed.rows.size(); ++line) {
        const adapters::csv::Row& row = parsed.rows[line];
        const std::string path = std::string(source) + ":" + std::to_string(line + 1);
        if (row.size() <= std::max(*sym_col, *div_col)) {
            adapters::add_error(issues, "short_row", path, "row has fewer columns than the header");
            continue;
        }
        const std::string symbol(trim(row[*sym_col]));
        const std::optional<adapters::Decimal> amount = adapters::Decimal::parse(trim(row[*div_col]));
        const std::optional<adapters::Decimal> paise = amount ? amount->rescaled(2) : std::nullopt;
        if (symbol.empty()) {
            adapters::add_error(issues, "missing_symbol", path, "symbol is empty");
        } else if (!paise || paise->is_negative()) {
            adapters::add_error(issues, "invalid_dividend", path,
                                "dividend must be a non-negative INR amount exact to the paisa");
        } else if (!out.emplace(symbol, paise->units()).second) {
            adapters::add_error(issues, "duplicate_symbol", path, "symbol already has a dividend");
        }
    }
    return out;
}

ComputeFn dividend_yield_bps(std::string symbol, DividendTable dividends) {
    return [symbol = std::move(symbol),
            dividends = std::move(dividends)](const std::vector<adapters::Record>& records) -> std::optional<MetricResult> {
        const auto dividend = dividends.find(symbol);
        if (dividend == dividends.end()) {
            return std::nullopt;
        }
        for (const adapters::Record& r : records) {
            const std::string* sym = string_field(r, "symbol");
            const std::string* series = string_field(r, "series");
            const std::int64_t* close = int_field(r, "close_minor");
            if (sym == nullptr || series == nullptr || close == nullptr || *sym != symbol || *series != "EQ") {
                continue;
            }
            if (*close <= 0 || dividend->second > INT64_MAX / 10'000) {
                return std::nullopt;
            }
            MetricResult m;
            m.name = "dividend_yield_bps_" + symbol;
            m.value = std::to_string(dividend->second * 10'000 / *close);
            return m;
        }
        return std::nullopt;
    };
}

ComputeFn sensor_anomaly_count(std::string metric, adapters::Decimal lower, adapters::Decimal upper) {
    return [metric = std::move(metric), lower, upper](const std::vector<adapters::Record>& records)
               -> std::optional<MetricResult> {
        std::size_t seen = 0;
        std::size_t anomalies = 0;
        for (const adapters::Record& r : records) {
            const std::string* name = string_field(r, "metric");
            const std::string* text = string_field(r, "value");
            if (name == nullptr || text == nullptr || *name != metric) {
                continue;
            }
            const std::optional<adapters::Decimal> value = adapters::Decimal::parse(*text);
            if (!value) {
                return std::nullopt;
            }
            ++seen;
            if (*value < lower || *value > upper) {
                ++anomalies;
            }
        }
        if (seen == 0) {
            return std::nullopt;
        }
        MetricResult m;
        m.name = "anomaly_count_" + metric;
        m.value = std::to_string(anomalies);
        return m;
    };
}

}  // namespace blackbox::workflow
