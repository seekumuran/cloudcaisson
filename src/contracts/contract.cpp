// ServiceContract schema validation: maps a located Node tree onto the typed contract model,
// collecting every schema violation (not just the first) with its path and source location.

#include "blackbox/contracts/contract.hpp"

#include "blackbox/contracts/quantities.hpp"
#include "schema_support.hpp"
#include "source_file.hpp"
#include "text.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <span>
#include <utility>

namespace blackbox::contracts {

namespace {

using detail::child_path;
using detail::describe_node;
using detail::EnumName;
using detail::in_quotes;
using detail::index_path;
using detail::MappingReader;
using detail::SchemaContext;

constexpr std::array<EnumName<CpuArchitecture>, 3> kCpuArchitectures{{
    {"any", CpuArchitecture::any},
    {"x86_64", CpuArchitecture::x86_64},
    {"aarch64", CpuArchitecture::aarch64},
}};

constexpr std::array<EnumName<GpuVendor>, 4> kGpuVendors{{
    {"any", GpuVendor::any},
    {"nvidia", GpuVendor::nvidia},
    {"amd", GpuVendor::amd},
    {"intel", GpuVendor::intel},
}};

constexpr std::array<EnumName<Protocol>, 2> kProtocols{{
    {"tcp", Protocol::tcp},
    {"udp", Protocol::udp},
}};

constexpr std::array<EnumName<FailoverStrategy>, 4> kFailoverStrategies{{
    {"none", FailoverStrategy::none},
    {"restart", FailoverStrategy::restart},
    {"migrate", FailoverStrategy::migrate},
    {"standby", FailoverStrategy::standby},
}};

constexpr std::array<EnumName<StandbyMode>, 3> kStandbyModes{{
    {"hot", StandbyMode::hot},
    {"warm", StandbyMode::warm},
    {"cold", StandbyMode::cold},
}};

template <typename E, std::size_t N>
std::string_view enum_name(const std::array<EnumName<E>, N>& table, E value) noexcept {
    for (const auto& entry : table) {
        if (entry.value == value) {
            return entry.name;
        }
    }
    return "unknown";
}

constexpr std::uint64_t kMaxGpuDevices = 64;
constexpr std::uint64_t kMaxIops = 100'000'000;
constexpr std::uint64_t kMaxThreshold = 100;
constexpr std::uint64_t kMaxRestarts = 1'000;
constexpr std::uint64_t kMaxStandbyReplicas = 16;
constexpr std::uint64_t kMaxReplicas = 64;
constexpr std::uint64_t kMaxPriority = 1'000;
constexpr std::uint64_t kMaxAffinityWeight = 100;
constexpr std::size_t kMaxLabelLength = 63;
constexpr std::size_t kMaxPathLength = 4096;
constexpr std::size_t kMaxHttpPathLength = 2048;

constexpr bool is_alnum(char c) noexcept {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}

// Label names: 1-63 characters of [A-Za-z0-9._-], beginning and ending alphanumeric.
std::optional<std::string> label_name_error(std::string_view text) {
    if (text.empty()) {
        return std::string("must not be empty");
    }
    if (text.size() > kMaxLabelLength) {
        return "must be at most 63 characters (got " + std::to_string(text.size()) + ")";
    }
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (!(is_alnum(c) || c == '-' || c == '_' || c == '.')) {
            return "contains invalid character " + detail::describe_char(text, i) +
                   "; allowed are letters, digits, '-', '_' and '.'";
        }
    }
    if (!is_alnum(text.front()) || !is_alnum(text.back())) {
        return std::string("must begin and end with a letter or digit");
    }
    return std::nullopt;
}

// Label keys: "[<dns-prefix>/]<name>".
std::optional<std::string> label_key_error(std::string_view key) {
    const std::size_t slash = key.find('/');
    if (slash != std::string_view::npos) {
        if (auto error = check_hostname(key.substr(0, slash))) {
            return "prefix " + in_quotes(key.substr(0, slash)) + " " + *error;
        }
        if (auto error = label_name_error(key.substr(slash + 1))) {
            return "name " + in_quotes(key.substr(slash + 1)) + " " + *error;
        }
        return std::nullopt;
    }
    return label_name_error(key);
}

std::optional<std::string> mount_path_error(std::string_view path) {
    if (path.empty()) {
        return std::string("mount path must not be empty");
    }
    if (path.front() != '/') {
        return std::string("mount path must be absolute (start with '/')");
    }
    if (path == "/") {
        return std::string("mount path must not be the root directory '/'");
    }
    if (path.back() == '/') {
        return std::string("mount path must not end with '/'");
    }
    if (path.size() > kMaxPathLength) {
        return "mount path must be at most " + std::to_string(kMaxPathLength) + " bytes";
    }
    for (std::size_t i = 0; i < path.size(); ++i) {
        const auto c = static_cast<unsigned char>(path[i]);
        if (c < 0x20u || c == 0x7Fu) {
            return "mount path contains control character " + detail::describe_char(path, i);
        }
    }
    std::size_t pos = 1;
    while (pos <= path.size()) {
        const std::size_t slash = path.find('/', pos);
        const std::size_t end = slash == std::string_view::npos ? path.size() : slash;
        const std::string_view segment = path.substr(pos, end - pos);
        if (segment.empty()) {
            return std::string("mount path must not contain empty segments ('//')");
        }
        if (segment == "." || segment == "..") {
            return std::string("mount path must not contain '.' or '..' segments");
        }
        pos = end + 1;
    }
    return std::nullopt;
}

std::optional<std::string> http_path_error(std::string_view path) {
    if (path.empty() || path.front() != '/') {
        return std::string("HTTP probe path must start with '/'");
    }
    if (path.size() > kMaxHttpPathLength) {
        return "HTTP probe path must be at most " + std::to_string(kMaxHttpPathLength) + " bytes";
    }
    for (std::size_t i = 0; i < path.size(); ++i) {
        const auto c = static_cast<unsigned char>(path[i]);
        if (c <= 0x20u || c == 0x7Fu) {
            return "HTTP probe path contains " + detail::describe_char(path, i) +
                   "; percent-encode spaces and control characters";
        }
    }
    return std::nullopt;
}

class ContractValidator : public SchemaContext {
public:
    using SchemaContext::SchemaContext;

