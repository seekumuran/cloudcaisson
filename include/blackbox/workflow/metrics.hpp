#pragma once

// bb-workflow / metrics: two concrete ComputeFns for ComputedMetricWorkflow, one per data
// source, used by `blackbox metrics demo` and tests to show both run through identical plumbing.
//
//   dividend_yield_bps   NSE: annual dividend per share / close, in basis points. Bhavcopy
//                        carries no dividend data, so the dividend comes from a caller-supplied
//                        table (parse_dividends) - nothing is invented or defaulted.
//   sensor_anomaly_count Sensor: how many readings of one metric fall outside [lower, upper],
//                        compared exactly as Decimals.

#include "blackbox/adapters/types.hpp"
#include "blackbox/workflow/computed_metric.hpp"

#include <map>
#include <optional>
#include <string>
#include <string_view>

namespace blackbox::workflow {

/// symbol -> annual dividend per share in paise.
using DividendTable = std::map<std::string, std::int64_t, std::less<>>;

/// Parses "symbol,annual_dividend_per_share" CSV (header required, INR, exact to the paisa).
/// Bad rows become Issues and are skipped.
[[nodiscard]] DividendTable parse_dividends(std::string_view csv_text, std::string_view source,
                                            adapters::Issues& issues);

/// Metric "dividend_yield_bps_<SYMBOL>": floor(dividend_minor * 10000 / close_minor). Computes
/// nullopt when the symbol has no EQ row, no dividend entry, or a non-positive close.
[[nodiscard]] ComputeFn dividend_yield_bps(std::string symbol, DividendTable dividends);

/// Metric "anomaly_count_<metric>": the number of readings with that metric name whose value is
/// below `lower` or above `upper`. Computes nullopt when no reading carries the metric.
[[nodiscard]] ComputeFn sensor_anomaly_count(std::string metric, adapters::Decimal lower, adapters::Decimal upper);

}  // namespace blackbox::workflow
