#pragma once

// Deployment-level resolution of a set of Service Contracts: dependency ordering
// (Kahn), circular dependency detection (Tarjan SCC), resource envelopes, and
// deterministic first-fit-decreasing bin packing onto uniform nodes.
//
// Diagnostics produced here refer to a service rather than a single document, so their
// path is "<service>/<schema path>", e.g. "inference-gateway/spec.dependencies[1]". The
// location (when known) is relative to that service's own contract source.

#include "blackbox/contracts/contract.hpp"
#include "blackbox/contracts/diagnostic.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace blackbox::contracts {

/// Resource demand along every schedulable dimension. Arithmetic saturates at
/// UINT64_MAX instead of wrapping.
struct ResourceEnvelope {
    std::uint64_t cpu_millicores{0};
    std::uint64_t memory_bytes{0};
    std::uint64_t vram_bytes{0};   ///< Total across devices (bytes per device x devices).
    std::uint64_t gpu_devices{0};
    std::uint64_t nvme_bytes{0};   ///< Sum of all NVMe volume capacities.

    ResourceEnvelope& operator+=(const ResourceEnvelope& other) noexcept;
    friend ResourceEnvelope operator+(ResourceEnvelope lhs, const ResourceEnvelope& rhs) noexcept {
        lhs += rhs;
        return lhs;
    }

    /// True when every dimension is <= the corresponding dimension of `capacity`.
    [[nodiscard]] bool fits_within(const ResourceEnvelope& capacity) const noexcept;

    /// e.g. "cpu=2500m memory=16GiB vram=48GiB gpus=2 nvme=2TiB".
    [[nodiscard]] std::string to_string() const;

    friend bool operator==(const ResourceEnvelope&, const ResourceEnvelope&) noexcept = default;
};

/// Component-wise maximum.
[[nodiscard]] ResourceEnvelope component_max(const ResourceEnvelope& a, const ResourceEnvelope& b) noexcept;

/// The resources a single contract requests.
[[nodiscard]] ResourceEnvelope envelope_of(const ServiceContract& contract) noexcept;

struct ResolvedService {
    std::string name;
    std::size_t wave{0};                    ///< Longest dependency chain below this service; 0 = no dependencies.
    std::vector<std::string> dependencies;  ///< Direct dependencies present in the deployment, sorted.
    ResourceEnvelope own;                   ///< This service alone.
    ResourceEnvelope closure;               ///< This service plus all transitive dependencies, each counted once.
};

/// Services that can start concurrently: all of their dependencies are in earlier waves.
struct StartupWave {
    std::vector<std::string> services;  ///< Sorted by name.
    ResourceEnvelope envelope;          ///< Demand admitted by this wave.
    ResourceEnvelope cumulative;        ///< Demand of this wave and all earlier waves.
};

struct DependencyCycle {
    std::vector<std::string> members;  ///< The strongly connected component, sorted by name.
    std::vector<std::string> path;     ///< A shortest concrete cycle from the first member: [a, b, ..., a].
};

struct ResolutionResult {
    std::vector<ResolvedService> order;  ///< Start order: dependencies first, ties broken by name.
    std::vector<StartupWave> waves;
    std::vector<DependencyCycle> cycles;  ///< Ordered by first member.
    std::vector<std::string> blocked;     ///< Not in a cycle but depend on one (transitively). Sorted.
    ResourceEnvelope total;               ///< Sum over `order`.
    std::vector<Diagnostic> diagnostics;

    [[nodiscard]] bool ok() const noexcept { return !has_errors(diagnostics); }
};

/// Resolves the dependency graph of a deployment. The result is independent of the order
/// of `contracts`. Errors: duplicate service names, missing non-optional dependencies,
/// dependency cycles (one diagnostic per strongly connected component) and services
/// blocked by a cycle. Missing optional dependencies produce warnings and are ignored.
/// Services that cannot be ordered are omitted from `order` and `waves`.
///
/// Complexity: O((V + E) log V) for ordering and cycle detection, plus O(V * (V + E)) to
/// compute closure envelopes, using O(V + E) memory.
[[nodiscard]] ResolutionResult resolve_dependencies(std::span<const ServiceContract> contracts);

struct NodeBin {
    std::vector<std::string> services;  ///< In placement order.
    ResourceEnvelope used;
};

struct PackingPlan {
    std::vector<NodeBin> bins;
    std::vector<std::string> unplaced;  ///< Services larger than an empty node, sorted.
    std::size_t lower_bound{0};          ///< No packing of the placed services can use fewer nodes.
    std::vector<Diagnostic> diagnostics;
};

/// Packs the resolved services onto identical nodes of `node_capacity` using
/// multi-dimensional First-Fit Decreasing: services are sorted by dominant share
/// (largest fraction of any capacity dimension) descending, then by name, and each goes
/// into the first node with room in every dimension. A capacity of 0 in a dimension means
/// nodes offer none of it. Deterministic for a given resolution and capacity.
[[nodiscard]] PackingPlan pack_services(const ResolutionResult& resolution, const ResourceEnvelope& node_capacity);

}  // namespace blackbox::contracts