    std::optional<ServiceContract> run(const Node& root) {
        if (!root.is(NodeKind::mapping)) {
            error(DiagnosticCode::type_mismatch, "", root.location(),
                  "a contract must be a mapping at the top level, found " + describe_node(root),
                  "start the document with 'apiVersion: " + std::string(kApiVersion) + "'");
            return std::nullopt;
        }
        ServiceContract contract;
        MappingReader top(*this, root, "");
        const Node* api_version = top.required("apiVersion");
        const Node* kind = top.required("kind");
        const Node* metadata = top.required("metadata");
        const Node* spec = top.required("spec");
        top.finish();

        if (api_version != nullptr) {
            if (auto value = read_string(*api_version, "apiVersion")) {
                if (*value != kApiVersion) {
                    error(DiagnosticCode::invalid_value, "apiVersion", api_version->location(),
                          "unsupported apiVersion " + in_quotes(*value),
                          "this parser supports " + in_quotes(kApiVersion));
                } else {
                    contract.api_version = std::move(*value);
                }
            }
        }
        if (kind != nullptr) {
            if (auto value = read_string(*kind, "kind"); value && *value != kContractKind) {
                error(DiagnosticCode::invalid_value, "kind", kind->location(), "unsupported kind " + in_quotes(*value),
                      "expected " + in_quotes(kContractKind));
            }
        }
        if (metadata != nullptr) {
            read_metadata(*metadata, "metadata", contract.metadata);
        }
        if (spec != nullptr) {
            read_spec(*spec, "spec", contract);
        }
        if (has_errors(diagnostics())) {
            return std::nullopt;
        }
        return contract;
    }

private:
    // ------------------------------------------------------------ sections

    void read_metadata(const Node& node, const std::string& path, Metadata& out) {
        if (!expect(node, NodeKind::mapping, path)) {
            return;
        }
        MappingReader reader(*this, node, path);
        const Node* name = reader.required("name");
        const Node* labels = reader.optional("labels");
        reader.finish();

        if (name != nullptr) {
            if (auto value = read_dns_label(*name, child_path(path, "name"))) {
                out.name = std::move(*value);
            }
        }
        if (labels == nullptr) {
            return;
        }
        const std::string labels_path = child_path(path, "labels");
        if (!expect(*labels, NodeKind::mapping, labels_path)) {
            return;
        }
        for (const Member& member : labels->members()) {
            const std::string label_path = child_path(labels_path, member.key);
            if (auto problem = label_key_error(member.key)) {
                error(DiagnosticCode::invalid_value, labels_path, member.key_location,
                      "invalid label key " + in_quotes(member.key) + ": " + *problem);
                continue;
            }
            auto value = read_string(member.value, label_path);
            if (!value) {
                continue;
            }
            if (!value->empty()) {
                if (auto problem = label_name_error(*value)) {
                    error(DiagnosticCode::invalid_value, label_path, member.value.location(),
                          "invalid label value " + in_quotes(*value) + ": " + *problem);
                    continue;
                }
            }
            out.labels.emplace(member.key, std::move(*value));
        }
    }

    void read_spec(const Node& node, const std::string& path, ServiceContract& out) {
        if (!expect(node, NodeKind::mapping, path)) {
            return;
        }
        MappingReader reader(*this, node, path);
        const Node* resources = reader.required("resources");
        const Node* network = reader.required("network");
        const Node* health = reader.optional("health");
        const Node* failover = reader.optional("failover");
        const Node* dependencies = reader.optional("dependencies");
        const Node* placement = reader.optional("placement");
        reader.finish();

        if (resources != nullptr) {
            read_resources(*resources, child_path(path, "resources"), out.resources);
        }
        if (dependencies != nullptr) {
            read_dependencies(*dependencies, child_path(path, "dependencies"), out.dependencies);
        }
        // The network is read before health checks so probe port references can be resolved.
        bool ports_valid = false;
        if (network != nullptr) {
            ports_valid = read_network(*network, child_path(path, "network"), out.network);
        }
        if (health != nullptr) {
            read_health(*health, child_path(path, "health"), out.network, ports_valid, out.health);
        }
        if (failover != nullptr) {
            read_failover(*failover, child_path(path, "failover"), out.failover);
        }
        if (placement != nullptr) {
            read_placement(*placement, child_path(path, "placement"), out.metadata.name, out.placement);
        }
    }

