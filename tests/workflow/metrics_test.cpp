// Day 2: a real dividend-yield metric for NSE and an anomaly-count metric for sensor data,
// both run through the *same* ComputedMetricWorkflow plumbing (one engine, one store, one
// audit ledger, one drive loop).

#include "blackbox/workflow/metrics.hpp"

#include "blackbox/adapters/nse_source.hpp"
#include "blackbox/adapters/sensor.hpp"
#include "blackbox/ledger/ledger.hpp"
#include "blackbox/saga/engine.hpp"
#include "blackbox/storage/lsm/file_system.hpp"
#include "blackbox/workflow/computed_metric.hpp"

#include <gtest/gtest.h>

#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace blackbox::workflow {
namespace {

using adapters::Decimal;
using adapters::Issues;
using adapters::Record;
using saga::SagaData;

constexpr std::string_view kBhavcopy =
    "TradDt,TckrSymb,SctySrs,ISIN,OpnPric,HghPric,LwPric,ClsPric,LastPric,PrvsClsgPric,TtlTradgVol,TtlTrfVal,"
    "TtlNbOfTxsExctd\n"
    "2025-01-02,TCS,EQ,INE467B01029,4100.00,4150.00,4080.00,4120.00,4120.00,4090.00,1000000,4120000000.00,42000\n"
    "2025-01-02,INFY,EQ,INE009A01021,1900.00,1920.00,1890.00,1910.00,1910.00,1895.00,2000000,3820000000.00,61000\n";

constexpr std::string_view kDividends = "symbol,annual_dividend_per_share\nTCS,115.00\nINFY,43.00\n";

constexpr std::string_view kSensors =
    "timestamp,device_id,metric,value,unit\n"
    "2025-01-03T08:00:00Z,boiler-12,temperature_c,72.4,C\n"
    "2025-01-03T08:05:00Z,boiler-12,temperature_c,72.9,C\n"
    "2025-01-03T08:10:00Z,boiler-12,temperature_c,96.5,C\n"
    "2025-01-03T08:15:00Z,boiler-12,temperature_c,73.1,C\n"
    "2025-01-03T08:20:00Z,boiler-12,temperature_c,41.0,C\n"
    "2025-01-03T08:00:00Z,pump-3,flow_lpm,14.2,L/min\n";

hitl::ed25519::Seed seed_of(unsigned char b) {
    hitl::ed25519::Seed s{};
    s.fill(static_cast<std::byte>(b));
    return s;
}

Decimal dec(std::string_view text) {
    const std::optional<Decimal> d = Decimal::parse(text);
    EXPECT_TRUE(d.has_value());
    return d.value_or(Decimal{});
}

/// One engine, one store, one ledger shared by every workflow under test.
struct Plumbing {
    storage::lsm::MemoryFileSystem fs;
    saga::ManualClock clock{1'000};
    saga::SagaRegistry registry;
    std::unique_ptr<ledger::AuditLedger> audit;
    std::unique_ptr<saga::SagaEngine> engine;
    std::map<std::string, std::string> store;
    adapters::nse::SectorMap sectors;
    adapters::nse::NseBhavcopyAdapter nse{sectors};
    adapters::sensor::SensorReadingAdapter sensor;

    Plumbing() {
        ledger::LedgerOptions lo;
        lo.checkpoint_every = 1;
        const std::error_code ec = ledger::AuditLedger::open(
            &fs, seed_of(5), lo, [this] { return static_cast<std::int64_t>(clock.now_ms()); }, audit);
        EXPECT_FALSE(ec) << ec.message();
    }

    void add(std::string name, const adapters::Adapter* adapter, ComputeFn compute) {
        ComputedMetricWorkflowConfig config;
        config.name = std::move(name);
        config.adapter = adapter;
        config.compute = std::move(compute);
        config.store = [this](std::string_view key, const MetricResult& m) {
            store[std::string(key)] = m.value;
            return std::error_code{};
        };
        config.audit = audit.get();
        EXPECT_FALSE(registry.add(build_computed_metric_workflow(std::move(config))));
    }

    void open() {
        saga::SagaEngineOptions options;
        options.key_secret = std::vector<std::byte>(32, std::byte{3});
        const std::error_code ec = saga::SagaEngine::open(fs, registry, clock, std::move(options), engine);
        ASSERT_FALSE(ec) << ec.message();
    }

    bool drive() {
        for (int i = 0; i < 1000; ++i) {
            if (engine->run_until_idle()) {
                return false;
            }
            const std::optional<std::uint64_t> wake = engine->next_wakeup();
            if (!wake) {
                return true;
            }
            clock.set(*wake);
        }
        return false;
    }

    const saga::SagaInstance* run(const std::string& id, const std::string& workflow, std::string_view raw,
                                  std::string_view source) {
        EXPECT_FALSE(engine->start(id, workflow, SagaData{{"raw", std::string(raw)}, {"source", std::string(source)}}));
        EXPECT_TRUE(drive());
        return engine->find(id);
    }
};

DividendTable dividends() {
    Issues issues;
    DividendTable table = parse_dividends(kDividends, "dividends.csv", issues);
    EXPECT_TRUE(issues.empty());
    return table;
}

TEST(Dividends, ParsesExactPaise) {
    EXPECT_EQ(dividends().at("TCS"), 11500);
    EXPECT_EQ(dividends().at("INFY"), 4300);
}

TEST(Dividends, BadRowsBecomeIssuesAndAreSkipped) {
    Issues issues;
    const DividendTable t = parse_dividends("symbol,annual_dividend_per_share\nTCS,1.005\n,5\nINFY,-1\nWIPRO,2.50\nWIPRO,3\n",
                                            "d.csv", issues);
    EXPECT_EQ(t.size(), 1u);
    EXPECT_EQ(t.at("WIPRO"), 250);
    EXPECT_EQ(issues.size(), 4u);
}

TEST(Dividends, MissingColumnIsUnknownLayout) {
    Issues issues;
    const DividendTable t = parse_dividends("symbol,amount\nTCS,1\n", "d.csv", issues);
    EXPECT_TRUE(t.empty());
    ASSERT_EQ(issues.size(), 1u);
    EXPECT_EQ(issues[0].code, "unknown_layout");
}

TEST(Metrics, BothSourcesRunThroughTheSamePlumbing) {
    Plumbing p;
    p.add("nse_dividend_yield", &p.nse, dividend_yield_bps("TCS", dividends()));
    p.add("sensor_anomalies", &p.sensor, sensor_anomaly_count("temperature_c", dec("50"), dec("90")));
    p.open();

    const saga::SagaInstance* nse = p.run("nse-1", "nse_dividend_yield", kBhavcopy, "bhav.csv");
    const saga::SagaInstance* sensor = p.run("sensor-1", "sensor_anomalies", kSensors, "sensors.csv");
    ASSERT_NE(nse, nullptr);
    ASSERT_NE(sensor, nullptr);
    EXPECT_EQ(nse->status, saga::SagaStatus::completed);
    EXPECT_EQ(sensor->status, saga::SagaStatus::completed);

    // 115.00 / 4120.00 = 2.7912% -> 279 bps (floor).
    EXPECT_EQ(nse->data.at("metric_name"), "dividend_yield_bps_TCS");
    EXPECT_EQ(nse->data.at("metric_value"), "279");
    // 96.5 and 41.0 are outside [50, 90]; the pump-3 flow reading is a different metric.
    EXPECT_EQ(sensor->data.at("metric_name"), "anomaly_count_temperature_c");
    EXPECT_EQ(sensor->data.at("metric_value"), "2");

    EXPECT_EQ(p.store.at("bhav.csv/dividend_yield_bps_TCS"), "279");
    EXPECT_EQ(p.store.at("sensors.csv/anomaly_count_temperature_c"), "2");

    ASSERT_EQ(p.audit->size(), 2u);
    EXPECT_EQ(p.audit->entry(0)->action, "metric.computed");
    EXPECT_EQ(p.audit->entry(0)->target, "dividend_yield_bps_TCS");
    EXPECT_EQ(p.audit->entry(1)->target, "anomaly_count_temperature_c");
    EXPECT_EQ(p.audit->entry(1)->outcome, "2");
    EXPECT_TRUE(p.audit->verify().ok);
}

TEST(Metrics, SymbolWithoutDividendFailsTheWorkflowAndStoresNothing) {
    Plumbing p;
    p.add("nse_dividend_yield", &p.nse, dividend_yield_bps("RELIANCE", dividends()));
    p.open();
    const saga::SagaInstance* run = p.run("nse-1", "nse_dividend_yield", kBhavcopy, "bhav.csv");
    ASSERT_NE(run, nullptr);
    EXPECT_EQ(run->status, saga::SagaStatus::compensated);
    EXPECT_TRUE(p.store.empty());
    EXPECT_EQ(p.audit->size(), 0u);
}

TEST(Metrics, SymbolMissingFromBhavcopyFailsTheWorkflow) {
    Plumbing p;
    DividendTable table = dividends();
    table["WIPRO"] = 100;
    p.add("nse_dividend_yield", &p.nse, dividend_yield_bps("WIPRO", std::move(table)));
    p.open();
    const saga::SagaInstance* run = p.run("nse-1", "nse_dividend_yield", kBhavcopy, "bhav.csv");
    ASSERT_NE(run, nullptr);
    EXPECT_EQ(run->status, saga::SagaStatus::compensated);
    EXPECT_TRUE(p.store.empty());
}

TEST(Metrics, ValidateGateRefusesASensorBatchWithABadRow) {
    Plumbing p;
    p.add("sensor_anomalies", &p.sensor, sensor_anomaly_count("temperature_c", dec("50"), dec("90")));
    p.open();
    const std::string raw = std::string(kSensors) + "2025-01-03T08:25:00Z,boiler-12,temperature_c,hot,C\n";
    const saga::SagaInstance* run = p.run("sensor-1", "sensor_anomalies", raw, "sensors.csv");
    ASSERT_NE(run, nullptr);
    EXPECT_EQ(run->status, saga::SagaStatus::compensated);
    EXPECT_TRUE(p.store.empty());
}

TEST(Metrics, UnknownSensorMetricFailsTheWorkflow) {
    Plumbing p;
    p.add("sensor_anomalies", &p.sensor, sensor_anomaly_count("pressure_kpa", dec("0"), dec("1")));
    p.open();
    const saga::SagaInstance* run = p.run("sensor-1", "sensor_anomalies", kSensors, "sensors.csv");
    ASSERT_NE(run, nullptr);
    EXPECT_EQ(run->status, saga::SagaStatus::compensated);
}

TEST(Metrics, ThresholdsAreInclusive) {
    const ComputeFn fn = sensor_anomaly_count("temperature_c", dec("41.0"), dec("96.5"));
    const adapters::sensor::SensorReadingAdapter adapter;
    const adapters::IngestResult r = adapter.ingest(kSensors, "s.csv");
    const std::optional<MetricResult> m = fn(r.records);
    ASSERT_TRUE(m.has_value());
    EXPECT_EQ(m->value, "0");
}

}  // namespace
}  // namespace blackbox::workflow
