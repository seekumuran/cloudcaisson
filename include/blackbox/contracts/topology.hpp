#pragma once

// Topology documents describe a deployment: which contract files belong to it and the
// shape of the nodes it runs on.
//
//   apiVersion: blackbox/v1
//   kind: Topology
//   metadata:
//     name: prod-east
//   spec:
//     contracts:            # files or directories, relative to the topology file
//       - services/
//       - extra/gateway.yaml
//     nodes:                # capacity of each (identical) node
//       cpu: 32
//       memory: 128GiB
//       vram: 80GiB         # optional, total per node
//       gpus: 1             # optional
//       nvme: 4TiB          # optional
//       count: 12           # optional upper bound on available nodes

#include "blackbox/contracts/contract.hpp"
#include "blackbox/contracts/diagnostic.hpp"
#include "blackbox/contracts/document.hpp"
#include "blackbox/contracts/resolution.hpp"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace blackbox::contracts {

inline constexpr std::string_view kTopologyKind{"Topology"};

struct ContractReference {
    std::string path;         ///< As written in the topology (UTF-8).
    SourceLocation location;  ///< Position of the entry in the topology source.
};

struct NodePool {
    ResourceEnvelope capacity;           ///< Per node.
    std::optional<std::uint32_t> count;  ///< Available nodes; unbounded when absent.
};

struct Topology {
    std::string api_version;
    std::string name;
    std::vector<ContractReference> contracts;
    NodePool nodes;
};

struct TopologyResult {
    std::optional<Topology> topology;  ///< Present only when the document has no errors.
    std::vector<Diagnostic> diagnostics;
    std::string source_text;  ///< Filled by load_topology() and load_deployment().

    [[nodiscard]] bool ok() const noexcept { return topology.has_value(); }
};

[[nodiscard]] TopologyResult validate_topology(const Node& root);
[[nodiscard]] TopologyResult parse_topology(std::string_view text, Format format = Format::auto_detect);
[[nodiscard]] TopologyResult load_topology(const std::filesystem::path& path, Format format = Format::auto_detect);

struct LoadedContract {
    std::filesystem::path path;
    ContractResult result;
};

/// A topology together with every contract it references.
struct Deployment {
    std::filesystem::path topology_path;
    /// Includes errors about contract references (missing files, empty directories),
    /// located at the offending `spec.contracts` entry.
    TopologyResult topology;
    std::vector<LoadedContract> contracts;  ///< Directory entries expand to their *.yaml/*.yml/*.json files, sorted.

    /// True when the topology and every contract are free of errors.
    [[nodiscard]] bool ok() const noexcept;
    /// The successfully parsed contracts, in load order.
    [[nodiscard]] std::vector<ServiceContract> services() const;
};

/// Loads a topology file and every contract it references. Relative contract paths are
/// resolved against the topology file's directory; directories are expanded
/// (non-recursively); a file referenced twice is loaded once (with a warning).
[[nodiscard]] Deployment load_deployment(const std::filesystem::path& topology_path);

}  // namespace blackbox::contracts