    void read_placement(const Node& node, const std::string& path, const std::string& self, Placement& out) {
        if (!expect(node, NodeKind::mapping, path)) {
            return;
        }
        MappingReader reader(*this, node, path);
        const Node* replicas = reader.optional("replicas");
        const Node* priority = reader.optional("priority");
        const Node* spread = reader.optional("spreadReplicas");
        const Node* selector = reader.optional("nodeSelector");
        const Node* affinity = reader.optional("affinity");
        const Node* anti_affinity = reader.optional("antiAffinity");
        reader.finish();

        if (replicas != nullptr) {
            if (auto value = read_uint(*replicas, child_path(path, "replicas"), 1, kMaxReplicas)) {
                out.replicas = static_cast<std::uint32_t>(*value);
            }
        }
        if (priority != nullptr) {
            if (auto value = read_uint(*priority, child_path(path, "priority"), 0, kMaxPriority)) {
                out.priority = static_cast<std::uint32_t>(*value);
            }
        }
        if (spread != nullptr) {
            if (auto value = read_bool(*spread, child_path(path, "spreadReplicas"))) {
                out.spread_replicas = *value;
            }
            if (out.replicas == 1) {
                warning(DiagnosticCode::ineffective_setting, child_path(path, "spreadReplicas"), spread->location(),
                        "'spreadReplicas' has no effect with a single replica");
            }
        }
        if (selector != nullptr) {
            const std::string selector_path = child_path(path, "nodeSelector");
            if (expect(*selector, NodeKind::mapping, selector_path)) {
                for (const Member& member : selector->members()) {
                    const std::string entry_path = child_path(selector_path, member.key);
                    if (auto problem = label_key_error(member.key)) {
                        error(DiagnosticCode::invalid_value, selector_path, member.key_location,
                              "invalid label key " + in_quotes(member.key) + ": " + *problem);
                        continue;
                    }
                    auto value = read_string(member.value, entry_path);
                    if (!value) {
                        continue;
                    }
                    if (!value->empty()) {
                        if (auto problem = label_name_error(*value)) {
                            error(DiagnosticCode::invalid_value, entry_path, member.value.location(),
                                  "invalid label value " + in_quotes(*value) + ": " + *problem);
                            continue;
                        }
                    }
                    out.node_selector.emplace(member.key, std::move(*value));
                }
            }
        }
        if (affinity != nullptr) {
            read_affinities(*affinity, child_path(path, "affinity"), self, out.affinity);
        }
        if (anti_affinity != nullptr) {
            read_affinities(*anti_affinity, child_path(path, "antiAffinity"), self, out.anti_affinity);
        }
        // A service cannot be required both next to and away from the same service.
        for (const ServiceAffinity& near : out.affinity) {
            for (const ServiceAffinity& far : out.anti_affinity) {
                if (near.service == far.service && near.required && far.required) {
                    error(DiagnosticCode::conflicting_fields, child_path(path, "antiAffinity"), far.location,
                          in_quotes(near.service) + " is both a required affinity and a required anti-affinity");
                }
            }
        }
    }

    // Entries are a bare service name (a required rule) or {service, required, weight}.
    void read_affinities(const Node& node, const std::string& path, const std::string& self,
                         std::vector<ServiceAffinity>& out) {
        if (!expect(node, NodeKind::sequence, path,
                    "list rules as '- service-name' or '- {service: name, required: false, weight: 50}'")) {
            return;
        }
        const auto& items = node.items();
        for (std::size_t i = 0; i < items.size(); ++i) {
            const Node& item = items[i];
            const std::string item_path = index_path(path, i);
            ServiceAffinity rule;
            rule.location = item.location();
            const Node* name = nullptr;
            std::string name_path = item_path;
            if (item.is(NodeKind::string)) {
                name = &item;
            } else if (item.is(NodeKind::mapping)) {
                MappingReader reader(*this, item, item_path);
                name = reader.required("service");
                const Node* required = reader.optional("required");
                const Node* weight = reader.optional("weight");
                reader.finish();
                name_path = child_path(item_path, "service");
                if (required != nullptr) {
                    if (auto value = read_bool(*required, child_path(item_path, "required"))) {
                        rule.required = *value;
                    }
                }
                if (weight != nullptr) {
                    if (auto value = read_uint(*weight, child_path(item_path, "weight"), 1, kMaxAffinityWeight)) {
                        rule.weight = static_cast<std::uint32_t>(*value);
                    }
                    if (rule.required) {
                        warning(DiagnosticCode::ineffective_setting, child_path(item_path, "weight"),
                                weight->location(), "'weight' only applies to rules with 'required: false'");
                    }
                }
            } else {
                error(DiagnosticCode::type_mismatch, item_path, item.location(),
                      "expected a service name or a mapping with 'service', 'required' and 'weight', found " +
                          describe_node(item));
                continue;
            }
            if (name == nullptr) {
                continue;
            }
            auto service = read_dns_label(*name, name_path);
            if (!service) {
                continue;
            }
            if (*service == self) {
                error(DiagnosticCode::invalid_value, name_path, name->location(),
                      "a service cannot have a placement rule against itself",
                      "use 'spreadReplicas' to keep its own replicas apart");
                continue;
            }
            if (std::any_of(out.begin(), out.end(), [&](const ServiceAffinity& r) { return r.service == *service; })) {
                error(DiagnosticCode::duplicate_entry, name_path, name->location(),
                      in_quotes(*service) + " is listed more than once");
                continue;
            }
            rule.service = std::move(*service);
            out.push_back(std::move(rule));
        }
    }

