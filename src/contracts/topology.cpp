#include "blackbox/contracts/topology.hpp"

#include "schema_support.hpp"
#include "source_file.hpp"

#include <algorithm>
#include <set>
#include <system_error>
#include <utility>

namespace blackbox::contracts {

namespace {

using detail::child_path;
using detail::describe_node;
using detail::in_quotes;
using detail::index_path;
using detail::MappingReader;
using detail::SchemaContext;

constexpr std::uint64_t kMaxNodeGpus = 64;
constexpr std::uint64_t kMaxNodeCount = 100'000;

class TopologyValidator : public SchemaContext {
public:
    using SchemaContext::SchemaContext;

    std::optional<Topology> run(const Node& root) {
        if (!root.is(NodeKind::mapping)) {
            error(DiagnosticCode::type_mismatch, "", root.location(),
                  "a topology must be a mapping at the top level, found " + describe_node(root));
            return std::nullopt;
        }
        Topology topology;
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
                          "unsupported apiVersion " + in_quotes(*value), "this parser supports " + in_quotes(kApiVersion));
                } else {
                    topology.api_version = std::move(*value);
                }
            }
        }
        if (kind != nullptr) {
            if (auto value = read_string(*kind, "kind"); value && *value != kTopologyKind) {
                std::string hint = "expected " + in_quotes(kTopologyKind);
                if (*value == kContractKind) {
                    hint = "this is a service contract; list it under spec.contracts of a Topology instead";
                }
                error(DiagnosticCode::invalid_value, "kind", kind->location(), "unsupported kind " + in_quotes(*value),
                      std::move(hint));
            }
        }
        if (metadata != nullptr && expect(*metadata, NodeKind::mapping, "metadata")) {
            MappingReader reader(*this, *metadata, "metadata");
            const Node* name = reader.required("name");
            reader.finish();
            if (name != nullptr) {
                if (auto value = read_dns_label(*name, "metadata.name")) {
                    topology.name = std::move(*value);
                }
            }
        }
        if (spec != nullptr && expect(*spec, NodeKind::mapping, "spec")) {
            MappingReader reader(*this, *spec, "spec");
            const Node* contracts = reader.required("contracts");
            const Node* nodes = reader.required("nodes");
            reader.finish();
            if (contracts != nullptr) {
                read_contracts(*contracts, "spec.contracts", topology.contracts);
            }
            if (nodes != nullptr) {
                read_nodes(*nodes, "spec.nodes", topology.nodes);
            }
        }
        if (error_count() != 0) {
            return std::nullopt;
        }
        return topology;
    }

private:
    void read_contracts(const Node& node, const std::string& path, std::vector<ContractReference>& out) {
        if (!expect(node, NodeKind::sequence, path, "list contract files or directories as '- path' entries")) {
            return;
        }
        if (node.items().empty()) {
            error(DiagnosticCode::invalid_value, path, node.location(),
                  "a topology must reference at least one contract file or directory");
            return;
        }
        for (std::size_t i = 0; i < node.items().size(); ++i) {
            const Node& item = node.items()[i];
            const std::string item_path = index_path(path, i);
            auto value = read_string(item, item_path);
            if (!value) {
                continue;
            }
            if (value->empty()) {
                error(DiagnosticCode::invalid_value, item_path, item.location(), "contract path must not be empty");
                continue;
            }
            if (std::any_of(out.begin(), out.end(), [&](const ContractReference& r) { return r.path == *value; })) {
                error(DiagnosticCode::duplicate_entry, item_path, item.location(),
                      "contract path " + in_quotes(*value) + " is listed more than once");
                continue;
            }
            out.push_back(ContractReference{std::move(*value), item.location()});
        }
    }

    void read_nodes(const Node& node, const std::string& path, NodePool& out) {
        if (!expect(node, NodeKind::mapping, path)) {
            return;
        }
        MappingReader reader(*this, node, path);
        const Node* cpu = reader.required("cpu");
        const Node* memory = reader.required("memory");
        const Node* vram = reader.optional("vram");
        const Node* gpus = reader.optional("gpus");
        const Node* nvme = reader.optional("nvme");
        const Node* count = reader.optional("count");
        reader.finish();

        if (cpu != nullptr) {
            if (auto value = read_millicores(*cpu, child_path(path, "cpu"))) {
                out.capacity.cpu_millicores = *value;
            }
        }
        if (memory != nullptr) {
            if (auto value = read_byte_size(*memory, child_path(path, "memory"))) {
                out.capacity.memory_bytes = *value;
            }
        }
        bool gpu_fields_valid = true;
        if (vram != nullptr) {
            if (auto value = read_byte_size(*vram, child_path(path, "vram"), true)) {
                out.capacity.vram_bytes = *value;
            } else {
                gpu_fields_valid = false;
            }
        }
        if (gpus != nullptr) {
            if (auto value = read_uint(*gpus, child_path(path, "gpus"), 0, kMaxNodeGpus)) {
                out.capacity.gpu_devices = *value;
            } else {
                gpu_fields_valid = false;
            }
        }
        if (gpu_fields_valid && (out.capacity.vram_bytes == 0) != (out.capacity.gpu_devices == 0)) {
            const Node* anchor = vram != nullptr ? vram : gpus;
            error(DiagnosticCode::conflicting_fields, path, anchor->location(),
                  "nodes must declare both 'vram' and 'gpus', or neither",
                  "set 'gpus' to the number of devices and 'vram' to their combined memory");
        }
        if (nvme != nullptr) {
            if (auto value = read_byte_size(*nvme, child_path(path, "nvme"), true)) {
                out.capacity.nvme_bytes = *value;
            }
        }
        if (count != nullptr) {
            if (auto value = read_uint(*count, child_path(path, "count"), 1, kMaxNodeCount)) {
                out.count = static_cast<std::uint32_t>(*value);
            }
        }
    }
};

