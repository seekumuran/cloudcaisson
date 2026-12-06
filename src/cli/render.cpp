#include "render.hpp"

#include "blackbox/contracts/quantities.hpp"

#include <algorithm>
#include <fstream>
#include <istream>
#include <iterator>
#include <ostream>
#include <system_error>
#include <utility>
#include <variant>

namespace blackbox::cli {

using namespace blackbox::contracts;

std::string format_cpu(std::uint64_t millicores) {
    std::string text = std::to_string(millicores / 1000);
    if (const std::uint64_t fraction = millicores % 1000; fraction != 0) {
        std::string digits = std::to_string(fraction);
        digits.insert(0, 3 - digits.size(), '0');
        while (digits.back() == '0') {
            digits.pop_back();
        }
        text += "." + digits;
    }
    return text;
}

std::string format_envelope(const ResourceEnvelope& envelope) {
    return "cpu=" + format_cpu(envelope.cpu_millicores) + " memory=" + format_byte_size(envelope.memory_bytes) +
           " vram=" + format_byte_size(envelope.vram_bytes) + " gpus=" + std::to_string(envelope.gpu_devices) +
           " nvme=" + format_byte_size(envelope.nvme_bytes);
}

std::string display_path(const std::filesystem::path& path) {
    return path.lexically_normal().generic_string();
}

std::size_t count_severity(const std::vector<Diagnostic>& diagnostics, Severity severity) {
    return static_cast<std::size_t>(std::count_if(diagnostics.begin(), diagnostics.end(),
                                                  [severity](const Diagnostic& d) { return d.severity == severity; }));
}

std::string count_summary(const std::vector<Diagnostic>& diagnostics) {
    const std::size_t errors = count_severity(diagnostics, Severity::error);
    const std::size_t warnings = count_severity(diagnostics, Severity::warning);
    return std::to_string(errors) + (errors == 1 ? " error, " : " errors, ") + std::to_string(warnings) +
           (warnings == 1 ? " warning" : " warnings");
}

Table::Table(std::vector<std::string> headers) {
    rows_.push_back(std::move(headers));
}

void Table::add_row(std::vector<std::string> cells) {
    rows_.push_back(std::move(cells));
}

void Table::print(std::ostream& out, std::string_view indent) const {
    std::vector<std::size_t> widths;
    for (const auto& row : rows_) {
        if (widths.size() < row.size()) {
            widths.resize(row.size(), 0);
        }
        for (std::size_t c = 0; c < row.size(); ++c) {
            widths[c] = std::max(widths[c], row[c].size());
        }
    }
    for (const auto& row : rows_) {
        std::string line(indent);
        for (std::size_t c = 0; c < row.size(); ++c) {
            line += row[c];
            if (c + 1 < row.size()) {
                line.append(widths[c] - row[c].size() + 2, ' ');
            }
        }
        while (!line.empty() && line.back() == ' ') {
            line.pop_back();
        }
        out << line << '\n';
    }
}

void print_field(std::ostream& out, std::string_view label, std::string_view value) {
    constexpr std::size_t kLabelWidth = 14;
    std::string line = "  ";
    line += label;
    line.append(label.size() < kLabelWidth ? kLabelWidth - label.size() : 1, ' ');
    line += value;
    out << line << '\n';
}

void write_diagnostic_json(JsonWriter& json, const Diagnostic& diagnostic, std::string_view file) {
    std::string code = std::to_string(static_cast<unsigned>(diagnostic.code));
    code.insert(0, 4 - std::min<std::size_t>(4, code.size()), '0');
    json.begin_object();
    json.key("severity").string(to_string(diagnostic.severity));
    json.key("code").string("E" + code);
    json.key("name").string(to_string(diagnostic.code));
    json.key("file").string(file);
    json.key("path").string(diagnostic.path);
    if (diagnostic.location.known()) {
        json.key("line").number(diagnostic.location.line);
        json.key("column").number(diagnostic.location.column);
    } else {
        json.key("line").null();
        json.key("column").null();
    }
    json.key("message").string(diagnostic.message);
    if (diagnostic.hint.empty()) {
        json.key("hint").null();
    } else {
        json.key("hint").string(diagnostic.hint);
    }
    json.end_object();
}

void write_envelope_json(JsonWriter& json, const ResourceEnvelope& envelope) {
    json.begin_object();
    json.key("cpuMillicores").number(envelope.cpu_millicores);
    json.key("memoryBytes").number(envelope.memory_bytes);
    json.key("vramBytes").number(envelope.vram_bytes);
    json.key("gpuDevices").number(envelope.gpu_devices);
    json.key("nvmeBytes").number(envelope.nvme_bytes);
    json.end_object();
}

namespace {

void write_probe_json(JsonWriter& json, const HealthProbe& probe) {
    json.begin_object();
    if (const auto* http = std::get_if<HttpProbe>(&probe.action)) {
        json.key("http").begin_object();
        json.key("port").number(http->port);
        json.key("path").string(http->path);
        json.key("expectStatus").number(http->expect_status);
        json.end_object();
    } else if (const auto* tcp = std::get_if<TcpProbe>(&probe.action)) {
        json.key("tcp").begin_object();
        json.key("port").number(tcp->port);
        json.end_object();
    } else if (const auto* exec = std::get_if<ExecProbe>(&probe.action)) {
        json.key("exec").begin_object();
        json.key("command").begin_array();
        for (const std::string& argument : exec->command) {
            json.string(argument);
        }
        json.end_array();
        json.end_object();
    }
    json.key("initialDelay").string(format_duration(probe.initial_delay));
    json.key("period").string(format_duration(probe.period));
    json.key("timeout").string(format_duration(probe.timeout));
    json.key("failureThreshold").number(probe.failure_threshold);
    json.key("successThreshold").number(probe.success_threshold);
    json.end_object();
}

}  // namespace

void write_contract_json(JsonWriter& json, const ServiceContract& contract) {
    json.begin_object();
    json.key("apiVersion").string(contract.api_version);
    json.key("kind").string(kContractKind);

    json.key("metadata").begin_object();
    json.key("name").string(contract.metadata.name);
    if (!contract.metadata.labels.empty()) {
        json.key("labels").begin_object();
        for (const auto& [label, value] : contract.metadata.labels) {
            json.key(label).string(value);
        }
        json.end_object();
    }
    json.end_object();

    json.key("spec").begin_object();

    const Resources& resources = contract.resources;
    json.key("resources").begin_object();
    json.key("cpu").begin_object();
    if (resources.cpu.millicores % 1000 == 0) {
        json.key("cores").number(resources.cpu.millicores / 1000);
    } else {
        json.key("cores").string(format_cpu(resources.cpu.millicores));
    }
    json.key("architecture").string(to_string(resources.cpu.architecture));
    json.end_object();
    json.key("memory").begin_object().key("size").string(format_byte_size(resources.memory.bytes)).end_object();
    if (resources.vram) {
        json.key("vram").begin_object();
        json.key("size").string(format_byte_size(resources.vram->bytes_per_device));
        json.key("devices").number(resources.vram->devices);
        json.key("vendor").string(to_string(resources.vram->vendor));
        json.end_object();
    }
    if (!resources.nvme.empty()) {
        json.key("nvme").begin_array();
        for (const NvmeVolume& volume : resources.nvme) {
            json.begin_object();
            json.key("name").string(volume.name);
            json.key("capacity").string(format_byte_size(volume.capacity_bytes));
            json.key("mountPath").string(volume.mount_path);
            if (volume.min_iops) {
                json.key("minIops").number(*volume.min_iops);
            }
            json.key("persistent").boolean(volume.persistent);
            json.end_object();
        }
        json.end_array();
    }
    json.end_object();

    const NetworkIdentity& network = contract.network;
    json.key("network").begin_object();
    json.key("hostname").string(network.hostname);
    if (!network.addresses.empty()) {
        json.key("addresses").begin_array();
        for (const IpPrefix& address : network.addresses) {
            json.string(address.to_string());
        }
        json.end_array();
    }
    if (!network.ports.empty()) {
        json.key("ports").begin_array();
        for (const PortSpec& port : network.ports) {
            json.begin_object();
            json.key("name").string(port.name);
            json.key("port").number(port.port);
            json.key("protocol").string(to_string(port.protocol));
            json.end_object();
        }
        json.end_array();
    }
    json.end_object();

    if (contract.health.liveness || contract.health.readiness) {
        json.key("health").begin_object();
        if (contract.health.liveness) {
            json.key("liveness");
            write_probe_json(json, *contract.health.liveness);
        }
        if (contract.health.readiness) {
            json.key("readiness");
            write_probe_json(json, *contract.health.readiness);
        }
        json.end_object();
    }

    const FailoverPolicy& failover = contract.failover;
    json.key("failover").begin_object();
    json.key("strategy").string(to_string(failover.strategy));
    if (failover.strategy != FailoverStrategy::none) {
        json.key("maxRestarts").number(failover.max_restarts);
        json.key("restartWindow").string(format_duration(failover.restart_window));
        json.key("backoff").begin_object();
        json.key("initial").string(format_duration(failover.backoff.initial));
        json.key("max").string(format_duration(failover.backoff.max));
        json.key("multiplier").real(failover.backoff.multiplier);
        json.end_object();
    }
    if (failover.standby) {
        json.key("standby").begin_object();
        json.key("replicas").number(failover.standby->replicas);
        json.key("mode").string(to_string(failover.standby->mode));
        json.end_object();
    }
    json.end_object();

    if (!contract.dependencies.empty()) {
        json.key("dependencies").begin_array();
        for (const Dependency& dependency : contract.dependencies) {
            json.begin_object();
            json.key("service").string(dependency.service);
            json.key("optional").boolean(dependency.optional);
            json.end_object();
        }
        json.end_array();
    }

    json.end_object();  // spec
    json.end_object();
}

InputFile read_input(const std::string& argument, std::istream& in) {
    InputFile input;
    if (argument == "-") {
        input.name = "<stdin>";
        input.text.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        if (input.text.size() > kMaxContractFileBytes) {
            input.error = "standard input exceeds the " + std::to_string(kMaxContractFileBytes) + "-byte limit";
        }
        return input;
    }
    input.name = argument;
    const std::filesystem::path path(argument);
    std::error_code ec;
    if (std::filesystem::is_directory(path, ec)) {
        input.error = "'" + argument + "' is a directory, not a file";
        return input;
    }
    const std::uintmax_t size = std::filesystem::file_size(path, ec);
    if (ec) {
        input.error = "cannot read '" + argument + "': " + ec.message();
        return input;
    }
    if (size > kMaxContractFileBytes) {
        input.error = "'" + argument + "' is " + std::to_string(size) + " bytes; the limit is " +
                      std::to_string(kMaxContractFileBytes) + " bytes";
        return input;
    }
    std::ifstream stream(path, std::ios::binary);
    if (!stream) {
        input.error = "cannot open '" + argument + "'";
        return input;
    }
    input.text.assign(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
    return input;
}

}  // namespace blackbox::cli
