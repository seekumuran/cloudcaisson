// `blackbox metrics demo`: runs one NSE metric and one sensor metric through the identical
// ComputedMetricWorkflow plumbing (ingest -> validate -> compute -> store -> audit) and prints
// both results plus the audit ledger. State is in-memory: nothing is written to disk.

#include "commands.hpp"

#include "blackbox/adapters/nse_source.hpp"
#include "blackbox/adapters/sensor.hpp"
#include "blackbox/ledger/ledger.hpp"
#include "blackbox/saga/engine.hpp"
#include "blackbox/storage/lsm/file_system.hpp"
#include "blackbox/workflow/computed_metric.hpp"
#include "blackbox/workflow/metrics.hpp"

#include <chrono>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace blackbox::cli {

namespace {

constexpr int kFailure = 1;
constexpr int kUsage = 2;

struct MetricsArgs {
    std::string bhavcopy;
    std::string dividends;
    std::string symbol;
    std::string sensor;
    std::string sensor_metric;
    std::string lower;
    std::string upper;
};

int usage(const Streams& streams, const std::string& message) {
    streams.err << "blackbox metrics: " << message << "\nRun 'blackbox help metrics' for usage.\n";
    return kUsage;
}

std::optional<std::string> read_file(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return std::nullopt;
    }
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

/// Idempotent in-memory metric store: a repeated put of the same key overwrites it.
class MetricStore {
public:
    std::error_code put(std::string_view key, const workflow::MetricResult& result) {
        values_[std::string(key)] = result.value;
        return {};
    }
    [[nodiscard]] const std::map<std::string, std::string>& values() const noexcept { return values_; }

private:
    std::map<std::string, std::string> values_;
};

bool drive(saga::SagaEngine& engine, saga::SystemClock& clock) {
    for (int i = 0; i < 10'000; ++i) {
        if (engine.run_until_idle()) {
            return false;
        }
        const std::optional<std::uint64_t> wake = engine.next_wakeup();
        if (!wake) {
            return true;
        }
        const std::uint64_t now = clock.now_ms();
        if (*wake > now) {
            std::this_thread::sleep_for(std::chrono::milliseconds(*wake - now));
        }
    }
    return false;
}

bool report(const saga::SagaEngine& engine, const std::string& id, const std::string& label, const Streams& streams) {
    const saga::SagaInstance* instance = engine.find(id);
    if (instance == nullptr || instance->status != saga::SagaStatus::completed) {
        streams.err << "blackbox metrics: " << label << " workflow did not complete\n";
        return false;
    }
    streams.out << label << ": " << instance->data.at("metric_name") << " = " << instance->data.at("metric_value")
                << "  (" << instance->data.at("row_count") << " rows from " << instance->data.at("source") << ")\n";
    return true;
}

}  // namespace

