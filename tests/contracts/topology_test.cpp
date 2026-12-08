#include "blackbox/contracts/quantities.hpp"
#include "blackbox/contracts/topology.hpp"

#include "fixtures.hpp"
#include "test_support.hpp"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <system_error>

namespace {

using namespace blackbox::contracts;
using blackbox::contracts::testing::find_diagnostic;
using blackbox::contracts::testing::render;
using blackbox::contracts::testing::replace_once;

constexpr std::uint64_t kGiB = std::uint64_t{1} << 30u;

constexpr std::string_view kTopology = R"yaml(apiVersion: blackbox/v1
kind: Topology
metadata:
  name: prod-east
spec:
  contracts:
    - services/
    - extra/gateway.yaml
  nodes:
    cpu: 32
    memory: 128GiB
    vram: 80GiB
    gpus: 1
    nvme: 4TiB
    count: 12
)yaml";

::testing::AssertionResult reports(std::string_view text, DiagnosticCode code, std::string_view path,
                                   std::string_view fragment = {}) {
    const TopologyResult result = parse_topology(text);
    const Diagnostic* d = find_diagnostic(result.diagnostics, code, path);
    if (d == nullptr) {
        return ::testing::AssertionFailure() << "no " << to_string(code) << " at '" << path << "':\n"
                                             << render(result.diagnostics, text);
    }
    if (d->message.find(fragment) == std::string::npos && d->hint.find(fragment) == std::string::npos) {
        return ::testing::AssertionFailure() << "'" << d->message << "' / '" << d->hint << "' lacks '" << fragment << "'";
    }
    return ::testing::AssertionSuccess();
}

