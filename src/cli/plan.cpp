// blackbox plan: topology -> validated contracts -> dependency resolution -> node packing.

#include "commands.hpp"
#include "render.hpp"

#include "blackbox/contracts/quantities.hpp"
#include "blackbox/contracts/resolution.hpp"
#include "blackbox/contracts/topology.hpp"

#include <functional>
#include <map>
#include <ostream>

namespace blackbox::cli {

using namespace blackbox::contracts;

namespace {

// A diagnostic together with the document it refers to, for rendering with a snippet.
struct LocatedDiagnostic {
    Diagnostic diagnostic;
    std::string file;
    const std::string* source;
};

std::string join(const std::vector<std::string>& items, std::string_view separator) {
    std::string out;
    for (const std::string& item : items) {
        if (!out.empty()) {
            out += separator;
        }
        out += item;
    }
    return out;
}

std::vector<std::string> envelope_cells(const ResourceEnvelope& e) {
    return {format_cpu(e.cpu_millicores), format_byte_size(e.memory_bytes), format_byte_size(e.vram_bytes),
            std::to_string(e.gpu_devices), format_byte_size(e.nvme_bytes)};
}

std::string node_label(std::size_t index) {
    return "node-" + std::to_string(index + 1);
}

struct PlanState {
    std::string topology_name;
    std::vector<LocatedDiagnostic> diagnostics;
    bool loaded{false};
    bool resolved{false};
    bool packed{false};
    std::optional<std::uint32_t> available_nodes;
    ResourceEnvelope node_capacity;
    ResolutionResult resolution;
    PackingPlan packing;