    // Entries are either a bare service name or {service: name, optional: bool}.
    void read_dependencies(const Node& node, const std::string& path, std::vector<Dependency>& out) {
        if (!expect(node, NodeKind::sequence, path,
                    "list dependencies as '- service-name' or '- {service: name, optional: true}' entries")) {
            return;
        }
        const auto& items = node.items();
        for (std::size_t i = 0; i < items.size(); ++i) {
            const Node& item = items[i];
            const std::string item_path = index_path(path, i);
            Dependency dependency;
            dependency.location = item.location();
            const Node* name = nullptr;
            std::string name_path = item_path;
            if (item.is(NodeKind::string)) {
                name = &item;
            } else if (item.is(NodeKind::mapping)) {
                MappingReader reader(*this, item, item_path);
                name = reader.required("service");
                const Node* optional = reader.optional("optional");
                reader.finish();
                name_path = child_path(item_path, "service");
                if (optional != nullptr) {
                    if (auto value = read_bool(*optional, child_path(item_path, "optional"))) {
                        dependency.optional = *value;
                    }
                }
            } else {
                error(DiagnosticCode::type_mismatch, item_path, item.location(),
                      "expected a service name or a mapping with 'service' and 'optional', found " +
                          describe_node(item));
                continue;
            }
            if (name == nullptr) {
                continue;
            }
            auto service = read_dns_label(*name, name_path);
            if (!service) {
                continue;
            }
            const auto duplicate = std::find_if(out.begin(), out.end(),
                                                [&](const Dependency& d) { return d.service == *service; });
            if (duplicate != out.end()) {
                error(DiagnosticCode::duplicate_entry, name_path, name->location(),
                      "dependency on " + in_quotes(*service) + " is listed more than once");
                continue;
            }
            dependency.service = std::move(*service);
            out.push_back(std::move(dependency));
        }
    }

    void read_resources(const Node& node, const std::string& path, Resources& out) {
        if (!expect(node, NodeKind::mapping, path)) {
            return;
        }
        MappingReader reader(*this, node, path);
        const Node* cpu = reader.required("cpu");
        const Node* memory = reader.required("memory");
        const Node* vram = reader.optional("vram");
        const Node* nvme = reader.optional("nvme");
        reader.finish();

        if (cpu != nullptr) {
            read_cpu(*cpu, child_path(path, "cpu"), out.cpu);
        }
        if (memory != nullptr) {
            const std::string memory_path = child_path(path, "memory");
            if (expect(*memory, NodeKind::mapping, memory_path)) {
                MappingReader memory_reader(*this, *memory, memory_path);
                const Node* size = memory_reader.required("size");
                memory_reader.finish();
                if (size != nullptr) {
                    if (auto bytes = read_byte_size(*size, child_path(memory_path, "size"))) {
                        out.memory.bytes = *bytes;
                    }
                }
            }
        }
        if (vram != nullptr) {
            read_vram(*vram, child_path(path, "vram"), out.vram);
        }
        if (nvme != nullptr) {
            read_nvme(*nvme, child_path(path, "nvme"), out.nvme);
        }
    }

    void read_cpu(const Node& node, const std::string& path, CpuRequirement& out) {
        if (!expect(node, NodeKind::mapping, path)) {
            return;
        }
        MappingReader reader(*this, node, path);
        const Node* cores = reader.required("cores");
        const Node* architecture = reader.optional("architecture");
        reader.finish();

        if (cores != nullptr) {
            if (auto millicores = read_millicores(*cores, child_path(path, "cores"))) {
                out.millicores = *millicores;
            }
        }
        if (architecture != nullptr) {
            if (auto value = read_enum(*architecture, child_path(path, "architecture"), kCpuArchitectures)) {
                out.architecture = *value;
            }
        }
    }

    void read_vram(const Node& node, const std::string& path, std::optional<VramRequirement>& out) {
        if (!expect(node, NodeKind::mapping, path)) {
            return;
        }
        MappingReader reader(*this, node, path);
        const Node* size = reader.required("size");
        const Node* devices = reader.optional("devices");
        const Node* vendor = reader.optional("vendor");
        reader.finish();

        VramRequirement vram;
        if (size != nullptr) {
            if (auto bytes = read_byte_size(*size, child_path(path, "size"))) {
                vram.bytes_per_device = *bytes;
            }
        }
        if (devices != nullptr) {
            if (auto count = read_uint(*devices, child_path(path, "devices"), 1, kMaxGpuDevices)) {
                vram.devices = static_cast<std::uint32_t>(*count);
            }
        }
        if (vendor != nullptr) {
            if (auto value = read_enum(*vendor, child_path(path, "vendor"), kGpuVendors)) {
                vram.vendor = *value;
            }
        }
        out = vram;
    }

