// bb-workflow ComputedMetricWorkflow: one saga definition, parameterized by Adapter + metric +
// store, instantiated twice with sources that share nothing but the Adapter interface.

#include "blackbox/workflow/computed_metric.hpp"

#include "blackbox/adapters/nse_source.hpp"
#include "blackbox/adapters/sensor.hpp"
#include "blackbox/ledger/ledger.hpp"
#include "blackbox/saga/engine.hpp"
#include "blackbox/storage/lsm/file_system.hpp"

#include <gtest/gtest.h>

#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace blackbox::workflow {
namespace {

using adapters::Record;
using saga::ManualClock;
using saga::SagaData;
using saga::SagaEngine;
using saga::SagaRegistry;
using storage::lsm::MemoryFileSystem;

bool drive(SagaEngine& engine, ManualClock& clock) {
    for (int i = 0; i < 1000; ++i) {
        if (engine.run_until_idle()) {
            return false;
        }
        const std::optional<std::uint64_t> wake = engine.next_wakeup();
        if (!wake) {
            return true;
        }
        clock.set(*wake);
    }
    return false;
}

hitl::ed25519::Seed seed_of(unsigned char b) {
    hitl::ed25519::Seed s{};
    s.fill(static_cast<std::byte>(b));
    return s;
}

constexpr std::string_view kBhavcopy =
    "TradDt,TckrSymb,SctySrs,ISIN,OpnPric,HghPric,LwPric,ClsPric,LastPric,PrvsClsgPric,TtlTradgVol,TtlTrfVal,"
    "TtlNbOfTxsExctd\n"
    "2025-01-02,TCS,EQ,INE467B01029,100.00,101.50,99.00,100.50,100.50,99.75,1000,100500.00,42\n"
    "2025-01-02,INFY,EQ,INE009A01021,200.00,201.00,198.00,199.00,199.00,200.00,500,99500.00,21\n";

constexpr std::string_view kSensorCsv =
    "timestamp,device_id,metric,value,unit\n"
    "2025-01-03T08:00:00Z,boiler-12,temperature_c,70.0,C\n"
    "2025-01-03T08:05:00Z,boiler-12,temperature_c,74.0,C\n";

constexpr std::string_view kEmptyBhavcopy =
    "TradDt,TckrSymb,SctySrs,ISIN,OpnPric,HghPric,LwPric,ClsPric,LastPric,PrvsClsgPric,TtlTradgVol,TtlTrfVal,"
    "TtlNbOfTxsExctd\n";

/// A trivial key-value "store"; `put` is idempotent.
class FakeStore {
public:
    std::error_code put(std::string_view key, const MetricResult& result) {
        ++calls;
        values[std::string(key)] = result.value;
        return {};
    }
    int calls{0};
    std::map<std::string, std::string> values;
};

MetricResult avg_close(const std::vector<Record>& records) {
    std::int64_t sum = 0;
    for (const Record& r : records) {
        sum += std::get<std::int64_t>(r.at("close_minor"));
    }
    MetricResult m;
    m.name = "avg_close_minor";
    m.value = std::to_string(sum / static_cast<std::int64_t>(records.size()));
    return m;
}

MetricResult avg_temperature(const std::vector<Record>& records) {
    double sum = 0.0;
    for (const Record& r : records) {
        sum += std::stod(std::get<std::string>(r.at("value")));
    }
    MetricResult m;
    m.name = "avg_temperature_c";
    m.value = std::to_string(sum / static_cast<double>(records.size()));
    return m;
}

struct Harness {
    MemoryFileSystem fs;
    ManualClock clock{1'000};
    SagaRegistry registry;
    std::unique_ptr<ledger::AuditLedger> audit;
    std::unique_ptr<SagaEngine> engine;

    Harness() {
        ledger::LedgerOptions lo;
        lo.checkpoint_every = 1;
        const std::error_code ec = ledger::AuditLedger::open(
            &fs, seed_of(7), lo, [this] { return static_cast<std::int64_t>(clock.now_ms()); }, audit);
        EXPECT_FALSE(ec) << ec.message();
    }

    void open(saga::SagaDefinition definition) {
        EXPECT_FALSE(registry.add(std::move(definition)));
        saga::SagaEngineOptions options;
        options.key_secret = std::vector<std::byte>(32, std::byte{9});
        const std::error_code ec = SagaEngine::open(fs, registry, clock, std::move(options), engine);
        ASSERT_FALSE(ec) << ec.message();
    }
};

TEST(ComputedMetricWorkflow, ComputesStoresAndAuditsAverageCloseForNse) {
    adapters::nse::SectorMap sectors;
    const adapters::nse::NseBhavcopyAdapter adapter(sectors);
    FakeStore store;
    Harness h;

    ComputedMetricWorkflowConfig config;
    config.name = "nse_avg_close";
    config.adapter = &adapter;
    config.compute = [](const std::vector<Record>& records) -> std::optional<MetricResult> {
        return records.empty() ? std::optional<MetricResult>{} : avg_close(records);
    };
    config.store = [&store](std::string_view key, const MetricResult& m) { return store.put(key, m); };
    config.audit = h.audit.get();
    h.open(build_computed_metric_workflow(config));

    ASSERT_FALSE(h.engine->start("run-1", "nse_avg_close", SagaData{{"raw", std::string(kBhavcopy)}, {"source", "bhav.csv"}}));
    ASSERT_TRUE(drive(*h.engine, h.clock));

    const saga::SagaInstance* instance = h.engine->find("run-1");
    ASSERT_NE(instance, nullptr);
    EXPECT_EQ(instance->status, saga::SagaStatus::completed);
    EXPECT_EQ(instance->data.at("metric_name"), "avg_close_minor");
    EXPECT_EQ(instance->data.at("metric_value"), "14975");  // (10050 + 19900) / 2 minor units

    EXPECT_EQ(store.values.at("bhav.csv/avg_close_minor"), instance->data.at("metric_value"));
    EXPECT_EQ(h.audit->size(), 1u);
    const std::optional<ledger::Entry> entry = h.audit->entry(0);
    ASSERT_TRUE(entry.has_value());
    EXPECT_EQ(entry->action, "metric.computed");
    EXPECT_EQ(entry->target, "avg_close_minor");
    EXPECT_EQ(entry->outcome, instance->data.at("metric_value"));
}

TEST(ComputedMetricWorkflow, SameDefinitionShapeComputesAverageTemperatureForSensor) {
    const adapters::sensor::SensorReadingAdapter adapter;
    FakeStore store;
    Harness h;

    ComputedMetricWorkflowConfig config;
    config.name = "sensor_avg_temp";
    config.adapter = &adapter;
    config.compute = [](const std::vector<Record>& records) -> std::optional<MetricResult> {
        return records.empty() ? std::optional<MetricResult>{} : avg_temperature(records);
    };
    config.store = [&store](std::string_view key, const MetricResult& m) { return store.put(key, m); };
    config.audit = h.audit.get();
    h.open(build_computed_metric_workflow(config));

    ASSERT_FALSE(
        h.engine->start("run-1", "sensor_avg_temp", SagaData{{"raw", std::string(kSensorCsv)}, {"source", "readings.csv"}}));
    ASSERT_TRUE(drive(*h.engine, h.clock));

    const saga::SagaInstance* instance = h.engine->find("run-1");
    ASSERT_NE(instance, nullptr);
    EXPECT_EQ(instance->status, saga::SagaStatus::completed);
    EXPECT_EQ(instance->data.at("metric_name"), "avg_temperature_c");
    EXPECT_EQ(store.values.at("readings.csv/avg_temperature_c"), instance->data.at("metric_value"));
    EXPECT_EQ(h.audit->size(), 1u);
}

TEST(ComputedMetricWorkflow, IngestStepFailsFatalWhenNoRecords) {
    adapters::nse::SectorMap sectors;
    const adapters::nse::NseBhavcopyAdapter adapter(sectors);
    FakeStore store;
    Harness h;

    ComputedMetricWorkflowConfig config;
    config.name = "empty";
    config.adapter = &adapter;
    config.compute = [](const std::vector<Record>&) -> std::optional<MetricResult> { return std::nullopt; };
    config.store = [&store](std::string_view key, const MetricResult& m) { return store.put(key, m); };
    h.open(build_computed_metric_workflow(config));

    ASSERT_FALSE(
        h.engine->start("run-1", "empty", SagaData{{"raw", std::string(kEmptyBhavcopy)}, {"source", "empty.csv"}}));
    ASSERT_TRUE(drive(*h.engine, h.clock));

    const saga::SagaInstance* instance = h.engine->find("run-1");
    ASSERT_NE(instance, nullptr);
    EXPECT_EQ(instance->status, saga::SagaStatus::compensated);
    EXPECT_EQ(store.calls, 0);
}

TEST(ComputedMetricWorkflow, StoreIsCalledExactlyOnceForACompletedRun) {
    adapters::nse::SectorMap sectors;
    const adapters::nse::NseBhavcopyAdapter adapter(sectors);
    FakeStore store;
    Harness h;

    ComputedMetricWorkflowConfig config;
    config.name = "nse_once";
    config.adapter = &adapter;
    config.compute = [](const std::vector<Record>& records) -> std::optional<MetricResult> {
        return records.empty() ? std::optional<MetricResult>{} : avg_close(records);
    };
    config.store = [&store](std::string_view key, const MetricResult& m) { return store.put(key, m); };
    config.audit = h.audit.get();
    h.open(build_computed_metric_workflow(config));

    ASSERT_FALSE(h.engine->start("run-1", "nse_once", SagaData{{"raw", std::string(kBhavcopy)}, {"source", "bhav.csv"}}));
    ASSERT_TRUE(drive(*h.engine, h.clock));
    EXPECT_EQ(store.calls, 1);
}

}  // namespace
}  // namespace blackbox::workflow
