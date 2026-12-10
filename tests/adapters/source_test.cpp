// The generic Adapter interface (source.hpp): the same code path drives NSE bhavcopy and the
// from-scratch sensor adapter, proving the abstraction holds across genuinely different shapes
// and cadences of data (see docs/ARCHITECTURE.md, "Generic ingestion").

#include "blackbox/adapters/nse_source.hpp"
#include "blackbox/adapters/sensor.hpp"
#include "blackbox/adapters/source.hpp"

#include <gtest/gtest.h>

#include <memory>
#include <vector>

namespace blackbox::adapters {
namespace {

constexpr std::string_view kBhavcopy =
    "TradDt,TckrSymb,SctySrs,ISIN,OpnPric,HghPric,LwPric,ClsPric,LastPric,PrvsClsgPric,TtlTradgVol,TtlTrfVal,"
    "TtlNbOfTxsExctd\n"
    "2025-01-02,TCS,EQ,INE467B01029,100.00,101.50,99.00,100.50,100.50,99.75,1000,100500.00,42\n";

constexpr std::string_view kSensor =
    "timestamp,device_id,metric,value,unit\n"
    "2025-01-03T08:00:00Z,boiler-12,temperature_c,72.4,C\n";

/// Generic orchestration: counts records and surfaces errors, without knowing which Adapter it
/// holds.
struct Summary {
    std::size_t records{0};
    bool ok{false};
};

Summary summarize(const Adapter& adapter, std::string_view raw, std::string_view source) {
    const IngestResult result = adapter.ingest(raw, source);
    return Summary{result.records.size(), result.ok()};
}

TEST(SourceAdapter, NseAndSensorBothConformToTheSameInterface) {
    nse::SectorMap sectors;  // empty: rows fall back to "Unclassified", which is fine here.
    const nse::NseBhavcopyAdapter nse_adapter(sectors);
    const sensor::SensorReadingAdapter sensor_adapter;

    const std::vector<const Adapter*> adapters{&nse_adapter, &sensor_adapter};
    EXPECT_EQ(adapters[0]->name(), "nse.bhavcopy");
    EXPECT_EQ(adapters[1]->name(), "sensor.csv");

    const Summary nse_summary = summarize(*adapters[0], kBhavcopy, "bhav.csv");
    EXPECT_TRUE(nse_summary.ok);
    EXPECT_EQ(nse_summary.records, 1u);

    const Summary sensor_summary = summarize(*adapters[1], kSensor, "readings.csv");
    EXPECT_TRUE(sensor_summary.ok);
    EXPECT_EQ(sensor_summary.records, 1u);
}

TEST(SourceAdapter, NseRecordCarriesItsDomainFields) {
    nse::SectorMap sectors;
    const nse::NseBhavcopyAdapter adapter(sectors);
    const IngestResult result = adapter.ingest(kBhavcopy, "bhav.csv");
    ASSERT_EQ(result.records.size(), 1u);
    const Record& r = result.records.front();
    EXPECT_EQ(std::get<std::string>(r.at("symbol")), "TCS");
    EXPECT_EQ(std::get<std::int64_t>(r.at("close_minor")), 10050);
    EXPECT_EQ(std::get<std::int64_t>(r.at("volume")), 1000);
}

}  // namespace
}  // namespace blackbox::adapters