TEST(Topology, ParsesAllFields) {
    const TopologyResult result = parse_topology(kTopology);
    ASSERT_TRUE(result.ok()) << render(result.diagnostics, kTopology);
    const Topology& t = *result.topology;
    EXPECT_EQ(t.name, "prod-east");
    ASSERT_EQ(t.contracts.size(), 2u);
    EXPECT_EQ(t.contracts[0].path, "services/");
    EXPECT_EQ(t.contracts[1].location.line, 8u);
    EXPECT_EQ(t.nodes.capacity, (ResourceEnvelope{32'000, 128 * kGiB, 80 * kGiB, 1, 4096 * kGiB}));
    EXPECT_EQ(t.nodes.count, 12u);
}

TEST(Topology, OptionalNodeFieldsDefaultToZero) {
    const std::string text = "apiVersion: blackbox/v1\nkind: Topology\nmetadata: {name: t}\n"
                             "spec:\n  contracts: [a.yaml]\n  nodes: {cpu: 0.5, memory: 512MiB}\n";
    const TopologyResult result = parse_topology(text);
    ASSERT_TRUE(result.ok()) << render(result.diagnostics, text);
    EXPECT_EQ(result.topology->nodes.capacity, (ResourceEnvelope{500, 512u << 20u, 0, 0, 0}));
    EXPECT_FALSE(result.topology->nodes.count.has_value());
}

TEST(Topology, SchemaErrors) {
    const std::string base(kTopology);
    EXPECT_TRUE(reports(replace_once(base, "kind: Topology", "kind: ServiceContract"), DiagnosticCode::invalid_value,
                        "kind", "this is a service contract"));
    EXPECT_TRUE(reports(replace_once(base, "  contracts:\n    - services/\n    - extra/gateway.yaml\n", "  contracts: services/\n"),
                        DiagnosticCode::type_mismatch, "spec.contracts", "expected a sequence"));
    EXPECT_TRUE(reports(replace_once(base, "  contracts:\n    - services/\n    - extra/gateway.yaml\n", "  contracts: []\n"),
                        DiagnosticCode::invalid_value, "spec.contracts", "at least one"));
    EXPECT_TRUE(reports(replace_once(base, "extra/gateway.yaml", "services/"), DiagnosticCode::duplicate_entry,
                        "spec.contracts[1]"));
    EXPECT_TRUE(reports(replace_once(base, "extra/gateway.yaml", "''"), DiagnosticCode::invalid_value,
                        "spec.contracts[1]", "must not be empty"));
    EXPECT_TRUE(reports(replace_once(base, "    gpus: 1\n", ""), DiagnosticCode::conflicting_fields, "spec.nodes",
                        "both 'vram' and 'gpus'"));
    EXPECT_TRUE(reports(replace_once(base, "gpus: 1", "gpus: 65"), DiagnosticCode::out_of_range, "spec.nodes.gpus"));
    EXPECT_TRUE(reports(replace_once(base, "count: 12", "count: 0"), DiagnosticCode::out_of_range, "spec.nodes.count"));
    EXPECT_TRUE(reports(replace_once(base, "cpu: 32", "cpus: 32"), DiagnosticCode::unknown_field, "spec.nodes",
                        "did you mean 'cpu'?"));
    EXPECT_TRUE(reports(replace_once(base, "    memory: 128GiB\n", ""), DiagnosticCode::missing_field, "spec.nodes",
                        "'memory'"));
    EXPECT_TRUE(reports(replace_once(base, "name: prod-east", "name: Prod"), DiagnosticCode::invalid_value,
                        "metadata.name"));
}

class DeploymentFiles : public ::testing::Test {
protected:
    void SetUp() override {
        std::random_device seed;
        root_ = std::filesystem::temp_directory_path() / ("bb-topology-test-" + std::to_string(seed()));
        std::filesystem::create_directories(root_ / "services");
    }
    void TearDown() override {
        std::error_code ignored;
        std::filesystem::remove_all(root_, ignored);
    }
    void write(const std::string& relative, std::string_view content) const {
        const auto path = root_ / relative;
        std::filesystem::create_directories(path.parent_path());
        std::ofstream(path, std::ios::binary) << content;
    }
    static std::string contract(const std::string& name) {
        return replace_once(fixtures::kBaseYaml, "name: svc", "name: " + name);
    }
    static std::string topology(const std::string& contracts_block) {
        return "apiVersion: blackbox/v1\nkind: Topology\nmetadata:\n  name: test\nspec:\n  contracts:\n" +
               contracts_block + "  nodes:\n    cpu: 8\n    memory: 32GiB\n";
    }
    std::filesystem::path root_;
};

TEST_F(DeploymentFiles, ExpandsDirectoriesAndResolvesRelativePaths) {
    write("services/b.yaml", contract("bravo"));
    write("services/a.yml", contract("alpha"));
    write("services/notes.md", "# not a contract");
    write("extra/c.json", R"({"apiVersion": "blackbox/v1", "kind": "ServiceContract", "metadata": {"name": "charlie"},
        "spec": {"resources": {"cpu": {"cores": 1}, "memory": {"size": "1GiB"}},
                 "network": {"hostname": "charlie.internal"}}})");
    write("topology.yaml", topology("    - services\n    - extra/c.json\n"));

    const Deployment deployment = load_deployment(root_ / "topology.yaml");
    ASSERT_TRUE(deployment.ok()) << render(deployment.topology.diagnostics);
    ASSERT_EQ(deployment.contracts.size(), 3u);
    EXPECT_EQ(deployment.contracts[0].path.filename(), "a.yml");
    EXPECT_EQ(deployment.contracts[1].path.filename(), "b.yaml");
    EXPECT_EQ(deployment.contracts[2].path.filename(), "c.json");
    const auto services = deployment.services();
    ASSERT_EQ(services.size(), 3u);
    EXPECT_EQ(services[2].metadata.name, "charlie");
    EXPECT_FALSE(deployment.topology.source_text.empty());
}

TEST_F(DeploymentFiles, ReferencingAFileTwiceWarns) {
    write("services/a.yaml", contract("alpha"));
    write("topology.yaml", topology("    - services/\n    - ./services/a.yaml\n"));
    const Deployment deployment = load_deployment(root_ / "topology.yaml");
    EXPECT_TRUE(deployment.ok()) << render(deployment.topology.diagnostics);
    EXPECT_EQ(deployment.contracts.size(), 1u);
    const Diagnostic* d =
        find_diagnostic(deployment.topology.diagnostics, DiagnosticCode::ineffective_setting, "spec.contracts[1]");
    ASSERT_NE(d, nullptr);
    EXPECT_EQ(d->severity, Severity::warning);
}

TEST_F(DeploymentFiles, ReportsMissingPathsAndEmptyDirectoriesAtTheirEntry) {
    std::filesystem::create_directories(root_ / "empty");
    write("topology.yaml", topology("    - missing.yaml\n    - empty\n"));
    const Deployment deployment = load_deployment(root_ / "topology.yaml");
    EXPECT_FALSE(deployment.ok());
    const Diagnostic* missing =
        find_diagnostic(deployment.topology.diagnostics, DiagnosticCode::io_error, "spec.contracts[0]");
    ASSERT_NE(missing, nullptr) << render(deployment.topology.diagnostics);
    EXPECT_EQ(missing->message, "contract path 'missing.yaml' does not exist");
    EXPECT_EQ(missing->location.line, 7u);
    EXPECT_EQ(missing->location.column, 7u);
    const Diagnostic* empty =
        find_diagnostic(deployment.topology.diagnostics, DiagnosticCode::invalid_value, "spec.contracts[1]");
    ASSERT_NE(empty, nullptr);
    EXPECT_NE(empty->message.find("contains no contract files"), std::string::npos);
}

TEST_F(DeploymentFiles, InvalidContractsMakeTheDeploymentInvalid) {
    write("services/good.yaml", contract("good"));
    write("services/bad.yaml", replace_once(contract("bad"), "cores: 1", "cores: 0"));
    write("topology.yaml", topology("    - services/\n"));
    const Deployment deployment = load_deployment(root_ / "topology.yaml");
    EXPECT_FALSE(deployment.ok());
    ASSERT_EQ(deployment.contracts.size(), 2u);
    EXPECT_FALSE(deployment.contracts[0].result.ok());  // bad.yaml sorts first
    ASSERT_EQ(deployment.services().size(), 1u);
    EXPECT_EQ(deployment.services()[0].metadata.name, "good");
}

TEST_F(DeploymentFiles, MissingTopologyFile) {
    const Deployment deployment = load_deployment(root_ / "absent.yaml");
    EXPECT_FALSE(deployment.ok());
    ASSERT_EQ(deployment.topology.diagnostics.size(), 1u);
    EXPECT_EQ(deployment.topology.diagnostics[0].code, DiagnosticCode::io_error);
}

TEST(PublicHelpers, FormatByteSizeRoundTrips) {
    EXPECT_EQ(format_byte_size(0), "0B");
    EXPECT_EQ(format_byte_size(1000), "1000B");
    EXPECT_EQ(format_byte_size(16 * kGiB), "16GiB");
    EXPECT_EQ(format_byte_size(1536 * kGiB), "1536GiB");
    EXPECT_EQ(format_byte_size(std::uint64_t{3} << 50u), "3PiB");
    for (const std::uint64_t value : {std::uint64_t{1}, std::uint64_t{1023}, std::uint64_t{1} << 40u, UINT64_MAX}) {
        EXPECT_EQ(parse_byte_size(format_byte_size(value)).value, value);
    }
}

TEST(PublicHelpers, ClosestMatchAndFormatDetection) {
    const std::string_view names[] = {"validate", "plan", "inspect"};
    EXPECT_EQ(closest_match("valdate", names), "validate");
    EXPECT_FALSE(closest_match("zzzzzz", names).has_value());
    EXPECT_EQ(detect_format("x.json", "a: 1"), Format::json);
    EXPECT_EQ(detect_format("x.yml", "{}"), Format::yaml);
    EXPECT_EQ(detect_format("x.txt", "  {}"), Format::json);
    EXPECT_EQ(detect_format("x", "a: 1"), Format::yaml);
    EXPECT_TRUE(parse_document("a: [1, 2]").root.has_value());
}

}  // namespace
