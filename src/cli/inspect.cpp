// blackbox inspect: show a contract with every default applied, or summarize a topology.

#include "commands.hpp"
#include "render.hpp"

#include "blackbox/contracts/quantities.hpp"
#include "blackbox/contracts/resolution.hpp"
#include "blackbox/contracts/topology.hpp"

#include <ostream>
#include <variant>

namespace blackbox::cli {

using namespace blackbox::contracts;

namespace {

void print_diagnostics(const std::vector<Diagnostic>& diagnostics, std::string_view file, std::string_view source,
                       const Streams& streams) {
    for (const Diagnostic& diagnostic : diagnostics) {
        streams.err << format_diagnostic(diagnostic, file, source);
    }
}

std::string describe_probe(const HealthProbe& probe) {
    std::string action;
    if (const auto* http = std::get_if<HttpProbe>(&probe.action)) {
        action = "http GET :" + std::to_string(http->port) + http->path + " expect " + std::to_string(http->expect_status);
    } else if (const auto* tcp = std::get_if<TcpProbe>(&probe.action)) {
        action = "tcp :" + std::to_string(tcp->port);
    } else if (const auto* exec = std::get_if<ExecProbe>(&probe.action)) {
        action = "exec";
        for (const std::string& argument : exec->command) {
            action += ' ';
            action += argument.find_first_of(" \t\n") == std::string::npos ? argument : "'" + argument + "'";
        }
    }
    return action + "; delay " + format_duration(probe.initial_delay) + ", period " + format_duration(probe.period) +
           ", timeout " + format_duration(probe.timeout) + ", failure " + std::to_string(probe.failure_threshold) +
           ", success " + std::to_string(probe.success_threshold);
}

void print_contract_text(const ServiceContract& c, std::ostream& out) {
    out << "Service " << c.metadata.name << " (" << c.api_version << ")\n";
    if (!c.metadata.labels.empty()) {
        std::string labels;
        for (const auto& [key, value] : c.metadata.labels) {
            labels += (labels.empty() ? "" : ", ") + key + "=" + value;
        }
        print_field(out, "labels", labels);
    }

    out << "\nResources\n";
    const Resources& r = c.resources;
    print_field(out, "cpu", format_cpu(r.cpu.millicores) + " (" + std::string(to_string(r.cpu.architecture)) + ")");
    print_field(out, "memory", format_byte_size(r.memory.bytes));
    print_field(out, "vram",
                r.vram ? std::to_string(r.vram->devices) + " x " + format_byte_size(r.vram->bytes_per_device) + " (" +
                             std::string(to_string(r.vram->vendor)) + ")"
                       : std::string("none"));
    if (r.nvme.empty()) {
        print_field(out, "nvme", "none");
    }
    for (std::size_t i = 0; i < r.nvme.size(); ++i) {
        const NvmeVolume& v = r.nvme[i];
        std::string line = v.name + ": " + format_byte_size(v.capacity_bytes) + " at " + v.mount_path + " (";
        if (v.min_iops) {
            line += "min " + std::to_string(*v.min_iops) + " IOPS, ";
        }
        line += v.persistent ? "persistent)" : "ephemeral)";
        print_field(out, i == 0 ? "nvme" : "", line);
    }
    print_field(out, "envelope", format_envelope(envelope_of(c)));

    out << "\nNetwork\n";
    print_field(out, "hostname", c.network.hostname);
    std::string addresses;
    for (const IpPrefix& address : c.network.addresses) {
        addresses += (addresses.empty() ? "" : ", ") + address.to_string();
    }
    print_field(out, "addresses", addresses.empty() ? "none" : addresses);
    std::string ports;
    for (const PortSpec& port : c.network.ports) {
        ports += (ports.empty() ? "" : ", ") + port.name + " " + std::to_string(port.port) + "/" +
                 std::string(to_string(port.protocol));
    }
    print_field(out, "ports", ports.empty() ? "none" : ports);

    out << "\nHealth\n";
    print_field(out, "liveness", c.health.liveness ? describe_probe(*c.health.liveness) : "none");
    print_field(out, "readiness", c.health.readiness ? describe_probe(*c.health.readiness) : "none");

    out << "\nFailover\n";
    const FailoverPolicy& f = c.failover;
    std::string strategy(to_string(f.strategy));
    if (f.standby) {
        strategy += " (" + std::to_string(f.standby->replicas) + " " + std::string(to_string(f.standby->mode)) +
                    " replica" + (f.standby->replicas == 1 ? ")" : "s)");
    }
    print_field(out, "strategy", strategy);
    if (f.strategy != FailoverStrategy::none) {
        print_field(out, "restarts", std::to_string(f.max_restarts) + " within " + format_duration(f.restart_window));
        std::string multiplier = std::to_string(f.backoff.multiplier);
        while (multiplier.size() > 1 && multiplier.back() == '0') {
            multiplier.pop_back();
        }
        if (multiplier.back() == '.') {
            multiplier.pop_back();
        }
        print_field(out, "backoff", format_duration(f.backoff.initial) + " -> " + format_duration(f.backoff.max) +
                                        " (x" + multiplier + ")");
    }

    out << "\nDependencies\n";
    if (c.dependencies.empty()) {
        out << "  none\n";
    }
    for (const Dependency& dependency : c.dependencies) {
        out << "  " << dependency.service << (dependency.optional ? " (optional)" : "") << '\n';
    }
}

int inspect_topology(const std::string& argument, const Options& options, const Streams& streams) {
    const Deployment deployment = load_deployment(std::filesystem::path(argument));
    print_diagnostics(deployment.topology.diagnostics, argument, deployment.topology.source_text, streams);
    for (const LoadedContract& loaded : deployment.contracts) {
        print_diagnostics(loaded.result.diagnostics, display_path(loaded.path), loaded.result.source_text, streams);
    }
    if (!deployment.topology.topology) {
        return kExitFailure;
    }
    const Topology& topology = *deployment.topology.topology;
    const bool ok = deployment.ok();

    if (options.format == OutputFormat::json) {
        JsonWriter json(streams.out);
        json.begin_object();
        json.key("kind").string(kTopologyKind);
        json.key("name").string(topology.name);
        json.key("valid").boolean(ok);
        json.key("nodes").begin_object();
        json.key("capacity");
        write_envelope_json(json, topology.nodes.capacity);
        if (topology.nodes.count) {
            json.key("count").number(*topology.nodes.count);
        } else {
            json.key("count").null();
        }
        json.end_object();
        json.key("contracts").begin_array();
        for (const LoadedContract& loaded : deployment.contracts) {
            json.begin_object();
            json.key("file").string(display_path(loaded.path));
            json.key("valid").boolean(loaded.result.ok());
            if (loaded.result.contract) {
                json.key("service").string(loaded.result.contract->metadata.name);
            } else {
                json.key("service").null();
            }
            json.end_object();
        }
        json.end_array();
        json.end_object();
        json.finish();
        return ok ? kExitSuccess : kExitFailure;
    }

    std::ostream& out = streams.out;
    out << "Topology " << topology.name << " (" << topology.api_version << ")\n";
    print_field(out, "nodes", format_envelope(topology.nodes.capacity));
    print_field(out, "node count",
                topology.nodes.count ? "up to " + std::to_string(*topology.nodes.count) : std::string("unlimited"));
    out << "\nContracts\n";
    Table table({"FILE", "SERVICE"});
    for (const LoadedContract& loaded : deployment.contracts) {
        table.add_row({display_path(loaded.path), loaded.result.contract
                                                      ? loaded.result.contract->metadata.name
                                                      : "invalid (" + count_summary(loaded.result.diagnostics) + ")"});
    }
    table.print(out);
    return ok ? kExitSuccess : kExitFailure;
}

}  // namespace

int run_inspect(const Options& options, const Streams& streams) {
    const std::string& argument = options.positionals.front();
    const InputFile input = read_input(argument, streams.in);
    if (input.error) {
        streams.err << input.name << ": error[E0001]: " << *input.error << '\n';
        return kExitFailure;
    }
    const Format format = argument == "-" ? Format::auto_detect : detect_format(std::filesystem::path(argument), input.text);
    const DocumentResult document = parse_document(input.text, format);
    if (!document.root) {
        print_diagnostics(document.diagnostics, input.name, input.text, streams);
        return kExitFailure;
    }
    const Node* kind = document.root->find("kind");
    if (kind != nullptr && kind->is(NodeKind::string) && kind->as_string() == kTopologyKind) {
        if (argument == "-") {
            streams.err << "blackbox inspect: a topology must be read from a file so its contract paths can be "
                           "resolved\n";
            return kExitUsage;
        }
        return inspect_topology(argument, options, streams);
    }

    const ContractResult result = validate_contract(*document.root);
    print_diagnostics(result.diagnostics, input.name, input.text, streams);
    if (!result.contract) {
        return kExitFailure;
    }
    if (options.format == OutputFormat::json) {
        JsonWriter json(streams.out);
        write_contract_json(json, *result.contract);
        json.finish();
    } else {
        print_contract_text(*result.contract, streams.out);
    }
    return kExitSuccess;
}

}  // namespace blackbox::cli
