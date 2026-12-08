#include "blackbox/contracts/resolution.hpp"

#include "blackbox/contracts/dependency_graph.hpp"
#include "blackbox/contracts/quantities.hpp"
#include "text.hpp"

#include <algorithm>
#include <array>
#include <iterator>
#include <limits>
#include <optional>
#include <string_view>
#include <utility>

namespace blackbox::contracts {

namespace {

constexpr std::uint64_t kMax = std::numeric_limits<std::uint64_t>::max();
constexpr std::size_t kDimensions = 5;
constexpr std::array<std::string_view, kDimensions> kDimensionNames{"cpu", "memory", "vram", "gpus", "nvme"};

std::uint64_t saturating_add(std::uint64_t a, std::uint64_t b) noexcept {
    return b > kMax - a ? kMax : a + b;
}

std::uint64_t saturating_mul(std::uint64_t a, std::uint64_t b) noexcept {
    return (a != 0 && b > kMax / a) ? kMax : a * b;
}

std::array<std::uint64_t, kDimensions> dimensions(const ResourceEnvelope& e) noexcept {
    return {e.cpu_millicores, e.memory_bytes, e.vram_bytes, e.gpu_devices, e.nvme_bytes};
}

std::string format_dimension(std::size_t dimension, std::uint64_t value) {
    switch (dimension) {
        case 0:
            return value % 1000 == 0 ? std::to_string(value / 1000) : std::to_string(value) + "m";
        case 3:
            return std::to_string(value);
        default:
            return format_byte_size(value);
    }
}

std::string in_quotes(std::string_view text) {
    return "'" + std::string(text) + "'";
}

std::string service_path(std::string_view service, std::string_view path) {
    return std::string(service) + "/" + std::string(path);
}

std::string dependency_path(std::string_view service, std::size_t entry) {
    return service_path(service, "spec.dependencies[" + std::to_string(entry) + "]");
}

std::string join_arrow(const std::vector<std::string>& names) {
    std::string out;
    for (const std::string& name : names) {
        if (!out.empty()) {
            out += " -> ";
        }
        out += name;
    }
    return out;
}

std::string join_comma(const std::vector<std::string>& names) {
    std::string out;
    for (const std::string& name : names) {
        if (!out.empty()) {
            out += ", ";
        }
        out += in_quotes(name);
    }
    return out;
}

// A resolved edge: the declaring service's dependency entry index and target node.
struct Edge {
    std::size_t target;
    std::size_t entry;
};

}  // namespace

ResourceEnvelope& ResourceEnvelope::operator+=(const ResourceEnvelope& other) noexcept {
    cpu_millicores = saturating_add(cpu_millicores, other.cpu_millicores);
    memory_bytes = saturating_add(memory_bytes, other.memory_bytes);
    vram_bytes = saturating_add(vram_bytes, other.vram_bytes);
    gpu_devices = saturating_add(gpu_devices, other.gpu_devices);
    nvme_bytes = saturating_add(nvme_bytes, other.nvme_bytes);
    return *this;
}

bool ResourceEnvelope::fits_within(const ResourceEnvelope& capacity) const noexcept {
    const auto need = dimensions(*this);
    const auto have = dimensions(capacity);
    for (std::size_t d = 0; d < kDimensions; ++d) {
        if (need[d] > have[d]) {
            return false;
        }
    }
    return true;
}

std::string ResourceEnvelope::to_string() const {
    const auto values = dimensions(*this);
    std::string out;
    for (std::size_t d = 0; d < kDimensions; ++d) {
        if (d > 0) {
            out += ' ';
        }
        out += kDimensionNames[d];
        out += '=';
        out += format_dimension(d, values[d]);
    }
    return out;
}

ResourceEnvelope component_max(const ResourceEnvelope& a, const ResourceEnvelope& b) noexcept {
    return ResourceEnvelope{std::max(a.cpu_millicores, b.cpu_millicores), std::max(a.memory_bytes, b.memory_bytes),
                            std::max(a.vram_bytes, b.vram_bytes), std::max(a.gpu_devices, b.gpu_devices),
                            std::max(a.nvme_bytes, b.nvme_bytes)};
}

ResourceEnvelope envelope_of(const ServiceContract& contract) noexcept {
    ResourceEnvelope envelope;
    envelope.cpu_millicores = contract.resources.cpu.millicores;
    envelope.memory_bytes = contract.resources.memory.bytes;
    if (contract.resources.vram) {
        envelope.vram_bytes = saturating_mul(contract.resources.vram->bytes_per_device, contract.resources.vram->devices);
        envelope.gpu_devices = contract.resources.vram->devices;
    }
    for (const NvmeVolume& volume : contract.resources.nvme) {
        envelope.nvme_bytes = saturating_add(envelope.nvme_bytes, volume.capacity_bytes);
    }
    return envelope;
}

ResolutionResult resolve_dependencies(std::span<const ServiceContract> contracts) {
    ResolutionResult result;
    auto report = [&result](Severity severity, DiagnosticCode code, std::string path, SourceLocation location,
                            std::string message, std::string hint = {}) {
        result.diagnostics.push_back(
            Diagnostic{severity, code, std::move(path), std::move(message), location, std::move(hint)});
    };

    // 1. Services as dense node indices in name order, so every later step is independent
    //    of the order in which contracts were supplied.
    std::vector<const ServiceContract*> by_name;
    by_name.reserve(contracts.size());
    for (const ServiceContract& contract : contracts) {
        by_name.push_back(&contract);
    }
    std::stable_sort(by_name.begin(), by_name.end(), [](const ServiceContract* a, const ServiceContract* b) {
        return a->metadata.name < b->metadata.name;
    });
    std::vector<const ServiceContract*> services;
    for (const ServiceContract* contract : by_name) {
        if (!services.empty() && services.back()->metadata.name == contract->metadata.name) {
            report(Severity::error, DiagnosticCode::duplicate_entry, service_path(contract->metadata.name, "metadata.name"),
                   SourceLocation{}, "service name " + in_quotes(contract->metadata.name) +
                                         " is declared by more than one contract",
                   "every contract in a deployment needs a unique metadata.name");
            continue;
        }
        services.push_back(contract);
    }
    const std::size_t n = services.size();
    std::vector<std::string_view> names;
    names.reserve(n);
    for (const ServiceContract* service : services) {
        names.push_back(service->metadata.name);
    }
    auto find_service = [&names](std::string_view name) -> std::optional<std::size_t> {
        const auto it = std::lower_bound(names.begin(), names.end(), name);
        if (it == names.end() || *it != name) {
            return std::nullopt;
        }
        return static_cast<std::size_t>(it - names.begin());
    };

    // 2. Dependency edges: u -> v means "u depends on v".
    std::vector<std::vector<Edge>> edges(n);
    graph::AdjacencyList depends_on(n);
    for (std::size_t u = 0; u < n; ++u) {
        const auto& declared = services[u]->dependencies;
        for (std::size_t k = 0; k < declared.size(); ++k) {
            const Dependency& dependency = declared[k];
            if (const auto target = find_service(dependency.service)) {
                edges[u].push_back(Edge{*target, k});
                depends_on[u].push_back(*target);
                continue;
            }
            if (dependency.optional) {
                report(Severity::warning, DiagnosticCode::ineffective_setting, dependency_path(names[u], k),
                       dependency.location,
                       "optional dependency " + in_quotes(dependency.service) +
                           " is not part of this deployment and is ignored");
                continue;
            }
            std::string hint = "add a contract for " + in_quotes(dependency.service) + " or mark the dependency optional";
            if (const auto suggestion = detail::closest_match(dependency.service, names)) {
                hint = "did you mean " + in_quotes(*suggestion) + "?";
            }
            report(Severity::error, DiagnosticCode::unresolved_reference, dependency_path(names[u], k),
                   dependency.location,
                   in_quotes(names[u]) + " depends on " + in_quotes(dependency.service) +
                       ", which is not part of this deployment",
                   std::move(hint));
        }
        std::sort(depends_on[u].begin(), depends_on[u].end());
        depends_on[u].erase(std::unique(depends_on[u].begin(), depends_on[u].end()), depends_on[u].end());
    }
    auto entry_for = [&](std::size_t from, std::size_t to) -> const Edge& {
        return *std::find_if(edges[from].begin(), edges[from].end(), [to](const Edge& e) { return e.target == to; });
    };

    // 3. Circular dependencies: Tarjan SCC; a component is cyclic if it has more than one
    //    member or a self-loop.
    std::vector<bool> cyclic(n, false);
    std::vector<std::vector<std::size_t>> cyclic_components;
    for (auto& component : graph::strongly_connected_components(depends_on)) {
        if (component.size() > 1 || graph::has_self_loop(depends_on, component.front())) {
            for (const std::size_t member : component) {
                cyclic[member] = true;
            }
            cyclic_components.push_back(std::move(component));
        }
    }
    std::sort(cyclic_components.begin(), cyclic_components.end(),
              [](const auto& a, const auto& b) { return a.front() < b.front(); });
    for (const auto& component : cyclic_components) {
        const std::size_t start = component.front();
        const std::vector<std::size_t> path = graph::shortest_cycle_through(depends_on, start);
        DependencyCycle cycle;
        for (const std::size_t member : component) {
            cycle.members.emplace_back(names[member]);
        }
        for (const std::size_t node : path) {
            cycle.path.emplace_back(names[node]);
        }
        const Edge& first_edge = entry_for(start, path[1]);
        const Dependency& entry = services[start]->dependencies[first_edge.entry];
        const bool self_loop = path.size() == 2;
        std::string message = self_loop ? in_quotes(names[start]) + " depends on itself"
                                        : "circular dependency: " + join_arrow(cycle.path);
        if (!self_loop && cycle.members.size() > path.size() - 1) {
            message += " (cycle group: " + join_comma(cycle.members) + ")";
        }
        report(Severity::error, DiagnosticCode::dependency_cycle, dependency_path(names[start], first_edge.entry),
               entry.location, std::move(message),
               "remove or reverse one of these dependencies; services in a cycle can never become ready");
        result.cycles.push_back(std::move(cycle));
    }

    // 4. Start order: Kahn's algorithm over "v must start before u" edges.
    graph::AdjacencyList start_before(n);
    for (std::size_t u = 0; u < n; ++u) {
        for (const std::size_t v : depends_on[u]) {
            start_before[v].push_back(u);
        }
    }
    const graph::TopologicalSort topo = graph::topological_sort(start_before);
    std::vector<bool> unsorted(n, false);
    for (const std::size_t u : topo.unsorted) {
        unsorted[u] = true;
    }
    for (const std::size_t u : topo.unsorted) {
        if (cyclic[u]) {
            continue;
        }
        // Not on a cycle itself: name the first declared dependency that cannot start.
        const Edge* culprit = nullptr;
        for (const Edge& edge : edges[u]) {
            if (unsorted[edge.target]) {
                culprit = &edge;
                break;
            }
        }
        result.blocked.emplace_back(names[u]);
        // Kahn leaves a node unsorted only if some predecessor is unsorted, so a culprit
        // always exists; the fallback keeps the report well-formed regardless.
        if (culprit == nullptr) {
            report(Severity::error, DiagnosticCode::dependency_cycle, service_path(names[u], "spec.dependencies"),
                   SourceLocation{}, in_quotes(names[u]) + " cannot be scheduled because of a dependency cycle");
            continue;
        }
        report(Severity::error, DiagnosticCode::dependency_cycle, dependency_path(names[u], culprit->entry),
               services[u]->dependencies[culprit->entry].location,
               in_quotes(names[u]) + " cannot be scheduled because it depends on " +
                   in_quotes(names[culprit->target]) + ", which is part of or blocked by a dependency cycle");
    }

    // 5. Resolved services with own and closure envelopes. The closure walks the
    //    transitive dependencies with a per-service stamp so shared dependencies (diamonds)
    //    are counted once.
    std::vector<ResourceEnvelope> own(n);
    for (std::size_t u = 0; u < n; ++u) {
        own[u] = envelope_of(*services[u]);
    }
    std::vector<std::size_t> stamp(n, 0);
    std::vector<std::size_t> pending;
    result.order.reserve(topo.order.size());
    for (std::size_t position = 0; position < topo.order.size(); ++position) {
        const std::size_t u = topo.order[position];
        ResolvedService resolved;
        resolved.name = names[u];
        resolved.wave = topo.depth[u];
        resolved.own = own[u];
        resolved.closure = own[u];
        for (const std::size_t v : depends_on[u]) {
            resolved.dependencies.emplace_back(names[v]);
        }
        const std::size_t mark = position + 1;
        stamp[u] = mark;
        pending.assign(depends_on[u].begin(), depends_on[u].end());
        while (!pending.empty()) {
            const std::size_t v = pending.back();
            pending.pop_back();
            if (stamp[v] == mark) {
                continue;
            }
            stamp[v] = mark;
            resolved.closure += own[v];
            pending.insert(pending.end(), depends_on[v].begin(), depends_on[v].end());
        }
        result.total += own[u];
        result.order.push_back(std::move(resolved));
    }

    // 6. Startup waves.
    for (const ResolvedService& service : result.order) {
        if (service.wave >= result.waves.size()) {
            result.waves.resize(service.wave + 1);
        }
        result.waves[service.wave].services.push_back(service.name);
        result.waves[service.wave].envelope += service.own;
    }
    ResourceEnvelope running;
    for (StartupWave& wave : result.waves) {
        std::sort(wave.services.begin(), wave.services.end());
        running += wave.envelope;
        wave.cumulative = running;
    }
    return result;
}

PackingPlan pack_services(const ResolutionResult& resolution, const ResourceEnvelope& node_capacity) {
    PackingPlan plan;
    const auto capacity = dimensions(node_capacity);

    struct Item {
        const ResolvedService* service;
        double dominant_share;
    };
    std::vector<Item> items;
    items.reserve(resolution.order.size());
    for (const ResolvedService& service : resolution.order) {
        const auto need = dimensions(service.own);
        if (!service.own.fits_within(node_capacity)) {
            std::string shortfall;
            for (std::size_t d = 0; d < kDimensions; ++d) {
                if (need[d] > capacity[d]) {
                    if (!shortfall.empty()) {
                        shortfall += ", ";
                    }
                    shortfall += std::string(kDimensionNames[d]) + " " + format_dimension(d, need[d]) + " > " +
                                 format_dimension(d, capacity[d]);
                }
            }
            plan.unplaced.push_back(service.name);
            plan.diagnostics.push_back(Diagnostic{
                Severity::error, DiagnosticCode::resource_exceeds_capacity, service_path(service.name, "spec.resources"),
                "service " + in_quotes(service.name) + " does not fit on an empty node (" + shortfall + ")",
                SourceLocation{}, "use larger nodes or reduce the service's resource requests"});
            continue;
        }
        double share = 0.0;
        for (std::size_t d = 0; d < kDimensions; ++d) {
            if (capacity[d] != 0) {
                share = std::max(share, static_cast<double>(need[d]) / static_cast<double>(capacity[d]));
            }
        }
        items.push_back(Item{&service, share});
    }
    std::sort(plan.unplaced.begin(), plan.unplaced.end());
    std::sort(items.begin(), items.end(), [](const Item& a, const Item& b) {
        if (a.dominant_share != b.dominant_share) {
            return a.dominant_share > b.dominant_share;
        }
        return a.service->name < b.service->name;
    });

    ResourceEnvelope placed_total;
    for (const Item& item : items) {
        const ResourceEnvelope& need = item.service->own;
        placed_total += need;
        auto bin = std::find_if(plan.bins.begin(), plan.bins.end(),
                                [&](const NodeBin& b) { return (b.used + need).fits_within(node_capacity); });
        if (bin == plan.bins.end()) {
            plan.bins.emplace_back();
            bin = std::prev(plan.bins.end());
        }
        bin->services.push_back(item.service->name);
        bin->used += need;
    }

    const auto totals = dimensions(placed_total);
    for (std::size_t d = 0; d < kDimensions; ++d) {
        if (capacity[d] != 0) {
            const std::uint64_t bins = totals[d] / capacity[d] + (totals[d] % capacity[d] != 0 ? 1 : 0);
            plan.lower_bound = std::max(plan.lower_bound, static_cast<std::size_t>(bins));
        }
    }
    if (!items.empty()) {
        plan.lower_bound = std::max<std::size_t>(plan.lower_bound, 1);
    }
    return plan;
}

}  // namespace blackbox::contracts