    void read_nvme(const Node& node, const std::string& path, std::vector<NvmeVolume>& out) {
        if (!expect(node, NodeKind::sequence, path, "list volumes as '- name: ...' entries")) {
            return;
        }
        const auto& items = node.items();
        for (std::size_t i = 0; i < items.size(); ++i) {
            const Node& item = items[i];
            const std::string item_path = index_path(path, i);
            if (!expect(item, NodeKind::mapping, item_path)) {
                continue;
            }
            MappingReader reader(*this, item, item_path);
            const Node* name = reader.required("name");
            const Node* capacity = reader.required("capacity");
            const Node* mount_path = reader.required("mountPath");
            const Node* min_iops = reader.optional("minIops");
            const Node* persistent = reader.optional("persistent");
            reader.finish();

            NvmeVolume volume;
            if (name != nullptr) {
                if (auto value = read_dns_label(*name, child_path(item_path, "name"))) {
                    const auto duplicate = std::find_if(out.begin(), out.end(),
                                                        [&](const NvmeVolume& v) { return v.name == *value; });
                    if (duplicate != out.end()) {
                        error(DiagnosticCode::duplicate_entry, child_path(item_path, "name"), name->location(),
                              "NVMe volume name " + in_quotes(*value) + " is already used",
                              "first declared at " + index_path(path, static_cast<std::size_t>(duplicate - out.begin())));
                    }
                    volume.name = std::move(*value);
                }
            }
            if (capacity != nullptr) {
                if (auto bytes = read_byte_size(*capacity, child_path(item_path, "capacity"))) {
                    volume.capacity_bytes = *bytes;
                }
            }
            if (mount_path != nullptr) {
                const std::string mount_field = child_path(item_path, "mountPath");
                if (auto value = read_string(*mount_path, mount_field)) {
                    if (auto problem = mount_path_error(*value)) {
                        error(DiagnosticCode::invalid_value, mount_field, mount_path->location(), *problem);
                    } else {
                        const auto duplicate = std::find_if(
                            out.begin(), out.end(), [&](const NvmeVolume& v) { return v.mount_path == *value; });
                        if (duplicate != out.end()) {
                            error(DiagnosticCode::duplicate_entry, mount_field, mount_path->location(),
                                  "mount path " + in_quotes(*value) + " is already used by volume " +
                                      in_quotes(duplicate->name));
                        }
                        volume.mount_path = std::move(*value);
                    }
                }
            }
            if (min_iops != nullptr) {
                if (auto value = read_uint(*min_iops, child_path(item_path, "minIops"), 1, kMaxIops)) {
                    volume.min_iops = *value;
                }
            }
            if (persistent != nullptr) {
                if (auto value = read_bool(*persistent, child_path(item_path, "persistent"))) {
                    volume.persistent = *value;
                }
            }
            out.push_back(std::move(volume));
        }
    }

    // Returns true when the port list was read without errors (so probe references can be checked).
    bool read_network(const Node& node, const std::string& path, NetworkIdentity& out) {
        if (!expect(node, NodeKind::mapping, path)) {
            return false;
        }
        MappingReader reader(*this, node, path);
        const Node* hostname = reader.required("hostname");
        const Node* addresses = reader.optional("addresses");
        const Node* ports = reader.optional("ports");
        reader.finish();

        if (hostname != nullptr) {
            const std::string hostname_path = child_path(path, "hostname");
            if (auto value = read_string(*hostname, hostname_path)) {
                if (auto problem = check_hostname(*value)) {
                    error(DiagnosticCode::invalid_value, hostname_path, hostname->location(),
                          "hostname " + in_quotes(*value) + " " + *problem);
                } else {
                    out.hostname = std::move(*value);
                }
            }
        }

        if (addresses != nullptr) {
            const std::string addresses_path = child_path(path, "addresses");
            if (expect(*addresses, NodeKind::sequence, addresses_path)) {
                const auto& items = addresses->items();
                for (std::size_t i = 0; i < items.size(); ++i) {
                    const std::string item_path = index_path(addresses_path, i);
                    auto text = read_string(items[i], item_path);
                    if (!text) {
                        continue;
                    }
                    auto parsed = parse_ip_prefix(*text);
                    if (!parsed) {
                        error(DiagnosticCode::invalid_value, item_path, items[i].location(), std::move(parsed.error));
                        continue;
                    }
                    if (std::find(out.addresses.begin(), out.addresses.end(), *parsed.value) != out.addresses.end()) {
                        error(DiagnosticCode::duplicate_entry, item_path, items[i].location(),
                              "address " + parsed.value->to_string() + " is listed more than once");
                        continue;
                    }
                    out.addresses.push_back(*parsed.value);
                }
            }
        }

        if (ports == nullptr) {
            return true;
        }
        const std::size_t errors_before = error_count();
        const std::string ports_path = child_path(path, "ports");
        if (!expect(*ports, NodeKind::sequence, ports_path, "list ports as '- name: ...' entries")) {
            return false;
        }
        const auto& items = ports->items();
        for (std::size_t i = 0; i < items.size(); ++i) {
            const Node& item = items[i];
            const std::string item_path = index_path(ports_path, i);
            if (!expect(item, NodeKind::mapping, item_path)) {
                continue;
            }
            MappingReader port_reader(*this, item, item_path);
            const Node* name = port_reader.required("name");
            const Node* number = port_reader.required("port");
            const Node* protocol = port_reader.optional("protocol");
            port_reader.finish();

            PortSpec spec;
            bool complete = true;
            if (name != nullptr) {
                if (auto value = read_dns_label(*name, child_path(item_path, "name"))) {
                    const auto duplicate = std::find_if(out.ports.begin(), out.ports.end(),
                                                        [&](const PortSpec& p) { return p.name == *value; });
                    if (duplicate != out.ports.end()) {
                        error(DiagnosticCode::duplicate_entry, child_path(item_path, "name"), name->location(),
                              "port name " + in_quotes(*value) + " is already used");
                    }
                    spec.name = std::move(*value);
                } else {
                    complete = false;
                }
            } else {
                complete = false;
            }
            if (number != nullptr) {
                if (auto value = read_uint(*number, child_path(item_path, "port"), 1, 65535)) {
                    spec.port = static_cast<std::uint16_t>(*value);
                } else {
                    complete = false;
                }
            } else {
                complete = false;
            }
            if (protocol != nullptr) {
                if (auto value = read_enum(*protocol, child_path(item_path, "protocol"), kProtocols)) {
                    spec.protocol = *value;
                } else {
                    complete = false;
                }
            }
            if (complete) {
                const auto clash = std::find_if(out.ports.begin(), out.ports.end(), [&](const PortSpec& p) {
                    return p.port == spec.port && p.protocol == spec.protocol;
                });
                if (clash != out.ports.end()) {
                    error(DiagnosticCode::duplicate_entry, child_path(item_path, "port"), number->location(),
                          "port " + std::to_string(spec.port) + "/" + std::string(to_string(spec.protocol)) +
                              " is already declared by " + in_quotes(clash->name));
                }
            }
            out.ports.push_back(std::move(spec));
        }
        return error_count() == errors_before;
    }