    [[nodiscard]] bool failed() const {
        for (const LocatedDiagnostic& located : diagnostics) {
            if (located.diagnostic.severity == Severity::error) {
                return true;
            }
        }
        return false;
    }
};

void print_text(const PlanState& state, const Streams& streams) {
    for (const LocatedDiagnostic& located : state.diagnostics) {
        streams.err << format_diagnostic(located.diagnostic, located.file,
                                         located.source != nullptr ? std::string_view(*located.source) : "");
    }
    std::ostream& out = streams.out;
    if (state.resolved) {
        const ResolutionResult& r = state.resolution;
        out << "Topology " << state.topology_name << ": " << r.order.size() << " services in " << r.waves.size()
            << " startup wave" << (r.waves.size() == 1 ? "" : "s") << "\n\nStartup waves:\n";
        Table waves({"WAVE", "SERVICES", "CPU", "MEMORY", "VRAM", "GPUS", "NVME"});
        for (std::size_t w = 0; w < r.waves.size(); ++w) {
            std::vector<std::string> row{std::to_string(w), join(r.waves[w].services, ", ")};
            for (std::string& cell : envelope_cells(r.waves[w].envelope)) {
                row.push_back(std::move(cell));
            }
            waves.add_row(std::move(row));
        }
        waves.print(out);

        out << "\nServices (start order):\n";
        Table services({"SERVICE", "WAVE", "DEPENDS ON", "CPU", "MEMORY", "CPU+DEPS", "MEMORY+DEPS"});
        for (const ResolvedService& s : r.order) {
            services.add_row({s.name, std::to_string(s.wave), s.dependencies.empty() ? "-" : join(s.dependencies, ", "),
                              format_cpu(s.own.cpu_millicores), format_byte_size(s.own.memory_bytes),
                              format_cpu(s.closure.cpu_millicores), format_byte_size(s.closure.memory_bytes)});
        }
        services.print(out);
    }
    if (state.packed) {
        const PackingPlan& p = state.packing;
        out << "\nNodes (each " << format_envelope(state.node_capacity) << "):\n";
        Table nodes({"NODE", "SERVICES", "CPU", "MEMORY", "VRAM", "GPUS", "NVME"});
        for (std::size_t b = 0; b < p.bins.size(); ++b) {
            std::vector<std::string> row{node_label(b), join(p.bins[b].services, ", ")};
            for (std::string& cell : envelope_cells(p.bins[b].used)) {
                row.push_back(std::move(cell));
            }
            nodes.add_row(std::move(row));
        }
        nodes.print(out);
        out << "  required: " << p.bins.size() << " (lower bound " << p.lower_bound << ", available "
            << (state.available_nodes ? std::to_string(*state.available_nodes) : std::string("unlimited")) << ")\n";
        out << "\nTotal demand: " << format_envelope(state.resolution.total) << '\n';
    }

    const std::string subject = state.topology_name.empty() ? std::string("plan") : "plan '" + state.topology_name + "'";
    std::vector<Diagnostic> plain;
    for (const LocatedDiagnostic& located : state.diagnostics) {
        plain.push_back(located.diagnostic);
    }
    if (state.failed()) {
        out << (state.resolved ? "\n" : "") << subject << ": FAILED (" << count_summary(plain) << ")\n";
    } else {
        out << '\n' << subject << ": ok (" << state.resolution.order.size() << " services on " << state.packing.bins.size()
            << " node" << (state.packing.bins.size() == 1 ? "" : "s") << ")\n";
    }
}

void print_json(const PlanState& state, const Streams& streams) {
    JsonWriter json(streams.out);
    json.begin_object();
    json.key("topology").string(state.topology_name);
    json.key("valid").boolean(!state.failed());
    json.key("diagnostics").begin_array();
    for (const LocatedDiagnostic& located : state.diagnostics) {
        write_diagnostic_json(json, located.diagnostic, located.file);
    }
    json.end_array();
    if (state.resolved) {
        const ResolutionResult& r = state.resolution;
        json.key("order").begin_array();
        for (const ResolvedService& s : r.order) {
            json.begin_object();
            json.key("name").string(s.name);
            json.key("wave").number(s.wave);
            json.key("dependencies").begin_array();
            for (const std::string& dependency : s.dependencies) {
                json.string(dependency);
            }
            json.end_array();
            json.key("resources");
            write_envelope_json(json, s.own);
            json.key("closure");
            write_envelope_json(json, s.closure);
            json.end_object();
        }
        json.end_array();
        json.key("waves").begin_array();
        for (const StartupWave& wave : r.waves) {
            json.begin_object();
            json.key("services").begin_array();
            for (const std::string& name : wave.services) {
                json.string(name);
            }
            json.end_array();
            json.key("resources");
            write_envelope_json(json, wave.envelope);
            json.key("cumulative");
            write_envelope_json(json, wave.cumulative);
            json.end_object();
        }
        json.end_array();
        json.key("total");
        write_envelope_json(json, r.total);
    }
    if (state.loaded) {
        json.key("cycles").begin_array();
        for (const DependencyCycle& cycle : state.resolution.cycles) {
            json.begin_object();
            json.key("members").begin_array();
            for (const std::string& member : cycle.members) {
                json.string(member);
            }
            json.end_array();
            json.key("path").begin_array();
            for (const std::string& step : cycle.path) {
                json.string(step);
            }
            json.end_array();
            json.end_object();
        }
        json.end_array();
        json.key("blocked").begin_array();
        for (const std::string& name : state.resolution.blocked) {
            json.string(name);
        }
        json.end_array();
    }
    if (state.packed) {
        const PackingPlan& p = state.packing;
        json.key("nodes").begin_object();
        json.key("capacity");
        write_envelope_json(json, state.node_capacity);
        if (state.available_nodes) {
            json.key("available").number(*state.available_nodes);
        } else {
            json.key("available").null();
        }
        json.key("required").number(p.bins.size());
        json.key("lowerBound").number(p.lower_bound);
        json.key("bins").begin_array();
        for (std::size_t b = 0; b < p.bins.size(); ++b) {
            json.begin_object();
            json.key("name").string(node_label(b));
            json.key("services").begin_array();
            for (const std::string& name : p.bins[b].services) {
                json.string(name);
            }
            json.end_array();
            json.key("used");
            write_envelope_json(json, p.bins[b].used);
            json.end_object();
        }
        json.end_array();
        json.key("unplaced").begin_array();
        for (const std::string& name : p.unplaced) {
            json.string(name);
        }
        json.end_array();
        json.end_object();
    }
    json.end_object();
    json.finish();
}

}  // namespace

int run_plan(const Options& options, const Streams& streams) {
    const std::string& topology_argument = options.positionals.front();
    const Deployment deployment = load_deployment(std::filesystem::path(topology_argument));

    PlanState state;
    for (const Diagnostic& diagnostic : deployment.topology.diagnostics) {
        state.diagnostics.push_back({diagnostic, topology_argument, &deployment.topology.source_text});
    }
    // Contract files and their sources, by service name, for resolver diagnostics.
    std::map<std::string, const LoadedContract*, std::less<>> by_service;
    for (const LoadedContract& loaded : deployment.contracts) {
        const std::string file = display_path(loaded.path);
        for (const Diagnostic& diagnostic : loaded.result.diagnostics) {
            state.diagnostics.push_back({diagnostic, file, &loaded.result.source_text});
        }
        if (loaded.result.contract) {
            by_service.emplace(loaded.result.contract->metadata.name, &loaded);
        }
    }
    if (deployment.topology.topology) {
        state.topology_name = deployment.topology.topology->name;
        state.node_capacity = deployment.topology.topology->nodes.capacity;
        state.available_nodes = deployment.topology.topology->nodes.count;
    }

    if (deployment.ok()) {
        state.loaded = true;
        state.resolution = resolve_dependencies(deployment.services());
        for (const Diagnostic& diagnostic : state.resolution.diagnostics) {
            const std::string service = diagnostic.path.substr(0, diagnostic.path.find('/'));
            const auto it = by_service.find(service);
            if (it != by_service.end()) {
                state.diagnostics.push_back(
                    {diagnostic, display_path(it->second->path), &it->second->result.source_text});
            } else {
                state.diagnostics.push_back({diagnostic, topology_argument, nullptr});
            }
        }
        if (state.resolution.ok()) {
            state.resolved = true;
            state.packing = pack_services(state.resolution, state.node_capacity);
            state.packed = true;
            for (const Diagnostic& diagnostic : state.packing.diagnostics) {
                const std::string service = diagnostic.path.substr(0, diagnostic.path.find('/'));
                const auto it = by_service.find(service);
                state.diagnostics.push_back(
                    {diagnostic, it != by_service.end() ? display_path(it->second->path) : topology_argument, nullptr});
            }
            if (state.available_nodes && state.packing.bins.size() > *state.available_nodes) {
                state.diagnostics.push_back(
                    {Diagnostic{Severity::error, DiagnosticCode::resource_exceeds_capacity, "spec.nodes.count",
                                "the plan needs " + std::to_string(state.packing.bins.size()) +
                                    " nodes but the topology provides " + std::to_string(*state.available_nodes),
                                SourceLocation{}, "raise spec.nodes.count or use larger nodes"},
                     topology_argument, nullptr});
            }
        }
    }

    if (options.format == OutputFormat::json) {
        print_json(state, streams);
    } else {
        print_text(state, streams);
    }
    return state.failed() ? kExitFailure : kExitSuccess;
}

}  // namespace blackbox::cli
