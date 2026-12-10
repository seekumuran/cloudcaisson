#pragma once

// bb-adapters / sensor: a small, from-scratch second data source used to test whether the
// Adapter interface (source.hpp) actually holds, not just for NSE.
//
// Deliberately a different shape and cadence from NSE bhavcopy: an irregular stream of
// single-metric readings, many rows per device per day, no fixed rows-per-file relationship to
// a calendar date, and no cross-row invariants (each row stands alone).
//
// Format: CSV with a header naming its columns (order-independent, like bhavcopy's layouts):
//   timestamp   RFC3339 UTC instant ("2025-01-03T08:05:00Z")
//   device_id   non-empty opaque string
//   metric      non-empty opaque string ("temperature_c", "flow_lpm", ...)
//   value       a finite decimal number (parsed as Decimal, so it is exact)
//   unit        free text, may be empty
//
// A row with a missing column, an unparsable timestamp, an empty device_id/metric, or a value
// that is not an exact decimal becomes an Issue at "<source>:<line>:<column>" and is dropped;
// it never stops the rest of the file - the same contract NSE's bhavcopy parser makes.

#include "blackbox/adapters/source.hpp"
#include "blackbox/adapters/types.hpp"

#include <string>
#include <string_view>
#include <vector>

namespace blackbox::adapters::sensor {

/// One sensor reading.
struct Reading {
    Timestamp timestamp;
    std::string device_id;
    std::string metric;
    Decimal value;
    std::string unit;

    bool operator==(const Reading&) const = default;
};

struct Readings {
    std::vector<Reading> rows;  ///< Valid rows, in file order.
    std::size_t rejected_rows{0};
    Issues issues;
};

/// Parses one sensor CSV file. `source` names it in issue paths.
[[nodiscard]] Readings parse_readings(std::string_view csv_text, std::string_view source);

/// Adapter conformance: one Record per Reading.
class SensorReadingAdapter final : public Adapter {
public:
    [[nodiscard]] std::string_view name() const override { return "sensor.csv"; }
    [[nodiscard]] IngestResult ingest(std::string_view raw, std::string_view source) const override;
};

}  // namespace blackbox::adapters::sensor