    void read_health(const Node& node, const std::string& path, const NetworkIdentity& network, bool ports_valid,
                     HealthChecks& out) {
        if (!expect(node, NodeKind::mapping, path)) {
            return;
        }
        MappingReader reader(*this, node, path);
        const Node* liveness = reader.optional("liveness");
        const Node* readiness = reader.optional("readiness");
        reader.finish();
        if (liveness != nullptr) {
            out.liveness = read_probe(*liveness, child_path(path, "liveness"), network, ports_valid, true);
        }
        if (readiness != nullptr) {
            out.readiness = read_probe(*readiness, child_path(path, "readiness"), network, ports_valid, false);
        }
    }

    // Resolves a probe port given by number or by name against spec.network.ports.
    std::optional<std::uint16_t> read_probe_port(const Node& node, const std::string& path,
                                                 const NetworkIdentity& network, bool ports_valid) {
        const PortSpec* match = nullptr;
        std::string label;
        if (node.is(NodeKind::integer)) {
            auto number = read_uint(node, path, 1, 65535);
            if (!number) {
                return std::nullopt;
            }
            if (!ports_valid) {
                return static_cast<std::uint16_t>(*number);
            }
            label = "port " + std::to_string(*number);
            for (const PortSpec& port : network.ports) {
                if (port.port == *number && (match == nullptr || port.protocol == Protocol::tcp)) {
                    match = &port;
                }
            }
            if (match == nullptr) {
                error(DiagnosticCode::unresolved_reference, path, node.location(),
                      label + " is not declared in spec.network.ports",
                      "declare it under spec.network.ports or reference an existing port by name");
                return std::nullopt;
            }
        } else if (node.is(NodeKind::string)) {
            if (!ports_valid) {
                return std::nullopt;
            }
            const std::string& name = node.as_string();
            label = "port " + in_quotes(name);
            std::vector<std::string_view> names;
            for (const PortSpec& port : network.ports) {
                names.push_back(port.name);
                if (port.name == name) {
                    match = &port;
                }
            }
            if (match == nullptr) {
                std::string hint = "declare it under spec.network.ports";
                if (const auto suggestion = detail::closest_match(name, names)) {
                    hint = "did you mean " + in_quotes(*suggestion) + "?";
                }
                error(DiagnosticCode::unresolved_reference, path, node.location(),
                      "probe references unknown " + label, std::move(hint));
                return std::nullopt;
            }
        } else {
            error(DiagnosticCode::type_mismatch, path, node.location(),
                  "expected a port number or the name of a port in spec.network.ports, found " + describe_node(node));
            return std::nullopt;
        }
        if (match->protocol != Protocol::tcp) {
            error(DiagnosticCode::invalid_value, path, node.location(),
                  label + " uses " + std::string(to_string(match->protocol)) + "; HTTP and TCP probes require a tcp port");
            return std::nullopt;
        }
        return match->port;
    }

