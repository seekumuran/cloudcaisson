// In-process integration tests for bb-cli: real files on disk, the real bb-contracts
// pipeline, and assertions on exit status, stdout and stderr.

#include "cli_test_support.hpp"

#include "blackbox/contracts/contract.hpp"
#include "blackbox/contracts/document.hpp"
#include "blackbox/version.hpp"

#include <gtest/gtest.h>

namespace {

using namespace blackbox::cli;
using namespace blackbox::cli::testing;
using blackbox::contracts::Node;
using blackbox::contracts::NodeKind;

const std::string kExamples = BLACKBOX_EXAMPLES_DIR;
const std::string kExampleTopology = kExamples + "/deployment/topology.yaml";

// Parses JSON output with bb-contracts' own JSON parser.
Node parse_json_output(const std::string& text) {
    auto document = blackbox::contracts::parse_json(text);
    EXPECT_TRUE(document.root.has_value()) << "stdout is not valid JSON:\n" << text;
    return document.root ? *document.root : Node{};
}

std::vector<std::string> strings(const Node& sequence) {
    std::vector<std::string> out;
    for (const Node& item : sequence.items()) {
        out.push_back(item.as_string());
    }
    return out;
}

// ---------------------------------------------------------------------------- global behavior

TEST(Cli, NoArgumentsPrintsUsage) {
    const CliResult r = run_cli({});
    EXPECT_EQ(r.status, kExitUsage);
    EXPECT_TRUE(contains(r.err, "Usage: blackbox <command>"));
    EXPECT_TRUE(r.out.empty());
}

TEST(Cli, HelpListsEveryCommand) {
    for (const auto& flag : {"--help", "-h", "help"}) {
        const CliResult r = run_cli({flag});
        EXPECT_EQ(r.status, kExitSuccess);
        for (const char* command : {"validate", "plan", "inspect", "help", "version"}) {
            EXPECT_TRUE(contains(r.out, std::string("  ") + command)) << command;
        }
    }
}

TEST(Cli, NseCommandLine) {
    EXPECT_TRUE(contains(run_cli({"--help"}).out, "  nse "));
    const CliResult help = run_cli({"help", "nse"});
    EXPECT_EQ(help.status, kExitSuccess);
    EXPECT_TRUE(contains(help.out, "Usage: blackbox nse <subcommand>"));
    EXPECT_TRUE(contains(help.out, "NSE Data & Analytics"));
    EXPECT_EQ(run_cli({"nse", "--help"}).out, help.out);
    EXPECT_EQ(run_cli({"nse"}).status, kExitUsage);
    EXPECT_EQ(run_cli({"nse", "frobnicate"}).status, kExitUsage);
    EXPECT_EQ(run_cli({"nse", "ask", "--bogus", "x"}).status, kExitUsage);
    EXPECT_EQ(run_cli({"nse", "ask", "--approval=", "x"}).status, kExitUsage);
    EXPECT_EQ(run_cli({"nse", "ask", "--user"}).status, kExitUsage);
    // A state directory that was never reset: a clear failure, not a crash.
    const CliResult missing = run_cli({"nse", "status", "--state", "no-such-nse-state-dir"});
    EXPECT_EQ(missing.status, kExitFailure);
    EXPECT_TRUE(contains(missing.err, "secrets.json"));
}

TEST(Cli, CommandHelp) {
    for (const char* command : {"validate", "plan", "inspect"}) {
        const CliResult via_help = run_cli({"help", command});
        const CliResult via_flag = run_cli({command, "--help"});
        EXPECT_EQ(via_help.status, kExitSuccess);
        EXPECT_EQ(via_help.out, via_flag.out);
        EXPECT_TRUE(contains(via_help.out, std::string("Usage: blackbox ") + command));
    }
    EXPECT_EQ(run_cli({"help", "bogus"}).status, kExitUsage);
    EXPECT_EQ(run_cli({"help", "plan", "extra"}).status, kExitUsage);
}

TEST(Cli, Version) {
    const std::string expected = "blackbox " + std::string(blackbox::kVersionString) + "\n";
    EXPECT_EQ(run_cli({"--version"}).out, expected);
    EXPECT_EQ(run_cli({"version"}).out, expected);
    EXPECT_EQ(run_cli({"version", "x"}).status, kExitUsage);
}

TEST(Cli, UnknownCommandSuggestsCorrection) {
    const CliResult r = run_cli({"plna", "x"});
    EXPECT_EQ(r.status, kExitUsage);
    EXPECT_TRUE(contains(r.err, "unknown command 'plna' (did you mean 'plan'?)"));
    EXPECT_EQ(run_cli({"--frobnicate"}).status, kExitUsage);
}

TEST(Cli, OptionErrors) {
    CliResult r = run_cli({"validate", "--strcit", "a.yaml"});
    EXPECT_EQ(r.status, kExitUsage);
    EXPECT_TRUE(contains(r.err, "unknown option '--strcit' (did you mean '--strict'?)")) << r.err;
    EXPECT_TRUE(contains(r.err, "Run 'blackbox help validate' for usage."));

    r = run_cli({"plan", "--strict", "t.yaml"});
    EXPECT_EQ(r.status, kExitUsage);
    EXPECT_TRUE(contains(r.err, "unknown option '--strict'"));

    EXPECT_EQ(run_cli({"validate", "--format=xml", "a.yaml"}).status, kExitUsage);
    EXPECT_EQ(run_cli({"validate", "a.yaml", "--format"}).status, kExitUsage);
    EXPECT_EQ(run_cli({"validate", "--strict=yes", "a.yaml"}).status, kExitUsage);

    r = run_cli({"validate"});
    EXPECT_EQ(r.status, kExitUsage);
    EXPECT_TRUE(contains(r.err, "missing argument"));

    r = run_cli({"plan", "a.yaml", "b.yaml"});
    EXPECT_EQ(r.status, kExitUsage);
    EXPECT_TRUE(contains(r.err, "expected 1 argument, got 2"));
}

// ---------------------------------------------------------------------------- validate

class ValidateCommand : public TempDirTest {};

TEST_F(ValidateCommand, ValidContract) {
    const std::string file = write("svc.yaml", contract_yaml("api"));
    const CliResult r = run_cli({"validate", file});
    EXPECT_EQ(r.status, kExitSuccess) << r.err;
    EXPECT_EQ(r.out, file + ": ok (api)\n");
    EXPECT_TRUE(r.err.empty());
}

TEST_F(ValidateCommand, InvalidContractShowsDiagnosticsWithSource) {
    std::string text = contract_yaml("api");
    text.replace(text.find("cores: 1"), 8, "corez: 1");
    const std::string file = write("bad.yaml", text);
    const CliResult r = run_cli({"validate", file});
    EXPECT_EQ(r.status, kExitFailure);
    EXPECT_TRUE(contains(r.err, file + ":8:7: error[E0103]: spec.resources.cpu: unknown field 'corez'\n"
                                       " 8 |       corez: 1\n"
                                       "   |       ^\n"
                                       "   = help: did you mean 'cores'?\n"))
        << r.err;
    EXPECT_TRUE(contains(r.err, "error[E0102]: spec.resources.cpu: missing required field 'cores'"));
    EXPECT_EQ(r.out, file + ": invalid (2 errors, 0 warnings)\n");
}

TEST_F(ValidateCommand, SyntaxErrorsAreReported) {
    const std::string file = write("broken.yaml", "apiVersion: blackbox/v1\nkind: [unterminated\n");
    const CliResult r = run_cli({"validate", file});
    EXPECT_EQ(r.status, kExitFailure);
    EXPECT_TRUE(contains(r.err, file + ":2:7: error[E0003]: unterminated flow sequence")) << r.err;
}

TEST_F(ValidateCommand, MultipleFilesWithSummary) {
    const std::string good = write("good.yaml", contract_yaml("good"));
    const std::string bad = write("bad.json", "{\"apiVersion\": \"blackbox/v1\",}");
    const std::string missing = (root_ / "missing.yaml").generic_string();
    const CliResult r = run_cli({"validate", good, bad, missing});
    EXPECT_EQ(r.status, kExitFailure);
    EXPECT_TRUE(contains(r.out, good + ": ok (good)\n"));
    EXPECT_TRUE(contains(r.out, bad + ": invalid (1 error, 0 warnings)\n"));
    EXPECT_TRUE(contains(r.out, "3 contracts checked: 1 valid, 2 invalid\n"));
    EXPECT_TRUE(contains(r.err, "trailing comma"));
    EXPECT_TRUE(contains(r.err, "error[E0001]: cannot read"));
}

TEST_F(ValidateCommand, WarningsPassUnlessStrict) {
    const std::string file =
        write("svc.yaml", contract_yaml("api") + "  failover:\n    strategy: none\n    maxRestarts: 2\n");
    CliResult r = run_cli({"validate", file});
    EXPECT_EQ(r.status, kExitSuccess);
    EXPECT_EQ(r.out, file + ": ok (api) with 0 errors, 1 warning\n");
    EXPECT_TRUE(contains(r.err, "warning[E0109]: spec.failover.maxRestarts"));

    r = run_cli({"validate", "--strict", file});
    EXPECT_EQ(r.status, kExitFailure);
    EXPECT_TRUE(contains(r.out, "invalid (0 errors, 1 warning; warnings are errors with --strict)"));
}

TEST_F(ValidateCommand, QuietPrintsOnlyDiagnostics) {
    const std::string good = write("good.yaml", contract_yaml("good"));
    const CliResult r = run_cli({"validate", "-q", good, good});
    EXPECT_EQ(r.status, kExitSuccess);
    EXPECT_TRUE(r.out.empty());
    EXPECT_TRUE(r.err.empty());
}

TEST_F(ValidateCommand, ReadsStandardInput) {
    CliResult r = run_cli({"validate", "-"}, contract_yaml("piped"));
    EXPECT_EQ(r.status, kExitSuccess) << r.err;
    EXPECT_EQ(r.out, "<stdin>: ok (piped)\n");

    r = run_cli({"validate", "-"}, "apiVersion: blackbox/v1\n");
    EXPECT_EQ(r.status, kExitFailure);
    EXPECT_TRUE(contains(r.err, "<stdin>:1:1: error[E0102]"));

    EXPECT_EQ(run_cli({"validate", "-", "-"}).status, kExitUsage);
}

TEST_F(ValidateCommand, OptionTerminatorAllowsDashPrefixedPaths) {
    const std::string file = write("-odd.yaml", contract_yaml("odd"));
    const CliResult r = run_cli({"validate", "--", file});
    EXPECT_EQ(r.status, kExitSuccess) << r.err;
}

TEST_F(ValidateCommand, JsonOutput) {
    std::string text = contract_yaml("api");
    text.replace(text.find("cores: 1"), 8, "corez: 1");
    const std::string good = write("good.yaml", contract_yaml("good"));
    const std::string bad = write("bad.yaml", text);
    const CliResult r = run_cli({"validate", "--format", "json", good, bad});
    EXPECT_EQ(r.status, kExitFailure);
    EXPECT_TRUE(r.err.empty()) << "JSON mode must keep stderr clean: " << r.err;

    const Node root = parse_json_output(r.out);
    EXPECT_FALSE(root.find("valid")->as_bool());
    const auto& files = root.find("files")->items();
    ASSERT_EQ(files.size(), 2u);
    EXPECT_TRUE(files[0].find("valid")->as_bool());
    EXPECT_EQ(files[0].find("service")->as_string(), "good");
    EXPECT_TRUE(files[1].find("service")->is(NodeKind::null));
    EXPECT_EQ(files[1].find("errors")->as_integer(), 2);
    const auto& diagnostics = files[1].find("diagnostics")->items();
    ASSERT_EQ(diagnostics.size(), 2u);
    EXPECT_EQ(diagnostics[0].find("code")->as_string(), "E0102");  // same position; reported first
    EXPECT_TRUE(diagnostics[0].find("hint")->is(NodeKind::null));
    const Node& first = diagnostics[1];
    EXPECT_EQ(first.find("code")->as_string(), "E0103");
    EXPECT_EQ(first.find("name")->as_string(), "unknown-field");
    EXPECT_EQ(first.find("file")->as_string(), bad);
    EXPECT_EQ(first.find("path")->as_string(), "spec.resources.cpu");
    EXPECT_EQ(first.find("line")->as_integer(), 8);
    EXPECT_EQ(first.find("column")->as_integer(), 7);
    EXPECT_EQ(first.find("hint")->as_string(), "did you mean 'cores'?");
}

TEST(ValidateExamples, EveryExampleContractIsValid) {
    std::vector<std::string> args{"validate", "--strict"};
    for (const auto& entry : std::filesystem::directory_iterator(kExamples + "/deployment/services")) {
        args.push_back(entry.path().generic_string());
    }
    const CliResult r = run_cli(args);
    EXPECT_EQ(r.status, kExitSuccess) << r.err;
    EXPECT_TRUE(contains(r.out, "4 contracts checked: 4 valid, 0 invalid"));
}

// ---------------------------------------------------------------------------- plan

class PlanCommand : public TempDirTest {};

TEST(PlanExample, TextPlan) {
    const CliResult r = run_cli({"plan", kExampleTopology});
    EXPECT_EQ(r.status, kExitSuccess) << r.err;
    EXPECT_TRUE(contains(r.out, "Topology ml-inference: 4 services in 3 startup waves")) << r.out;
    EXPECT_TRUE(contains(r.out, "  0     cache, postgres")) << r.out;
    EXPECT_TRUE(contains(r.out, "  feature-store      1     cache, postgres  3.5  12GiB   9.5       36GiB\n")) << r.out;
    EXPECT_TRUE(contains(r.out, "Total demand: cpu=15.5 memory=68GiB vram=48GiB gpus=2 nvme=1536GiB\n")) << r.out;
    EXPECT_TRUE(contains(r.out, "node-1  inference-gateway, postgres, feature-store")) << r.out;
    EXPECT_TRUE(contains(r.out, "required: 2 (lower bound 2, available 4)"));
    EXPECT_TRUE(contains(r.out, "plan 'ml-inference': ok (4 services on 2 nodes)\n"));
    // The optional 'tracing' dependency is absent: a warning, not a failure.
    EXPECT_TRUE(contains(r.err, "warning[E0109]: inference-gateway/spec.dependencies[1]")) << r.err;
    EXPECT_TRUE(contains(r.err, " 40 |     - service: tracing"));
}

TEST(PlanExample, JsonPlan) {
    const CliResult r = run_cli({"plan", "--format=json", kExampleTopology});
    EXPECT_EQ(r.status, kExitSuccess);
    const Node root = parse_json_output(r.out);
    EXPECT_TRUE(root.find("valid")->as_bool());
    EXPECT_EQ(root.find("topology")->as_string(), "ml-inference");
    std::vector<std::string> order;
    for (const Node& service : root.find("order")->items()) {
        order.push_back(service.find("name")->as_string());
    }
    EXPECT_EQ(order, (std::vector<std::string>{"cache", "postgres", "feature-store", "inference-gateway"}));
    const auto& waves = root.find("waves")->items();
    ASSERT_EQ(waves.size(), 3u);
    EXPECT_EQ(strings(*waves[0].find("services")), (std::vector<std::string>{"cache", "postgres"}));
    const Node& gateway = root.find("order")->items()[3];
    EXPECT_EQ(gateway.find("closure")->find("cpuMillicores")->as_integer(), 15'500);
    EXPECT_EQ(gateway.find("resources")->find("gpuDevices")->as_integer(), 2);
    const Node& nodes = *root.find("nodes");
    EXPECT_EQ(nodes.find("required")->as_integer(), 2);
    EXPECT_EQ(nodes.find("available")->as_integer(), 4);
    EXPECT_EQ(strings(*nodes.find("bins")->items()[1].find("services")), std::vector<std::string>{"cache"});
    EXPECT_TRUE(root.find("cycles")->items().empty());
    EXPECT_EQ(root.find("diagnostics")->items().size(), 1u);  // the optional-dependency warning
}

TEST_F(PlanCommand, CircularDependencyFailsWithLocatedDiagnostic) {
    write("services/a.yaml", contract_yaml("a", {"b"}));
    write("services/b.yaml", contract_yaml("b", {"a"}));
    write("services/c.yaml", contract_yaml("c", {"a"}));
    const std::string topology = write("topology.yaml", topology_yaml("    - services/\n"));

    CliResult r = run_cli({"plan", topology});
    EXPECT_EQ(r.status, kExitFailure);
    EXPECT_TRUE(contains(r.err, "a.yaml:20:7: error[E0110]: a/spec.dependencies[0]: circular dependency: a -> b -> a\n"
                                " 20 |     - b\n"))
        << r.err;
    EXPECT_TRUE(contains(r.err, "error[E0110]: c/spec.dependencies[0]: 'c' cannot be scheduled"));
    EXPECT_FALSE(contains(r.out, "Startup waves"));
    EXPECT_TRUE(contains(r.out, "plan 'test-topology': FAILED (2 errors, 0 warnings)"));

    r = run_cli({"plan", "--format=json", topology});
    EXPECT_EQ(r.status, kExitFailure);
    const Node root = parse_json_output(r.out);
    EXPECT_FALSE(root.find("valid")->as_bool());
    ASSERT_EQ(root.find("cycles")->items().size(), 1u);
    EXPECT_EQ(strings(*root.find("cycles")->items()[0].find("path")), (std::vector<std::string>{"a", "b", "a"}));
    EXPECT_EQ(strings(*root.find("blocked")), std::vector<std::string>{"c"});
    EXPECT_EQ(root.find("order"), nullptr);
}

TEST_F(PlanCommand, SelfDependencyFails) {
    write("loop.yaml", contract_yaml("loop", {"loop"}));
    const std::string topology = write("topology.yaml", topology_yaml("    - loop.yaml\n"));
    const CliResult r = run_cli({"plan", topology});
    EXPECT_EQ(r.status, kExitFailure);
    EXPECT_TRUE(contains(r.err, "'loop' depends on itself"));
}

TEST_F(PlanCommand, MissingDependencySuggestsName) {
    write("api.yaml", contract_yaml("api", {"databse"}));
    write("db.yaml", contract_yaml("database"));
    const std::string topology = write("topology.yaml", topology_yaml("    - api.yaml\n    - db.yaml\n"));
    const CliResult r = run_cli({"plan", topology});
    EXPECT_EQ(r.status, kExitFailure);
    EXPECT_TRUE(contains(r.err, "error[E0107]: api/spec.dependencies[0]: 'api' depends on 'databse'"));
    EXPECT_TRUE(contains(r.err, "= help: did you mean 'database'?"));
}

TEST_F(PlanCommand, MissingContractFileIsLocatedInTopology) {
    const std::string topology = write("topology.yaml", topology_yaml("    - missing.yaml\n"));
    const CliResult r = run_cli({"plan", topology});
    EXPECT_EQ(r.status, kExitFailure);
    EXPECT_TRUE(contains(r.err, topology + ":7:7: error[E0001]: spec.contracts[0]: contract path 'missing.yaml' does "
                                           "not exist"))
        << r.err;
}

TEST_F(PlanCommand, InvalidContractAbortsBeforeResolution) {
    write("good.yaml", contract_yaml("good"));
    const std::string bad = write("bad.yaml", contract_yaml("bad", {}, "lots"));
    const std::string topology = write("topology.yaml", topology_yaml("    - good.yaml\n    - bad.yaml\n"));
    const CliResult r = run_cli({"plan", topology});
    EXPECT_EQ(r.status, kExitFailure);
    EXPECT_TRUE(contains(r.err, bad + ":8:14: error[E0104]: spec.resources.cpu.cores")) << r.err;
    EXPECT_FALSE(contains(r.out, "Startup waves"));
}

TEST_F(PlanCommand, NotEnoughNodes) {
    write("a.yaml", contract_yaml("a", {}, "6"));
    write("b.yaml", contract_yaml("b", {}, "6"));
    const std::string topology =
        write("topology.yaml", topology_yaml("    - a.yaml\n    - b.yaml\n", "    cpu: 8\n    memory: 32GiB\n    count: 1\n"));
    const CliResult r = run_cli({"plan", topology});
    EXPECT_EQ(r.status, kExitFailure);
    EXPECT_TRUE(contains(r.err, "error[E0111]: spec.nodes.count: the plan needs 2 nodes but the topology provides 1"))
        << r.err;
    EXPECT_TRUE(contains(r.out, "required: 2 (lower bound 2, available 1)"));
}

TEST_F(PlanCommand, ServiceTooLargeForANode) {
    const std::string big = write("big.yaml", contract_yaml("big", {}, "1", "64GiB"));
    const std::string topology = write("topology.yaml", topology_yaml("    - big.yaml\n"));
    const CliResult r = run_cli({"plan", "--format=json", topology});
    EXPECT_EQ(r.status, kExitFailure);
    const Node root = parse_json_output(r.out);
    EXPECT_EQ(strings(*root.find("nodes")->find("unplaced")), std::vector<std::string>{"big"});
    const Node& diagnostic = root.find("diagnostics")->items()[0];
    EXPECT_EQ(diagnostic.find("code")->as_string(), "E0111");
    EXPECT_EQ(diagnostic.find("file")->as_string(), big);
    EXPECT_NE(diagnostic.find("message")->as_string().find("memory 64GiB > 32GiB"), std::string::npos);
}

TEST_F(PlanCommand, RejectsContractPassedAsTopology) {
    const std::string file = write("svc.yaml", contract_yaml("svc"));
    const CliResult r = run_cli({"plan", file});
    EXPECT_EQ(r.status, kExitFailure);
    EXPECT_TRUE(contains(r.err, "unsupported kind 'ServiceContract'"));
    EXPECT_TRUE(contains(r.err, "list it under spec.contracts of a Topology"));
}

TEST_F(PlanCommand, DirectoryAndDuplicateReferences) {
    write("services/a.yaml", contract_yaml("a"));
    write("services/b.yaml", contract_yaml("b", {"a"}));
    const std::string topology = write("topology.yaml", topology_yaml("    - services\n    - services/a.yaml\n"));
    const CliResult r = run_cli({"plan", topology});
    EXPECT_EQ(r.status, kExitSuccess) << r.err;
    EXPECT_TRUE(contains(r.err, "warning[E0109]: spec.contracts[1]"));
    EXPECT_TRUE(contains(r.out, "2 services in 2 startup waves"));
}

// ---------------------------------------------------------------------------- inspect

class InspectCommand : public TempDirTest {};

TEST(InspectExample, ContractText) {
    const CliResult r = run_cli({"inspect", kExamples + "/deployment/services/postgres.yaml"});
    EXPECT_EQ(r.status, kExitSuccess) << r.err;
    EXPECT_TRUE(contains(r.out, "Service postgres (blackbox/v1)\n"));
    EXPECT_TRUE(contains(r.out, "  nvme          pgdata: 1TiB at /var/lib/postgresql (min 50000 IOPS, persistent)\n"));
    EXPECT_TRUE(contains(r.out, "  readiness     tcp :5432; delay 0s, period 5s, timeout 1s, failure 3, success 1\n"));
    EXPECT_TRUE(contains(r.out, "  strategy      standby (1 warm replica)\n"));
    EXPECT_TRUE(contains(r.out, "  backoff       1s -> 5m (x2)\n"));  // defaults made explicit
}

TEST(InspectExample, TopologyTextAndJson) {
    CliResult r = run_cli({"inspect", kExampleTopology});
    EXPECT_EQ(r.status, kExitSuccess) << r.err;
    EXPECT_TRUE(contains(r.out, "Topology ml-inference (blackbox/v1)"));
    EXPECT_TRUE(contains(r.out, "node count    up to 4"));
    EXPECT_TRUE(contains(r.out, "services/feature-store.yaml      feature-store"));

    r = run_cli({"inspect", "--format=json", kExampleTopology});
    EXPECT_EQ(r.status, kExitSuccess);
    const Node root = parse_json_output(r.out);
    EXPECT_EQ(root.find("kind")->as_string(), "Topology");
    EXPECT_EQ(root.find("contracts")->items().size(), 4u);
    EXPECT_EQ(root.find("nodes")->find("capacity")->find("gpuDevices")->as_integer(), 2);
}

TEST_F(InspectCommand, CanonicalJsonRoundTrips) {
    const std::string source = write("full.yaml", blackbox::contracts::fixtures::kFullYaml);
    const CliResult first = run_cli({"inspect", "--format=json", source});
    ASSERT_EQ(first.status, kExitSuccess) << first.err;

    // The canonical document is itself a valid contract...
    const std::string canonical = write("canonical.json", first.out);
    const CliResult validated = run_cli({"validate", "--strict", canonical});
    EXPECT_EQ(validated.status, kExitSuccess) << validated.err;

    // ...and inspecting it again is a fixed point.
    const CliResult second = run_cli({"inspect", "--format=json", canonical});
    EXPECT_EQ(second.out, first.out);

    // Defaults the source left implicit are explicit in the canonical form.
    const Node root = parse_json_output(first.out);
    const Node& liveness = *root.find("spec")->find("health")->find("liveness");
    EXPECT_EQ(liveness.find("http")->find("port")->as_integer(), 8080);  // named port resolved
    EXPECT_EQ(liveness.find("initialDelay")->as_string(), "0s");
    EXPECT_EQ(root.find("spec")->find("resources")->find("cpu")->find("cores")->as_string(), "2.5");
}

TEST_F(InspectCommand, TextAndJsonFromStandardInput) {
    CliResult r = run_cli({"inspect", "-"}, contract_yaml("piped"));
    EXPECT_EQ(r.status, kExitSuccess) << r.err;
    EXPECT_TRUE(contains(r.out, "Service piped"));
    EXPECT_TRUE(contains(r.out, "  strategy      restart\n"));

    r = run_cli({"inspect", "--format=json", "-"}, contract_yaml("piped"));
    EXPECT_EQ(parse_json_output(r.out).find("metadata")->find("name")->as_string(), "piped");

    r = run_cli({"inspect", "-"}, topology_yaml("    - a.yaml\n"));
    EXPECT_EQ(r.status, kExitUsage);
    EXPECT_TRUE(contains(r.err, "a topology must be read from a file"));
}

TEST_F(InspectCommand, InvalidDocuments) {
    const std::string bad = write("bad.yaml", contract_yaml("bad", {}, "0"));
    CliResult r = run_cli({"inspect", bad});
    EXPECT_EQ(r.status, kExitFailure);
    EXPECT_TRUE(r.out.empty());
    EXPECT_TRUE(contains(r.err, bad + ":8:14: error[E0105]"));

    const std::string broken = write("broken.json", "{\"a\": }");
    r = run_cli({"inspect", broken});
    EXPECT_EQ(r.status, kExitFailure);
    EXPECT_TRUE(contains(r.err, broken + ":1:7: error[E0003]"));

    r = run_cli({"inspect", (root_ / "absent.yaml").generic_string()});
    EXPECT_EQ(r.status, kExitFailure);
    EXPECT_TRUE(contains(r.err, "error[E0001]"));

    r = run_cli({"inspect", root_.generic_string()});
    EXPECT_EQ(r.status, kExitFailure);
    EXPECT_TRUE(contains(r.err, "is a directory"));
}

}  // namespace
