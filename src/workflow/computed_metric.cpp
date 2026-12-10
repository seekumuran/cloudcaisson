#include "blackbox/workflow/computed_metric.hpp"

#include <memory>
#include <utility>

namespace blackbox::workflow {

namespace {

using adapters::IngestResult;
using saga::SagaData;
using saga::SagaDefinition;
using saga::SagaStep;
using saga::StepContext;
using saga::StepOutcome;

std::string_view get(const SagaData& data, std::string_view key) {
    const auto it = data.find(key);
    return it == data.end() ? std::string_view{} : std::string_view(it->second);
}

/// Shared, immutable configuration every step closes over; kept alive by shared_ptr so the
/// SagaDefinition's StepFns can outlive `config`'s original scope.
struct Shared {
    explicit Shared(ComputedMetricWorkflowConfig c) : config(std::move(c)) {}
    ComputedMetricWorkflowConfig config;
};

IngestResult run_ingest(const Shared& shared, const StepContext& ctx) {
    return shared.config.adapter->ingest(get(ctx.data, "raw"), get(ctx.data, "source"));
}

StepOutcome ingest_step(const std::shared_ptr<Shared>& shared, const StepContext& ctx) {
    const IngestResult result = run_ingest(*shared, ctx);
    if (result.records.empty()) {
        return StepOutcome::fatal("ingest produced no records for source \"" + std::string(get(ctx.data, "source")) +
                                  "\"");
    }
    SagaData writes;
    writes["row_count"] = std::to_string(result.records.size());
    return StepOutcome::ok(std::move(writes));
}

StepOutcome validate_step(const std::shared_ptr<Shared>& shared, const StepContext& ctx) {
    const IngestResult result = run_ingest(*shared, ctx);
    if (!result.ok()) {
        std::string reason = "validation refused batch: " + std::to_string(result.issues.size()) + " issue(s)";
        for (const auto& issue : result.issues) {
            if (issue.severity == adapters::Severity::error) {
                reason += "; " + adapters::to_string(issue);
                break;
            }
        }
        return StepOutcome::fatal(std::move(reason));
    }
    return StepOutcome::ok();
}

StepOutcome compute_step(const std::shared_ptr<Shared>& shared, const StepContext& ctx) {
    const IngestResult result = run_ingest(*shared, ctx);
    const std::optional<MetricResult> metric = shared->config.compute(result.records);
    if (!metric) {
        return StepOutcome::fatal("compute could not derive a metric from source \"" +
                                  std::string(get(ctx.data, "source")) + "\"");
    }
    SagaData writes;
    writes["metric_name"] = metric->name;
    writes["metric_value"] = metric->value;
    return StepOutcome::ok(std::move(writes));
}

StepOutcome store_step(const std::shared_ptr<Shared>& shared, const StepContext& ctx) {
    MetricResult metric;
    metric.name = std::string(get(ctx.data, "metric_name"));
    metric.value = std::string(get(ctx.data, "metric_value"));
    const std::string key = std::string(get(ctx.data, "source")) + "/" + metric.name;

    if (const std::error_code ec = shared->config.store(key, metric)) {
        return StepOutcome::retryable("store failed: " + ec.message());
    }

    if (shared->config.audit != nullptr) {
        ledger::Entry entry;
        entry.kind = ledger::EntryKind::workflow_transition;
        entry.source = "bb-workflow";
        entry.actor = std::string(ctx.saga_id);
        entry.action = "metric.computed";
        entry.target = metric.name;
        entry.outcome = metric.value;
        entry.details["source"] = std::string(get(ctx.data, "source"));
        entry.details["row_count"] = std::string(get(ctx.data, "row_count"));
        if (const std::error_code ec = shared->config.audit->append(std::move(entry))) {
            return StepOutcome::retryable("audit append failed: " + ec.message());
        }
    }
    return StepOutcome::ok();
}

SagaStep make_step(const std::shared_ptr<Shared>& shared, std::string name,
                   StepOutcome (*fn)(const std::shared_ptr<Shared>&, const StepContext&)) {
    SagaStep step;
    step.name = std::move(name);
    step.retry = shared->config.retry;
    step.action = [shared, fn](const StepContext& ctx) { return fn(shared, ctx); };
    return step;
}

}  // namespace

SagaDefinition build_computed_metric_workflow(ComputedMetricWorkflowConfig config) {
    auto shared = std::make_shared<Shared>(std::move(config));

    SagaDefinition def;
    def.name = shared->config.name;
    def.steps.push_back(make_step(shared, "ingest", ingest_step));
    def.steps.push_back(make_step(shared, "validate", validate_step));
    def.steps.push_back(make_step(shared, "compute", compute_step));
    def.steps.push_back(make_step(shared, "store", store_step));
    return def;
}

}  // namespace blackbox::workflow
