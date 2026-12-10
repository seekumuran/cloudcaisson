// Sensor telemetry: a from-scratch second data source, used to prove the Adapter interface
// (source.hpp) holds for something shaped nothing like NSE bhavcopy.

#include "blackbox/adapters/sensor.hpp"

#include <gtest/gtest.h>

#include <algorithm>

namespace blackbox::adapters::sensor {
namespace {

constexpr std::string_view kCsv =
    "timestamp,device_id,metric,value,unit\n"
    "2025-01-03T08:00:00Z,boiler-12,temperature_c,72.4,C\n"
    "2025-01-03T08:05:00Z,boiler-12,temperature_c,72.9,C\n"
    "2025-01-03T08:00:00Z,pump-3,flow_lpm,14.2,L/min\n";

bool has_issue(const Issues& issues, std::string_view code) {
    return std::any_of(issues.begin(), issues.end(), [&](const Issue& i) { return i.code == code; });
}

TEST(Sensor, ParsesEveryRow) {
    const Readings r = parse_readings(kCsv, "readings.csv");
    EXPECT_TRUE(r.issues.empty());
    ASSERT_EQ(r.rows.size(), 3u);
    EXPECT_EQ(r.rows[0].device_id, "boiler-12");
    EXPECT_EQ(r.rows[0].metric, "temperature_c");
    EXPECT_EQ(r.rows[0].value.to_string(), "72.4");
    EXPECT_EQ(r.rows[0].unit, "C");
    EXPECT_EQ(r.rows[2].device_id, "pump-3");
}

TEST(Sensor, ColumnsCanBeReordered) {
    constexpr std::string_view csv =
        "unit,value,metric,device_id,timestamp\n"
        "C,72.4,temperature_c,boiler-12,2025-01-03T08:00:00Z\n";
    const Readings r = parse_readings(csv, "reordered.csv");
    EXPECT_TRUE(r.issues.empty());
    ASSERT_EQ(r.rows.size(), 1u);
    EXPECT_EQ(r.rows[0].device_id, "boiler-12");
}

TEST(Sensor, MissingColumnIsUnknownLayout) {
    constexpr std::string_view csv = "device_id,metric,value,unit\nboiler-12,temperature_c,72.4,C\n";
    const Readings r = parse_readings(csv, "no-timestamp.csv");
    EXPECT_TRUE(r.rows.empty());
    EXPECT_TRUE(has_issue(r.issues, "unknown_layout"));
}

TEST(Sensor, BadRowsAreRejectedNotFatal) {
    constexpr std::string_view csv =
        "timestamp,device_id,metric,value,unit\n"
        "not-a-timestamp,boiler-12,temperature_c,72.4,C\n"
        "2025-01-03T08:00:00Z,,temperature_c,72.4,C\n"
        "2025-01-03T08:00:00Z,boiler-12,,72.4,C\n"
        "2025-01-03T08:00:00Z,boiler-12,temperature_c,not-a-number,C\n"
        "2025-01-03T08:05:00Z,boiler-12,temperature_c,73.1,C\n";
    const Readings r = parse_readings(csv, "mixed.csv");
    ASSERT_EQ(r.rows.size(), 1u);
    EXPECT_EQ(r.rejected_rows, 4u);
    EXPECT_TRUE(has_issue(r.issues, "invalid_timestamp"));
    EXPECT_TRUE(has_issue(r.issues, "missing_device_id"));
    EXPECT_TRUE(has_issue(r.issues, "missing_metric"));
    EXPECT_TRUE(has_issue(r.issues, "invalid_value"));
}

TEST(SensorAdapter, IngestProducesOneRecordPerReading) {
    const SensorReadingAdapter adapter;
    const IngestResult result = adapter.ingest(kCsv, "readings.csv");
    EXPECT_EQ(adapter.name(), "sensor.csv");
    EXPECT_TRUE(result.ok());
    ASSERT_EQ(result.records.size(), 3u);
    const Record& first = result.records.front();
    EXPECT_EQ(std::get<std::string>(first.at("device_id")), "boiler-12");
    EXPECT_EQ(std::get<std::string>(first.at("metric")), "temperature_c");
    EXPECT_EQ(std::get<std::string>(first.at("value")), "72.4");
}

}  // namespace
}  // namespace blackbox::adapters::sensor