int run_metrics(std::span<const std::string> args, const Streams& streams) {
    if (args.empty() || args[0] != "demo") {
        return usage(streams, "expected the subcommand 'demo'");
    }
    MetricsArgs a;
    for (std::size_t i = 1; i < args.size(); ++i) {
        std::string* target = nullptr;
        if (args[i] == "--bhavcopy") target = &a.bhavcopy;
        else if (args[i] == "--dividends") target = &a.dividends;
        else if (args[i] == "--symbol") target = &a.symbol;
        else if (args[i] == "--sensor") target = &a.sensor;
        else if (args[i] == "--sensor-metric") target = &a.sensor_metric;
        else if (args[i] == "--lower") target = &a.lower;
        else if (args[i] == "--upper") target = &a.upper;
        if (target == nullptr) {
            return usage(streams, "unknown argument '" + args[i] + "'");
        }
        if (i + 1 >= args.size()) {
            return usage(streams, args[i] + " needs a value");
        }
        *target = args[++i];
    }
    for (const auto& [name, value] : std::map<std::string, const std::string*>{
             {"--bhavcopy", &a.bhavcopy}, {"--dividends", &a.dividends}, {"--symbol", &a.symbol},
             {"--sensor", &a.sensor}, {"--sensor-metric", &a.sensor_metric}, {"--lower", &a.lower},
             {"--upper", &a.upper}}) {
        if (value->empty()) {
            return usage(streams, name + " is required");
        }
    }
    const auto lower = adapters::Decimal::parse(a.lower);
    const auto upper = adapters::Decimal::parse(a.upper);
    if (!lower || !upper) {
        return usage(streams, "--lower and --upper must be decimal numbers");
    }

    std::map<std::string, std::string> files;
    for (const std::string* path : {&a.bhavcopy, &a.dividends, &a.sensor}) {
        const std::optional<std::string> text = read_file(*path);
        if (!text) {
            streams.err << "blackbox metrics: cannot read '" << *path << "'\n";
            return kFailure;
        }
        files[*path] = *text;
    }

    adapters::Issues issues;
    workflow::DividendTable dividends = workflow::parse_dividends(files[a.dividends], a.dividends, issues);
    if (adapters::has_errors(issues)) {
        for (const adapters::Issue& issue : issues) {
            streams.err << adapters::to_string(issue) << '\n';
        }
        return kFailure;
    }

    // Demo-only secrets: fresh per run, never persisted.
    std::random_device rd;
    hitl::ed25519::Seed seed{};
    for (std::byte& b : seed) {
        b = static_cast<std::byte>(rd() & 0xFFU);
    }
    saga::SagaEngineOptions options;
    options.key_secret.resize(32);
    for (std::byte& b : options.key_secret) {
        b = static_cast<std::byte>(rd() & 0xFFU);
    }

    storage::lsm::MemoryFileSystem fs;
    saga::SystemClock clock;
    std::unique_ptr<ledger::AuditLedger> audit;
    ledger::LedgerOptions lo;
    lo.checkpoint_every = 1;
    const auto wall_ms = [] {
        return static_cast<std::int64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
                .count());
    };
    if (const std::error_code ec = ledger::AuditLedger::open(&fs, seed, lo, wall_ms, audit)) {
        streams.err << "blackbox metrics: audit ledger: " << ec.message() << '\n';
        return kFailure;
    }

    adapters::nse::SectorMap sectors;
    const adapters::nse::NseBhavcopyAdapter nse_adapter(sectors);
    const adapters::sensor::SensorReadingAdapter sensor_adapter;
    MetricStore store;
    const auto put = [&store](std::string_view key, const workflow::MetricResult& m) { return store.put(key, m); };

    workflow::ComputedMetricWorkflowConfig nse_config;
    nse_config.name = "nse_dividend_yield";
    nse_config.adapter = &nse_adapter;
    nse_config.compute = workflow::dividend_yield_bps(a.symbol, std::move(dividends));
    nse_config.store = put;
    nse_config.audit = audit.get();

    workflow::ComputedMetricWorkflowConfig sensor_config;
    sensor_config.name = "sensor_anomalies";
    sensor_config.adapter = &sensor_adapter;
    sensor_config.compute = workflow::sensor_anomaly_count(a.sensor_metric, *lower, *upper);
    sensor_config.store = put;
    sensor_config.audit = audit.get();

    saga::SagaRegistry registry;
    if (registry.add(workflow::build_computed_metric_workflow(std::move(nse_config))) ||
        registry.add(workflow::build_computed_metric_workflow(std::move(sensor_config)))) {
        streams.err << "blackbox metrics: cannot register workflows\n";
        return kFailure;
    }
    std::unique_ptr<saga::SagaEngine> engine;
    if (const std::error_code ec = saga::SagaEngine::open(fs, registry, clock, std::move(options), engine)) {
        streams.err << "blackbox metrics: saga engine: " << ec.message() << '\n';
        return kFailure;
    }

    if (engine->start("nse-1", "nse_dividend_yield", {{"raw", files[a.bhavcopy]}, {"source", a.bhavcopy}}) ||
        engine->start("sensor-1", "sensor_anomalies", {{"raw", files[a.sensor]}, {"source", a.sensor}})) {
        streams.err << "blackbox metrics: cannot start workflows\n";
        return kFailure;
    }
    if (!drive(*engine, clock)) {
        streams.err << "blackbox metrics: engine did not go idle\n";
        return kFailure;
    }

    const bool nse_ok = report(*engine, "nse-1", "nse", streams);
    const bool sensor_ok = report(*engine, "sensor-1", "sensor", streams);

    streams.out << "audit ledger (" << audit->size() << " entries):\n";
    for (std::uint64_t i = 0; i < audit->size(); ++i) {
        if (const std::optional<ledger::Entry> e = audit->entry(i)) {
            streams.out << "  #" << i << " " << e->action << " " << e->target << " = " << e->outcome << " [saga "
                        << e->actor << "]\n";
        }
    }
    const ledger::VerificationReport v = audit->verify();
    streams.out << "ledger verification: " << (v.ok ? "ok" : "FAILED: " + v.problem) << '\n';
    return nse_ok && sensor_ok && v.ok ? 0 : kFailure;
}

}  // namespace blackbox::cli
