#include "blackbox/adapters/sensor.hpp"

#include "blackbox/adapters/formats.hpp"

#include <algorithm>
#include <array>
#include <optional>
#include <string>
#include <utility>

namespace blackbox::adapters::sensor {

namespace {

enum class Field : std::uint8_t { timestamp, device_id, metric, value, unit };
constexpr std::size_t kFields = 5;
constexpr std::array<std::string_view, kFields> kNames{
    "timestamp", "device_id", "metric", "value", "unit",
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

using Columns = std::array<std::optional<std::size_t>, kFields>;

Columns locate(const csv::Row& header) {
    Columns at{};
    for (std::size_t c = 0; c < header.size(); ++c) {
        const std::string_view name = trim(header[c]);
        for (std::size_t f = 0; f < kFields; ++f) {
            if (name == kNames[f] && !at[f]) {
                at[f] = c;
            }
        }
    }
    return at;
}

std::string path_of(std::string_view source, std::size_t line, std::optional<std::size_t> column) {
    std::string p(source);
    p += ':';
    p += std::to_string(line);
    if (column) {
        p += ':';
        p += std::to_string(*column + 1);
    }
    return p;
}

}  // namespace

Readings parse_readings(std::string_view csv_text, std::string_view source) {
    Readings out;

    const csv::ParseResult parsed = csv::parse(csv_text);
    if (!parsed.error.empty()) {
        add_error(out.issues, "bad_csv", path_of(source, parsed.line, std::nullopt), parsed.error);
        return out;
    }
    if (parsed.rows.empty()) {
        add_error(out.issues, "empty_file", std::string(source), "no header row");
        return out;
    }

    const Columns at = locate(parsed.rows.front());
    for (std::size_t f = 0; f < kFields; ++f) {
        if (!at[f]) {
            add_error(out.issues, "unknown_layout", std::string(source),
                      "missing column \"" + std::string(kNames[f]) + "\"");
        }
    }
    if (has_errors(out.issues)) {
        return out;
    }

    std::size_t max_col = 0;
    for (const auto& c : at) {
        max_col = std::max(max_col, *c);
    }

    for (std::size_t line = 1; line < parsed.rows.size(); ++line) {
        const csv::Row& row = parsed.rows[line];
        if (row.size() <= max_col) {
            add_error(out.issues, "short_row", path_of(source, line + 1, std::nullopt),
                      "row has fewer columns than the header");
            ++out.rejected_rows;
            continue;
        }

        const auto field = [&](Field f) -> std::string_view { return trim(row[*at[static_cast<std::size_t>(f)]]); };

        bool bad = false;
        const auto reject = [&](std::string_view code, Field f, std::string_view message) {
            add_error(out.issues, std::string(code), path_of(source, line + 1, at[static_cast<std::size_t>(f)]),
                      std::string(message));
            bad = true;
        };

        const std::optional<Timestamp> ts = Timestamp::parse_iso8601(field(Field::timestamp));
        if (!ts) {
            reject("invalid_timestamp", Field::timestamp, "not a valid RFC3339 UTC timestamp");
        }
        const std::string_view device_id = field(Field::device_id);
        if (device_id.empty()) {
            reject("missing_device_id", Field::device_id, "device_id is empty");
        }
        const std::string_view metric = field(Field::metric);
        if (metric.empty()) {
            reject("missing_metric", Field::metric, "metric is empty");
        }
        const std::optional<Decimal> value = Decimal::parse(field(Field::value));
        if (!value) {
            reject("invalid_value", Field::value, "value is not an exact decimal number");
        }
        if (bad) {
            ++out.rejected_rows;
            continue;
        }

        Reading reading;
        reading.timestamp = *ts;
        reading.device_id = std::string(device_id);
        reading.metric = std::string(metric);
        reading.value = *value;
        reading.unit = std::string(field(Field::unit));
        out.rows.push_back(std::move(reading));
    }

    return out;
}

IngestResult SensorReadingAdapter::ingest(std::string_view raw, std::string_view source) const {
    const Readings parsed = parse_readings(raw, source);

    IngestResult out;
    out.issues = parsed.issues;
    out.records.reserve(parsed.rows.size());
    for (const Reading& reading : parsed.rows) {
        Record record;
        record["timestamp_ms"] = reading.timestamp.unix_ms();
        record["device_id"] = reading.device_id;
        record["metric"] = reading.metric;
        record["value"] = reading.value.to_string();
        record["unit"] = reading.unit;
        out.records.push_back(std::move(record));
    }
    return out;
}

}  // namespace blackbox::adapters::sensor
