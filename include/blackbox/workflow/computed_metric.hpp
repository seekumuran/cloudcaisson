#pragma once

// bb-workflow / computed_metric: a durable, idempotent, replayable ingest -> validate ->
// compute -> store (+ audit) saga, generic over *which* Adapter, metric and store target are
// plugged in.
//
// Every step re-derives its result from the saga's own data (the raw bytes and source name
// given at start()) rather than from external mutable state, so it is safe for the engine to
// retry a step, resume it after a crash, or replay its history (saga/replay.hpp).
//
//   ingest    Adapter::ingest(raw, source); records the row count. Fatal if the adapter
//             produced zero records.
//   validate  A stricter governance gate than ingest's per-row leniency: fatal if ingest
//             reported any row-level error.
//   compute   Calls the caller's ComputeFn over the ingested records. Fatal if it returns
//             nullopt.
//   store     Calls the caller's StoreFn (must be idempotent) and, if an AuditLedger is
//             configured, appends one workflow_transition entry recording the metric name,
//             value and source.

#include "blackbox/adapters/source.hpp"
#include "blackbox/ledger/ledger.hpp"
#include "blackbox/saga/saga.hpp"

#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace blackbox::workflow {

/// A computed metric, ready to store: an opaque name and its value, already formatted as the
/// caller wants it persisted/audited.
struct MetricResult {
    std::string name;
    std::string value;
};

/// Derives a metric from the records an Adapter ingested; nullopt means it could not be
/// computed and fails the workflow.
using ComputeFn = std::function<std::optional<MetricResult>(const std::vector<adapters::Record>& records)>;

/// Persists one computed result under `key`. Must be idempotent: the saga's at-least-once
/// execution model may call this more than once for the same logical step.
using StoreFn = std::function<std::error_code(std::string_view key, const MetricResult& result)>;

struct ComputedMetricWorkflowConfig {
    /// The SagaDefinition's name (must be unique in whatever SagaRegistry it is added to).
    std::string name{"computed_metric"};
    /// Must outlive every saga run under this definition.
    const adapters::Adapter* adapter{nullptr};
    ComputeFn compute;
    StoreFn store;
    /// Optional: when set, the store step appends one audit entry per successful run. Must
    /// outlive every saga run under this definition.
    ledger::AuditLedger* audit{nullptr};
    saga::RetryPolicy retry{};
};

/// Builds the 4-step SagaDefinition described above. Start it with SagaData holding at least
/// "raw" (the bytes to ingest) and "source" (how they are named in Issues); the saga adds
/// "row_count", "metric_name" and "metric_value" as it progresses.
[[nodiscard]] saga::SagaDefinition build_computed_metric_workflow(ComputedMetricWorkflowConfig config);

}  // namespace blackbox::workflow