    std::optional<HealthProbe> read_probe(const Node& node, const std::string& path, const NetworkIdentity& network,
                                          bool ports_valid, bool liveness) {
        if (!expect(node, NodeKind::mapping, path)) {
            return std::nullopt;
        }
        const std::size_t errors_before = error_count();
        MappingReader reader(*this, node, path);
        const Node* http = reader.optional("http");
        const Node* tcp = reader.optional("tcp");
        const Node* exec = reader.optional("exec");
        const Node* initial_delay = reader.optional("initialDelay");
        const Node* period = reader.optional("period");
        const Node* timeout = reader.optional("timeout");
        const Node* failure_threshold = reader.optional("failureThreshold");
        const Node* success_threshold = reader.optional("successThreshold");
        reader.finish();

        HealthProbe probe;
        std::vector<const Node*> actions;
        for (const Node* action : {http, tcp, exec}) {
            if (action != nullptr) {
                actions.push_back(action);
            }
        }
        if (actions.empty()) {
            error(DiagnosticCode::missing_field, path, node.location(),
                  "probe must define exactly one action: 'http', 'tcp' or 'exec'");
        } else if (actions.size() > 1) {
            error(DiagnosticCode::conflicting_fields, path, actions[1]->location(),
                  "probe defines more than one action", "choose exactly one of 'http', 'tcp' or 'exec'");
        } else if (http != nullptr) {
            const std::string http_path = child_path(path, "http");
            if (expect(*http, NodeKind::mapping, http_path)) {
                MappingReader http_reader(*this, *http, http_path);
                const Node* port = http_reader.required("port");
                const Node* request_path = http_reader.optional("path");
                const Node* expect_status = http_reader.optional("expectStatus");
                http_reader.finish();
                HttpProbe action;
                if (port != nullptr) {
                    if (auto value = read_probe_port(*port, child_path(http_path, "port"), network, ports_valid)) {
                        action.port = *value;
                    }
                }
                if (request_path != nullptr) {
                    const std::string field = child_path(http_path, "path");
                    if (auto value = read_string(*request_path, field)) {
                        if (auto problem = http_path_error(*value)) {
                            error(DiagnosticCode::invalid_value, field, request_path->location(), *problem);
                        } else {
                            action.path = std::move(*value);
                        }
                    }
                }
                if (expect_status != nullptr) {
                    if (auto value = read_uint(*expect_status, child_path(http_path, "expectStatus"), 100, 599)) {
                        action.expect_status = static_cast<std::uint16_t>(*value);
                    }
                }
                probe.action = std::move(action);
            }
        } else if (tcp != nullptr) {
            const std::string tcp_path = child_path(path, "tcp");
            if (expect(*tcp, NodeKind::mapping, tcp_path)) {
                MappingReader tcp_reader(*this, *tcp, tcp_path);
                const Node* port = tcp_reader.required("port");
                tcp_reader.finish();
                TcpProbe action;
                if (port != nullptr) {
                    if (auto value = read_probe_port(*port, child_path(tcp_path, "port"), network, ports_valid)) {
                        action.port = *value;
                    }
                }
                probe.action = action;
            }
        } else {
            const std::string exec_path = child_path(path, "exec");
            if (expect(*exec, NodeKind::mapping, exec_path)) {
                MappingReader exec_reader(*this, *exec, exec_path);
                const Node* command = exec_reader.required("command");
                exec_reader.finish();
                ExecProbe action;
                if (command != nullptr) {
                    const std::string command_path = child_path(exec_path, "command");
                    if (expect(*command, NodeKind::sequence, command_path,
                               "write the command as a list of arguments, e.g. [\"/bin/check\", \"--quick\"]")) {
                        if (command->items().empty()) {
                            error(DiagnosticCode::invalid_value, command_path, command->location(),
                                  "command must contain at least the executable");
                        }
                        for (std::size_t i = 0; i < command->items().size(); ++i) {
                            const Node& argument = command->items()[i];
                            const std::string argument_path = index_path(command_path, i);
                            if (auto value = read_string(argument, argument_path)) {
                                if (i == 0 && value->empty()) {
                                    error(DiagnosticCode::invalid_value, argument_path, argument.location(),
                                          "executable must not be empty");
                                }
                                action.command.push_back(std::move(*value));
                            }
                        }
                    }
                }
                probe.action = std::move(action);
            }
        }

        if (initial_delay != nullptr) {
            if (auto value = read_duration(*initial_delay, child_path(path, "initialDelay"), true)) {
                probe.initial_delay = *value;
            }
        }
        bool timing_valid = true;
        if (period != nullptr) {
            if (auto value = read_duration(*period, child_path(path, "period"), false)) {
                probe.period = *value;
            } else {
                timing_valid = false;
            }
        }
        if (timeout != nullptr) {
            if (auto value = read_duration(*timeout, child_path(path, "timeout"), false)) {
                probe.timeout = *value;
            } else {
                timing_valid = false;
            }
        }
        if (timing_valid && probe.timeout > probe.period) {
            const Node* anchor = timeout != nullptr ? timeout : period;
            error(DiagnosticCode::conflicting_fields, child_path(path, "timeout"), anchor->location(),
                  "timeout (" + format_duration(probe.timeout) + ") must not exceed period (" +
                      format_duration(probe.period) + ")");
        }
        if (failure_threshold != nullptr) {
            if (auto value = read_uint(*failure_threshold, child_path(path, "failureThreshold"), 1, kMaxThreshold)) {
                probe.failure_threshold = static_cast<std::uint32_t>(*value);
            }
        }
        if (success_threshold != nullptr) {
            const std::string field = child_path(path, "successThreshold");
            if (auto value = read_uint(*success_threshold, field, 1, kMaxThreshold)) {
                if (liveness && *value != 1) {
                    error(DiagnosticCode::invalid_value, field, success_threshold->location(),
                          "liveness probes must use successThreshold 1",
                          "a single success proves the service is alive; use a readiness probe to require more");
                } else {
                    probe.success_threshold = static_cast<std::uint32_t>(*value);
                }
            }
        }
        if (error_count() != errors_before) {
            return std::nullopt;
        }
        return probe;
    }