bool is_contract_file(const std::filesystem::directory_entry& entry) {
    std::error_code ec;
    if (!entry.is_regular_file(ec)) {
        return false;
    }
    const auto extension = entry.path().extension();
    return extension == ".yaml" || extension == ".yml" || extension == ".json";
}

std::filesystem::path identity_of(const std::filesystem::path& path) {
    std::error_code ec;
    std::filesystem::path canonical = std::filesystem::weakly_canonical(path, ec);
    return ec ? path.lexically_normal() : canonical;
}

}  // namespace

TopologyResult validate_topology(const Node& root) {
    TopologyResult result;
    TopologyValidator validator(result.diagnostics);
    result.topology = validator.run(root);
    detail::sort_by_position(result.diagnostics);
    return result;
}

TopologyResult parse_topology(std::string_view text, Format format) {
    DocumentResult document = detail::parse_document(text, format);
    if (!document.root) {
        TopologyResult result;
        result.diagnostics = std::move(document.diagnostics);
        return result;
    }
    return validate_topology(*document.root);
}

TopologyResult load_topology(const std::filesystem::path& path, Format format) {
    std::string text;
    if (auto failure = detail::read_source_file(path, kMaxContractFileBytes, text)) {
        TopologyResult result;
        result.diagnostics.push_back(std::move(*failure));
        return result;
    }
    TopologyResult result = parse_topology(text, detail::format_for(path, format, text));
    result.source_text = std::move(text);
    return result;
}

bool Deployment::ok() const noexcept {
    return topology.ok() && !has_errors(topology.diagnostics) &&
           std::all_of(contracts.begin(), contracts.end(), [](const LoadedContract& c) { return c.result.ok(); });
}

std::vector<ServiceContract> Deployment::services() const {
    std::vector<ServiceContract> services;
    for (const LoadedContract& loaded : contracts) {
        if (loaded.result.contract) {
            services.push_back(*loaded.result.contract);
        }
    }
    return services;
}

Deployment load_deployment(const std::filesystem::path& topology_path) {
    Deployment deployment;
    deployment.topology_path = topology_path;
    deployment.topology = load_topology(topology_path);
    if (!deployment.topology.ok()) {
        return deployment;
    }

    SchemaContext context(deployment.topology.diagnostics);
    const std::filesystem::path base = topology_path.parent_path();
    std::vector<std::filesystem::path> files;
    std::set<std::filesystem::path> seen;
    auto add_file = [&](const std::filesystem::path& file, const ContractReference& reference, const std::string& path) {
        if (!seen.insert(identity_of(file)).second) {
            context.warning(DiagnosticCode::ineffective_setting, path, reference.location,
                            "contract file '" + detail::display_path(file) + "' is already included");
            return;
        }
        files.push_back(file);
    };

    const auto& references = deployment.topology.topology->contracts;
    for (std::size_t i = 0; i < references.size(); ++i) {
        const ContractReference& reference = references[i];
        const std::string path = index_path("spec.contracts", i);
        const std::filesystem::path entry(std::u8string(reference.path.begin(), reference.path.end()));
        const std::filesystem::path resolved = entry.is_absolute() ? entry : base / entry;
        std::error_code ec;
        if (std::filesystem::is_directory(resolved, ec)) {
            std::vector<std::filesystem::path> found;
            for (const auto& item : std::filesystem::directory_iterator(resolved, ec)) {
                if (is_contract_file(item)) {
                    found.push_back(item.path());
                }
            }
            if (ec) {
                context.error(DiagnosticCode::io_error, path, reference.location,
                              "cannot list directory " + in_quotes(reference.path) + ": " + ec.message());
                continue;
            }
            if (found.empty()) {
                context.error(DiagnosticCode::invalid_value, path, reference.location,
                              "directory " + in_quotes(reference.path) + " contains no contract files",
                              "contract files end in .yaml, .yml or .json");
                continue;
            }
            std::sort(found.begin(), found.end());
            for (const auto& file : found) {
                add_file(file, reference, path);
            }
        } else if (std::filesystem::is_regular_file(resolved, ec)) {
            add_file(resolved, reference, path);
        } else {
            context.error(DiagnosticCode::io_error, path, reference.location,
                          "contract path " + in_quotes(reference.path) + " does not exist",
                          "paths are resolved relative to the topology file: " + detail::display_path(resolved));
        }
    }

    for (const auto& file : files) {
        deployment.contracts.push_back(LoadedContract{file, load_contract(file)});
    }
    return deployment;
}

}  // namespace blackbox::contracts
