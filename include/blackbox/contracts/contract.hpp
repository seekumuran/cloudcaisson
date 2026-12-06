#pragma once

#include "blackbox/contracts/diagnostic.hpp"
#include "blackbox/contracts/document.hpp"
#include "blackbox/contracts/network_address.hpp"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace blackbox::contracts {

inline constexpr std::string_view kApiVersion{"blackbox/v1"};
inline constexpr std::string_view kContractKind{"ServiceContract"};
inline constexpr std::uintmax_t kMaxContractFileBytes = 16u * 1024u * 1024u;

using Milliseconds = std::chrono::milliseconds;

enum class CpuArchitecture : std::uint8_t { any, x86_64, aarch64 };
enum class GpuVendor : std::uint8_t { any, nvidia, amd, intel };
enum class Protocol : std::uint8_t { tcp, udp };
enum class FailoverStrategy : std::uint8_t { none, restart, migrate, standby };
enum class StandbyMode : std::uint8_t { hot, warm, cold };

[[nodiscard]] std::string_view to_string(CpuArchitecture value) noexcept;
[[nodiscard]] std::string_view to_string(GpuVendor value) noexcept;
[[nodiscard]] std::string_view to_string(Protocol value) noexcept;
[[nodiscard]] std::string_view to_string(FailoverStrategy value) noexcept;
[[nodiscard]] std::string_view to_string(StandbyMode value) noexcept;

struct Metadata {
    std::string name;
    std::map<std::string, std::string> labels;
};

struct CpuRequirement {
    std::uint32_t millicores{0};
    CpuArchitecture architecture{CpuArchitecture::any};
};

struct MemoryRequirement {
    std::uint64_t bytes{0};
};

struct VramRequirement {
    std::uint64_t bytes_per_device{0};
    std::uint32_t devices{1};
    GpuVendor vendor{GpuVendor::any};
};

struct NvmeVolume {
    std::string name;
    std::uint64_t capacity_bytes{0};
    std::string mount_path;
    std::optional<std::uint64_t> min_iops;
    bool persistent{true};
};

struct Resources {
    CpuRequirement cpu;
    MemoryRequirement memory;
    std::optional<VramRequirement> vram;
    std::vector<NvmeVolume> nvme;
};

struct PortSpec {
    std::string name;
    std::uint16_t port{0};
    Protocol protocol{Protocol::tcp};
};

struct NetworkIdentity {
    std::string hostname;
    std::vector<IpPrefix> addresses;
    std::vector<PortSpec> ports;
};

struct HttpProbe {
    std::uint16_t port{0};  ///< Resolved port number (named references are resolved during validation).
    std::string path{"/"};
    std::uint16_t expect_status{200};
};

struct TcpProbe {
    std::uint16_t port{0};
};

struct ExecProbe {
    std::vector<std::string> command;
};

struct HealthProbe {
    std::variant<HttpProbe, TcpProbe, ExecProbe> action;
    Milliseconds initial_delay{0};
    Milliseconds period{10'000};
    Milliseconds timeout{1'000};
    std::uint32_t failure_threshold{3};
    std::uint32_t success_threshold{1};
};

struct HealthChecks {
    std::optional<HealthProbe> liveness;
    std::optional<HealthProbe> readiness;
};

struct Backoff {
    Milliseconds initial{1'000};
    Milliseconds max{300'000};
    double multiplier{2.0};
};

struct StandbyPolicy {
    std::uint32_t replicas{1};
    StandbyMode mode{StandbyMode::warm};
};

struct FailoverPolicy {
    FailoverStrategy strategy{FailoverStrategy::restart};
    std::uint32_t max_restarts{3};
    Milliseconds restart_window{600'000};
    Backoff backoff;
    std::optional<StandbyPolicy> standby;
};

/// A placement rule relative to another service (spec.placement.affinity / antiAffinity).
struct ServiceAffinity {
    std::string service;
    bool required{true};       ///< Hard constraint; otherwise a scoring preference.
    std::uint32_t weight{100};  ///< 1..100, for preferences only.
    SourceLocation location;
};

/// Where and how many instances run (spec.placement). Every field is optional.
///
///   placement:
///     replicas: 3                  # active instances (1..64, default 1)
///     priority: 500                # 0..1000; higher may preempt lower when capacity is short
///     spreadReplicas: true         # instances on distinct nodes (default true)
///     nodeSelector: {zone: a}      # node labels that must all match
///     affinity:                    # run next to these services
///       - feature-store            #   bare name = required
///       - {service: cache, required: false, weight: 40}
///     antiAffinity:                # never (or preferably not) next to these
///       - postgres
struct Placement {
    std::uint32_t replicas{1};
    std::uint32_t priority{0};
    bool spread_replicas{true};
    std::map<std::string, std::string> node_selector;
    std::vector<ServiceAffinity> affinity;
    std::vector<ServiceAffinity> anti_affinity;
};

/// A dependency on another service of the same deployment (spec.dependencies).
struct Dependency {
    std::string service;
    bool optional{false};     ///< Optional dependencies may be absent from the deployment.
    SourceLocation location;  ///< Position of the entry in this contract's source.
};

struct ServiceContract {
    std::string api_version;
    Metadata metadata;
    Resources resources;
    NetworkIdentity network;
    HealthChecks health;
    FailoverPolicy failover;
    std::vector<Dependency> dependencies;  ///< In declaration order; service names are unique.
    Placement placement;
};

enum class Format : std::uint8_t {
    auto_detect,  ///< JSON if the first significant character is '{' or '[', YAML otherwise.
    yaml,
    json,
};

struct ContractResult {
    std::optional<ServiceContract> contract;  ///< Present only when there are no errors (warnings allowed).
    std::vector<Diagnostic> diagnostics;      ///< Sorted by source position.
    std::string source_text;                  ///< Filled by load_contract() for rendering diagnostics.

    [[nodiscard]] bool ok() const noexcept { return contract.has_value(); }
};

/// Parses text as JSON or YAML without schema validation (auto_detect sniffs the content).
[[nodiscard]] DocumentResult parse_document(std::string_view text, Format format = Format::auto_detect);

/// The format load_contract() would use for this file: by extension (.json, .yaml, .yml),
/// otherwise by sniffing `text`.
[[nodiscard]] Format detect_format(const std::filesystem::path& path, std::string_view text) noexcept;

/// Parses and validates a contract held in memory.
[[nodiscard]] ContractResult parse_contract(std::string_view text, Format format = Format::auto_detect);

/// Validates an already-parsed document tree against the ServiceContract schema.
[[nodiscard]] ContractResult validate_contract(const Node& root);

/// Reads a contract file (at most kMaxContractFileBytes). With Format::auto_detect the
/// extension decides (.json, .yaml, .yml), falling back to content sniffing.
[[nodiscard]] ContractResult load_contract(const std::filesystem::path& path, Format format = Format::auto_detect);

}  // namespace blackbox::contracts