    void read_failover(const Node& node, const std::string& path, FailoverPolicy& out) {
        if (!expect(node, NodeKind::mapping, path)) {
            return;
        }
        MappingReader reader(*this, node, path);
        const Node* strategy = reader.required("strategy");
        const Node* max_restarts = reader.optional("maxRestarts");
        const Node* restart_window = reader.optional("restartWindow");
        const Node* backoff = reader.optional("backoff");
        const Node* standby = reader.optional("standby");
        reader.finish();

        std::optional<FailoverStrategy> chosen;
        if (strategy != nullptr) {
            chosen = read_enum(*strategy, child_path(path, "strategy"), kFailoverStrategies);
            if (chosen) {
                out.strategy = *chosen;
            }
        }
        if (max_restarts != nullptr) {
            if (auto value = read_uint(*max_restarts, child_path(path, "maxRestarts"), 0, kMaxRestarts)) {
                out.max_restarts = static_cast<std::uint32_t>(*value);
            }
        }
        if (restart_window != nullptr) {
            if (auto value = read_duration(*restart_window, child_path(path, "restartWindow"), false)) {
                out.restart_window = *value;
            }
        }
        if (backoff != nullptr) {
            read_backoff(*backoff, child_path(path, "backoff"), out.backoff);
        }
        if (standby != nullptr) {
            const std::string standby_path = child_path(path, "standby");
            if (expect(*standby, NodeKind::mapping, standby_path)) {
                MappingReader standby_reader(*this, *standby, standby_path);
                const Node* replicas = standby_reader.optional("replicas");
                const Node* mode = standby_reader.optional("mode");
                standby_reader.finish();
                StandbyPolicy policy;
                if (replicas != nullptr) {
                    if (auto value = read_uint(*replicas, child_path(standby_path, "replicas"), 1, kMaxStandbyReplicas)) {
                        policy.replicas = static_cast<std::uint32_t>(*value);
                    }
                }
                if (mode != nullptr) {
                    if (auto value = read_enum(*mode, child_path(standby_path, "mode"), kStandbyModes)) {
                        policy.mode = *value;
                    }
                }
                out.standby = policy;
            }
        }

        if (!chosen) {
            return;
        }
        const std::string strategy_name(to_string(*chosen));
        if (*chosen == FailoverStrategy::standby && standby == nullptr) {
            error(DiagnosticCode::missing_field, path, node.location(),
                  "strategy 'standby' requires a 'standby' section", "add e.g. 'standby: {replicas: 1, mode: warm}'");
        }
        if (*chosen != FailoverStrategy::standby && standby != nullptr) {
            error(DiagnosticCode::conflicting_fields, child_path(path, "standby"), standby->location(),
                  "a 'standby' section requires strategy 'standby', but strategy is " + in_quotes(strategy_name));
        }
        if (*chosen == FailoverStrategy::none) {
            const std::array<std::pair<std::string_view, const Node*>, 3> ignored{{
                {"maxRestarts", max_restarts},
                {"restartWindow", restart_window},
                {"backoff", backoff},
            }};
            for (const auto& [field, field_node] : ignored) {
                if (field_node != nullptr) {
                    warning(DiagnosticCode::ineffective_setting, child_path(path, field), field_node->location(),
                            in_quotes(field) + " has no effect when strategy is 'none'");
                }
            }
        }
        if (*chosen == FailoverStrategy::restart && max_restarts != nullptr && out.max_restarts == 0) {
            warning(DiagnosticCode::ineffective_setting, child_path(path, "maxRestarts"), max_restarts->location(),
                    "strategy 'restart' with maxRestarts 0 never restarts the service",
                    "use strategy 'none' to disable failover explicitly");
        }
    }

    void read_backoff(const Node& node, const std::string& path, Backoff& out) {
        if (!expect(node, NodeKind::mapping, path)) {
            return;
        }
        MappingReader reader(*this, node, path);
        const Node* initial = reader.optional("initial");
        const Node* max = reader.optional("max");
        const Node* multiplier = reader.optional("multiplier");
        reader.finish();

        bool bounds_valid = true;
        if (initial != nullptr) {
            if (auto value = read_duration(*initial, child_path(path, "initial"), false)) {
                out.initial = *value;
            } else {
                bounds_valid = false;
            }
        }
        if (max != nullptr) {
            if (auto value = read_duration(*max, child_path(path, "max"), false)) {
                out.max = *value;
            } else {
                bounds_valid = false;
            }
        }
        if (bounds_valid && out.max < out.initial) {
            const Node* anchor = max != nullptr ? max : initial;
            error(DiagnosticCode::conflicting_fields, child_path(path, "max"), anchor->location(),
                  "backoff max (" + format_duration(out.max) + ") must not be less than initial (" +
                      format_duration(out.initial) + ")");
        }
        if (multiplier != nullptr) {
            const std::string field = child_path(path, "multiplier");
            double value = 0.0;
            bool numeric = true;
            if (multiplier->is(NodeKind::integer)) {
                value = static_cast<double>(multiplier->as_integer());
            } else if (multiplier->is(NodeKind::floating)) {
                value = multiplier->as_float();
            } else {
                numeric = false;
                error(DiagnosticCode::type_mismatch, field, multiplier->location(),
                      "expected a number, found " + describe_node(*multiplier));
            }
            if (numeric) {
                if (!std::isfinite(value) || value < 1.0 || value > 10.0) {
                    error(DiagnosticCode::out_of_range, field, multiplier->location(),
                          "backoff multiplier must be between 1.0 and 10.0, got " + detail::format_double(value));
                } else {
                    out.multiplier = value;
                }
            }
        }
    }

};

}  // namespace

std::string_view to_string(CpuArchitecture value) noexcept { return enum_name(kCpuArchitectures, value); }
std::string_view to_string(GpuVendor value) noexcept { return enum_name(kGpuVendors, value); }
std::string_view to_string(Protocol value) noexcept { return enum_name(kProtocols, value); }
std::string_view to_string(FailoverStrategy value) noexcept { return enum_name(kFailoverStrategies, value); }
std::string_view to_string(StandbyMode value) noexcept { return enum_name(kStandbyModes, value); }


DocumentResult parse_document(std::string_view text, Format format) {
    return detail::parse_document(text, format);
}

Format detect_format(const std::filesystem::path& path, std::string_view text) noexcept {
    return detail::format_for(path, Format::auto_detect, text);
}

ContractResult validate_contract(const Node& root) {
    ContractResult result;
    ContractValidator validator(result.diagnostics);
    result.contract = validator.run(root);
    detail::sort_by_position(result.diagnostics);
    return result;
}

ContractResult parse_contract(std::string_view text, Format format) {
    DocumentResult document = detail::parse_document(text, format);
    if (!document.root) {
        ContractResult result;
        result.diagnostics = std::move(document.diagnostics);
        return result;
    }
    return validate_contract(*document.root);
}

ContractResult load_contract(const std::filesystem::path& path, Format format) {
    std::string text;
    if (auto failure = detail::read_source_file(path, kMaxContractFileBytes, text)) {
        ContractResult result;
        result.diagnostics.push_back(std::move(*failure));
        return result;
    }
    ContractResult result = parse_contract(text, detail::format_for(path, format, text));
    result.source_text = std::move(text);
    return result;
}

}  // namespace blackbox::contracts
