#include "blackbox/contracts/contract.hpp"

#include "fixtures.hpp"
#include "test_support.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <system_error>

namespace {

using namespace blackbox::contracts;
using namespace std::chrono_literals;
using blackbox::contracts::testing::find_diagnostic;
using blackbox::contracts::testing::render;
using blackbox::contracts::testing::replace_once;

ServiceContract parse_valid(std::string_view text, Format format = Format::auto_detect) {
    ContractResult result = parse_contract(text, format);
    EXPECT_TRUE(result.ok()) << render(result.diagnostics, text);
    return result.contract ? std::move(*result.contract) : ServiceContract{};
}

// Parses an invalid contract and returns its diagnostics.
std::vector<Diagnostic> diagnose(std::string_view text) {
    ContractResult result = parse_contract(text);
    EXPECT_FALSE(result.ok()) << "expected the contract to be rejected:\n" << text;
    EXPECT_TRUE(has_errors(result.diagnostics));
    return result.diagnostics;
}

// Asserts that `text` produces a diagnostic with the given code at the given path.
::testing::AssertionResult reports(std::string_view text, DiagnosticCode code, std::string_view path,
                                   std::string_view message_fragment = {}) {
    const ContractResult result = parse_contract(text);
    const Diagnostic* d = find_diagnostic(result.diagnostics, code, path);
    if (d == nullptr) {
        return ::testing::AssertionFailure() << "no " << to_string(code) << " at '" << path << "'; got:\n"
                                             << render(result.diagnostics, text);
    }
    if (d->message.find(message_fragment) == std::string::npos) {
        return ::testing::AssertionFailure() << "message '" << d->message << "' lacks '" << message_fragment << "'";
    }
    if (!d->location.known()) {
        return ::testing::AssertionFailure() << "diagnostic has no source location";
    }
    return ::testing::AssertionSuccess();
}

std::string with_spec(std::string_view extra) {
    return std::string(fixtures::kBaseYaml) + std::string(extra);
}

// ---------------------------------------------------------------------------- valid contracts

void expect_full_contract(const ServiceContract& c) {
    EXPECT_EQ(c.api_version, "blackbox/v1");
    EXPECT_EQ(c.metadata.name, "inference-gateway");
    ASSERT_EQ(c.metadata.labels.size(), 2u);
    EXPECT_EQ(c.metadata.labels.at("team"), "ml-platform");
    EXPECT_EQ(c.metadata.labels.at("example.com/tier"), "gold");

    EXPECT_EQ(c.resources.cpu.millicores, 2500u);
    EXPECT_EQ(c.resources.cpu.architecture, CpuArchitecture::x86_64);
    EXPECT_EQ(c.resources.memory.bytes, std::uint64_t{16} << 30u);
    ASSERT_TRUE(c.resources.vram.has_value());
    EXPECT_EQ(c.resources.vram->bytes_per_device, std::uint64_t{24} << 30u);
    EXPECT_EQ(c.resources.vram->devices, 2u);
    EXPECT_EQ(c.resources.vram->vendor, GpuVendor::nvidia);
    ASSERT_EQ(c.resources.nvme.size(), 2u);
    EXPECT_EQ(c.resources.nvme[0].name, "model-cache");
    EXPECT_EQ(c.resources.nvme[0].capacity_bytes, 1'649'267'441'664u);
    EXPECT_EQ(c.resources.nvme[0].mount_path, "/var/lib/models");
    EXPECT_EQ(c.resources.nvme[0].min_iops, 200'000u);
    EXPECT_TRUE(c.resources.nvme[0].persistent);
    EXPECT_EQ(c.resources.nvme[1].capacity_bytes, std::uint64_t{512} << 30u);
    EXPECT_FALSE(c.resources.nvme[1].min_iops.has_value());
    EXPECT_FALSE(c.resources.nvme[1].persistent);

    EXPECT_EQ(c.network.hostname, "gateway.ml.internal");
    ASSERT_EQ(c.network.addresses.size(), 2u);
    EXPECT_EQ(c.network.addresses[0].to_string(), "10.0.4.17/24");
    EXPECT_EQ(c.network.addresses[1].to_string(), "fd00:4::17/64");
    ASSERT_EQ(c.network.ports.size(), 3u);
    EXPECT_EQ(c.network.ports[0].name, "http");
    EXPECT_EQ(c.network.ports[0].port, 8080);
    EXPECT_EQ(c.network.ports[0].protocol, Protocol::tcp);
    EXPECT_EQ(c.network.ports[2].protocol, Protocol::udp);

    ASSERT_TRUE(c.health.liveness.has_value());
    const auto* http = std::get_if<HttpProbe>(&c.health.liveness->action);
    ASSERT_NE(http, nullptr);
    EXPECT_EQ(http->port, 8080);
    EXPECT_EQ(http->path, "/healthz");
    EXPECT_EQ(http->expect_status, 200);
    EXPECT_EQ(c.health.liveness->period, 10s);
    EXPECT_EQ(c.health.liveness->timeout, 2s);
    EXPECT_EQ(c.health.liveness->failure_threshold, 3u);
    ASSERT_TRUE(c.health.readiness.has_value());
    const auto* tcp = std::get_if<TcpProbe>(&c.health.readiness->action);
    ASSERT_NE(tcp, nullptr);
    EXPECT_EQ(tcp->port, 9100);
    EXPECT_EQ(c.health.readiness->initial_delay, 5s);
    EXPECT_EQ(c.health.readiness->timeout, 500ms);
    EXPECT_EQ(c.health.readiness->success_threshold, 2u);

    EXPECT_EQ(c.failover.strategy, FailoverStrategy::standby);
    EXPECT_EQ(c.failover.max_restarts, 5u);
    EXPECT_EQ(c.failover.restart_window, 15min);
    EXPECT_EQ(c.failover.backoff.initial, 500ms);
    EXPECT_EQ(c.failover.backoff.max, 1min);
    EXPECT_DOUBLE_EQ(c.failover.backoff.multiplier, 1.5);
    ASSERT_TRUE(c.failover.standby.has_value());
    EXPECT_EQ(c.failover.standby->replicas, 2u);
    EXPECT_EQ(c.failover.standby->mode, StandbyMode::hot);

    ASSERT_EQ(c.dependencies.size(), 2u);
    EXPECT_EQ(c.dependencies[0].service, "feature-store");
    EXPECT_FALSE(c.dependencies[0].optional);
    EXPECT_TRUE(c.dependencies[0].location.known());
    EXPECT_EQ(c.dependencies[1].service, "tracing");
    EXPECT_TRUE(c.dependencies[1].optional);
}

TEST(Contract, ParsesFullYamlContract) {
    expect_full_contract(parse_valid(fixtures::kFullYaml, Format::yaml));
}

TEST(Contract, ParsesFullJsonContract) {
    expect_full_contract(parse_valid(fixtures::kFullJson, Format::json));
}

TEST(Contract, AutoDetectsFormat) {
    expect_full_contract(parse_valid(fixtures::kFullJson));
    expect_full_contract(parse_valid("\n  " + std::string(fixtures::kFullJson)));
    expect_full_contract(parse_valid(fixtures::kFullYaml));
}

TEST(Contract, AppliesDefaults) {
    const ServiceContract c = parse_valid(fixtures::kBaseYaml);
    EXPECT_EQ(c.resources.cpu.millicores, 1000u);
    EXPECT_EQ(c.resources.cpu.architecture, CpuArchitecture::any);
    EXPECT_FALSE(c.resources.vram.has_value());
    EXPECT_TRUE(c.resources.nvme.empty());
    EXPECT_TRUE(c.network.addresses.empty());
    EXPECT_FALSE(c.health.liveness.has_value());
    EXPECT_FALSE(c.health.readiness.has_value());
    EXPECT_EQ(c.failover.strategy, FailoverStrategy::restart);
    EXPECT_EQ(c.failover.max_restarts, 3u);
    EXPECT_EQ(c.failover.restart_window, 10min);
    EXPECT_EQ(c.failover.backoff.initial, 1s);
    EXPECT_EQ(c.failover.backoff.max, 5min);
    EXPECT_DOUBLE_EQ(c.failover.backoff.multiplier, 2.0);
}

TEST(Contract, AcceptsCpuQuantityForms) {
    EXPECT_EQ(parse_valid(replace_once(fixtures::kBaseYaml, "cores: 1", "cores: 500m")).resources.cpu.millicores, 500u);
    EXPECT_EQ(parse_valid(replace_once(fixtures::kBaseYaml, "cores: 1", "cores: 0.125")).resources.cpu.millicores,
              125u);
    EXPECT_EQ(parse_valid(replace_once(fixtures::kBaseYaml, "cores: 1", "cores: '2'")).resources.cpu.millicores,
              2000u);
    EXPECT_EQ(parse_valid(replace_once(fixtures::kBaseYaml, "size: 1GiB", "size: 1073741824")).resources.memory.bytes,
              std::uint64_t{1} << 30u);
}

TEST(Contract, ExecProbeAndMultilineCommand) {
    const ServiceContract c = parse_valid(with_spec(R"yaml(  health:
    readiness:
      exec:
        command:
          - /bin/sh
          - -c
          - |
            test -f /ready
)yaml"));
    const auto* exec = std::get_if<ExecProbe>(&c.health.readiness->action);
    ASSERT_NE(exec, nullptr);
    ASSERT_EQ(exec->command.size(), 3u);
    EXPECT_EQ(exec->command[2], "test -f /ready\n");
}

TEST(Contract, FailoverNoneWarnsAboutIgnoredSettings) {
    const std::string text = with_spec("  failover:\n    strategy: none\n    backoff: {initial: 1s}\n");
    const ContractResult result = parse_contract(text);
    ASSERT_TRUE(result.ok()) << render(result.diagnostics, text);
    const Diagnostic* d = find_diagnostic(result.diagnostics, DiagnosticCode::ineffective_setting, "spec.failover.backoff");
    ASSERT_NE(d, nullptr) << render(result.diagnostics, text);
    EXPECT_EQ(d->severity, Severity::warning);
    EXPECT_EQ(result.contract->failover.strategy, FailoverStrategy::none);
}

TEST(Contract, RestartWithZeroRestartsWarns) {
    const std::string text = with_spec("  failover:\n    strategy: restart\n    maxRestarts: 0\n");
    const ContractResult result = parse_contract(text);
    ASSERT_TRUE(result.ok());
    EXPECT_NE(find_diagnostic(result.diagnostics, DiagnosticCode::ineffective_setting, "spec.failover.maxRestarts"),
              nullptr);
}

// ---------------------------------------------------------------------------- schema errors

TEST(ContractErrors, TopLevel) {
    EXPECT_TRUE(reports("- a\n- b\n", DiagnosticCode::type_mismatch, "", "must be a mapping"));
    EXPECT_TRUE(reports("", DiagnosticCode::type_mismatch, "", "found null"));
    EXPECT_TRUE(reports(replace_once(fixtures::kBaseYaml, "apiVersion: blackbox/v1", "apiVersion: blackbox/v2"),
                        DiagnosticCode::invalid_value, "apiVersion", "unsupported apiVersion"));
    EXPECT_TRUE(reports(replace_once(fixtures::kBaseYaml, "kind: ServiceContract", "kind: Deployment"),
                        DiagnosticCode::invalid_value, "kind"));
    EXPECT_TRUE(reports(replace_once(fixtures::kBaseYaml, "kind: ServiceContract\n", ""),
                        DiagnosticCode::missing_field, "", "'kind'"));
    EXPECT_TRUE(reports(with_spec("extra: 1\n"), DiagnosticCode::unknown_field, "", "'extra'"));
    EXPECT_TRUE(reports(replace_once(fixtures::kBaseYaml, "apiVersion: blackbox/v1", "apiVersion: 1"),
                        DiagnosticCode::type_mismatch, "apiVersion", "expected a string, found an integer (1)"));
}

TEST(ContractErrors, UnknownFieldSuggestsCorrection) {
    const std::string text = replace_once(fixtures::kBaseYaml, "cores: 1", "corez: 1");
    const auto diagnostics = diagnose(text);
    const Diagnostic* unknown = find_diagnostic(diagnostics, DiagnosticCode::unknown_field, "spec.resources.cpu");
    ASSERT_NE(unknown, nullptr) << render(diagnostics, text);
    EXPECT_EQ(unknown->message, "unknown field 'corez'");
    EXPECT_EQ(unknown->hint, "did you mean 'cores'?");
    EXPECT_EQ(unknown->location.line, 8u);
    EXPECT_EQ(unknown->location.column, 7u);
    EXPECT_NE(find_diagnostic(diagnostics, DiagnosticCode::missing_field, "spec.resources.cpu"), nullptr);
}

TEST(ContractErrors, UnknownFieldWithoutCloseMatchListsAllowedFields) {
    const auto diagnostics = diagnose(replace_once(fixtures::kBaseYaml, "cores: 1", "cores: 1\n      zzzzzz: 1"));
    const Diagnostic* d = find_diagnostic(diagnostics, DiagnosticCode::unknown_field, "spec.resources.cpu");
    ASSERT_NE(d, nullptr);
    EXPECT_EQ(d->hint, "allowed fields here: cores, architecture");
}

TEST(ContractErrors, Metadata) {
    EXPECT_TRUE(reports(replace_once(fixtures::kBaseYaml, "name: svc", "name: My_Service"),
                        DiagnosticCode::invalid_value, "metadata.name", "lowercase"));
    EXPECT_TRUE(reports(replace_once(fixtures::kBaseYaml, "name: svc", "name: svc\n  labels: {'-bad': x}"),
                        DiagnosticCode::invalid_value, "metadata.labels", "invalid label key"));
    EXPECT_TRUE(reports(replace_once(fixtures::kBaseYaml, "name: svc", "name: svc\n  labels: {team: 5}"),
                        DiagnosticCode::type_mismatch, "metadata.labels.team"));
    EXPECT_TRUE(reports(replace_once(fixtures::kBaseYaml, "name: svc", "name: svc\n  labels: {team: 'a b'}"),
                        DiagnosticCode::invalid_value, "metadata.labels.team", "invalid label value"));
}

TEST(ContractErrors, Cpu) {
    const auto with_cores = [](std::string_view value) {
        return replace_once(fixtures::kBaseYaml, "cores: 1", "cores: " + std::string(value));
    };
    EXPECT_TRUE(reports(with_cores("0"), DiagnosticCode::out_of_range, "spec.resources.cpu.cores"));
    EXPECT_TRUE(reports(with_cores("-2"), DiagnosticCode::out_of_range, "spec.resources.cpu.cores"));
    EXPECT_TRUE(reports(with_cores("2048"), DiagnosticCode::out_of_range, "spec.resources.cpu.cores"));
    EXPECT_TRUE(reports(with_cores("0.0004"), DiagnosticCode::out_of_range, "spec.resources.cpu.cores"));
    EXPECT_TRUE(reports(with_cores("1.0005"), DiagnosticCode::invalid_value, "spec.resources.cpu.cores",
                        "more precise than one millicore"));
    EXPECT_TRUE(reports(with_cores("lots"), DiagnosticCode::invalid_value, "spec.resources.cpu.cores"));
    EXPECT_TRUE(reports(with_cores("0m"), DiagnosticCode::out_of_range, "spec.resources.cpu.cores"));
    EXPECT_TRUE(reports(with_cores("true"), DiagnosticCode::type_mismatch, "spec.resources.cpu.cores"));
    EXPECT_TRUE(reports(with_cores(".nan"), DiagnosticCode::out_of_range, "spec.resources.cpu.cores"));
    EXPECT_TRUE(reports(replace_once(fixtures::kBaseYaml, "cores: 1", "cores: 1\n      architecture: arm64"),
                        DiagnosticCode::invalid_value, "spec.resources.cpu.architecture",
                        "expected one of: any, x86_64, aarch64"));
}

TEST(ContractErrors, MemoryAndVram) {
    const auto diagnostics = diagnose(replace_once(fixtures::kBaseYaml, "size: 1GiB", "size: 16Gb"));
    const Diagnostic* d = find_diagnostic(diagnostics, DiagnosticCode::invalid_value, "spec.resources.memory.size");
    ASSERT_NE(d, nullptr);
    EXPECT_NE(d->message.find("did you mean 'GB'"), std::string::npos) << d->message;

    EXPECT_TRUE(reports(replace_once(fixtures::kBaseYaml, "size: 1GiB", "size: 0"), DiagnosticCode::out_of_range,
                        "spec.resources.memory.size", "greater than zero"));
    EXPECT_TRUE(reports(replace_once(fixtures::kBaseYaml, "size: 1GiB", "size: [1]"), DiagnosticCode::type_mismatch,
                        "spec.resources.memory.size", "byte size"));
    EXPECT_TRUE(reports(replace_once(fixtures::kBaseYaml, "      size: 1GiB\n", ""), DiagnosticCode::type_mismatch,
                        "spec.resources.memory", "expected a mapping, found null"));

    const std::string vram = "size: 1GiB\n    vram:\n      size: 8GiB\n      devices: 0\n      vendor: nvidea";
    const std::string text = replace_once(fixtures::kBaseYaml, "size: 1GiB", vram);
    EXPECT_TRUE(reports(text, DiagnosticCode::out_of_range, "spec.resources.vram.devices", "1 to 64"));
    const auto vram_diagnostics = diagnose(text);
    const Diagnostic* vendor = find_diagnostic(vram_diagnostics, DiagnosticCode::invalid_value, "spec.resources.vram.vendor");
    ASSERT_NE(vendor, nullptr);
    EXPECT_EQ(vendor->hint, "did you mean 'nvidia'?");
}

TEST(ContractErrors, Nvme) {
    const std::string volumes = R"yaml(size: 1GiB
    nvme:
      - name: data
        capacity: 1TiB
        mountPath: /data
      - name: data
        capacity: 1TiB
        mountPath: /data
      - name: rel
        capacity: 1TiB
        mountPath: var/x
      - name: dots
        capacity: 1TiB
        mountPath: /a/../b
      - name: iops
        capacity: 1TiB
        mountPath: /iops
        minIops: 0
        persistent: "yes")yaml";
    const std::string text = replace_once(fixtures::kBaseYaml, "size: 1GiB", volumes);
    EXPECT_TRUE(reports(text, DiagnosticCode::duplicate_entry, "spec.resources.nvme[1].name", "already used"));
    EXPECT_TRUE(reports(text, DiagnosticCode::duplicate_entry, "spec.resources.nvme[1].mountPath", "'data'"));
    EXPECT_TRUE(reports(text, DiagnosticCode::invalid_value, "spec.resources.nvme[2].mountPath", "absolute"));
    EXPECT_TRUE(reports(text, DiagnosticCode::invalid_value, "spec.resources.nvme[3].mountPath", "'..'"));
    EXPECT_TRUE(reports(text, DiagnosticCode::out_of_range, "spec.resources.nvme[4].minIops"));
    EXPECT_TRUE(reports(text, DiagnosticCode::type_mismatch, "spec.resources.nvme[4].persistent", "boolean"));
    EXPECT_TRUE(reports(replace_once(fixtures::kBaseYaml, "size: 1GiB", "size: 1GiB\n    nvme: {name: x}"),
                        DiagnosticCode::type_mismatch, "spec.resources.nvme", "expected a sequence"));
}

TEST(ContractErrors, Network) {
    EXPECT_TRUE(reports(replace_once(fixtures::kBaseYaml, "hostname: svc.internal", "hostname: SVC.internal"),
                        DiagnosticCode::invalid_value, "spec.network.hostname", "lowercase"));
    EXPECT_TRUE(reports(replace_once(fixtures::kBaseYaml, "hostname: svc.internal", "hostname: 10.1.2.3"),
                        DiagnosticCode::invalid_value, "spec.network.hostname", "not an IP address"));
    const std::string addresses = "hostname: svc.internal\n    addresses: [10.0.0.1/24, 10.0.0.300, 10.0.0.1/24]";
    const std::string text = replace_once(fixtures::kBaseYaml, "hostname: svc.internal", addresses);
    EXPECT_TRUE(reports(text, DiagnosticCode::invalid_value, "spec.network.addresses[1]", "greater than 255"));
    EXPECT_TRUE(reports(text, DiagnosticCode::duplicate_entry, "spec.network.addresses[2]", "10.0.0.1/24"));
}

TEST(ContractErrors, Ports) {
    const std::string ports = R"yaml(- name: http
        port: 8080
      - name: http
        port: 8081
      - name: alt
        port: 8080
      - name: big
        port: 70000
      - name: weird
        port: 1
        protocol: sctp
      - name: dns)yaml";
    const std::string text = replace_once(fixtures::kBaseYaml, "- name: http\n        port: 8080\n      - name: dns",
                                          ports);
    EXPECT_TRUE(reports(text, DiagnosticCode::duplicate_entry, "spec.network.ports[1].name", "'http'"));
    EXPECT_TRUE(reports(text, DiagnosticCode::duplicate_entry, "spec.network.ports[2].port", "8080/tcp"));
    EXPECT_TRUE(reports(text, DiagnosticCode::out_of_range, "spec.network.ports[3].port", "1 to 65535"));
    EXPECT_TRUE(reports(text, DiagnosticCode::invalid_value, "spec.network.ports[4].protocol", "tcp, udp"));
}

TEST(ContractErrors, ProbeActions) {
    EXPECT_TRUE(reports(with_spec("  health:\n    liveness:\n      period: 5s\n"), DiagnosticCode::missing_field,
                        "spec.health.liveness", "exactly one action"));
    EXPECT_TRUE(reports(with_spec("  health:\n    liveness:\n      tcp: {port: 8080}\n      exec: {command: [x]}\n"),
                        DiagnosticCode::conflicting_fields, "spec.health.liveness", "more than one action"));
    EXPECT_TRUE(reports(with_spec("  health:\n    readiness:\n      exec: {command: []}\n"),
                        DiagnosticCode::invalid_value, "spec.health.readiness.exec.command", "at least the executable"));
    EXPECT_TRUE(reports(with_spec("  health:\n    readiness:\n      exec: {command: /bin/check}\n"),
                        DiagnosticCode::type_mismatch, "spec.health.readiness.exec.command", "expected a sequence"));
    EXPECT_TRUE(reports(with_spec("  health:\n    readiness:\n      http: {port: http, path: healthz}\n"),
                        DiagnosticCode::invalid_value, "spec.health.readiness.http.path", "start with '/'"));
    EXPECT_TRUE(reports(with_spec("  health:\n    readiness:\n      http: {port: http, expectStatus: 700}\n"),
                        DiagnosticCode::out_of_range, "spec.health.readiness.http.expectStatus"));
}

TEST(ContractErrors, ProbePortReferences) {
    const std::string typo = with_spec("  health:\n    liveness:\n      tcp:\n        port: htp\n");
    const auto diagnostics = diagnose(typo);
    const Diagnostic* d =
        find_diagnostic(diagnostics, DiagnosticCode::unresolved_reference, "spec.health.liveness.tcp.port");
    ASSERT_NE(d, nullptr) << render(diagnostics, typo);
    EXPECT_EQ(d->hint, "did you mean 'http'?");
    EXPECT_EQ(d->location.line, 22u);
    EXPECT_EQ(d->location.column, 15u);

    EXPECT_TRUE(reports(with_spec("  health:\n    liveness:\n      tcp: {port: 9999}\n"),
                        DiagnosticCode::unresolved_reference, "spec.health.liveness.tcp.port", "9999"));
    EXPECT_TRUE(reports(with_spec("  health:\n    liveness:\n      tcp: {port: dns}\n"), DiagnosticCode::invalid_value,
                        "spec.health.liveness.tcp.port", "uses udp"));
    EXPECT_TRUE(reports(with_spec("  health:\n    liveness:\n      tcp: {port: [1]}\n"), DiagnosticCode::type_mismatch,
                        "spec.health.liveness.tcp.port"));
}

TEST(ContractErrors, ProbeTiming) {
    EXPECT_TRUE(reports(with_spec("  health:\n    liveness:\n      tcp: {port: http}\n      period: 2s\n      timeout: 5s\n"),
                        DiagnosticCode::conflicting_fields, "spec.health.liveness.timeout",
                        "timeout (5s) must not exceed period (2s)"));
    const std::string bare = with_spec("  health:\n    liveness:\n      tcp: {port: http}\n      period: 10\n");
    const auto diagnostics = diagnose(bare);
    const Diagnostic* d = find_diagnostic(diagnostics, DiagnosticCode::type_mismatch, "spec.health.liveness.period");
    ASSERT_NE(d, nullptr);
    EXPECT_EQ(d->hint, "add a unit, e.g. '10s'");
    EXPECT_TRUE(reports(with_spec("  health:\n    liveness:\n      tcp: {port: http}\n      period: 0s\n"),
                        DiagnosticCode::out_of_range, "spec.health.liveness.period"));
    EXPECT_TRUE(reports(with_spec("  health:\n    liveness:\n      tcp: {port: http}\n      period: 1.5s\n"),
                        DiagnosticCode::invalid_value, "spec.health.liveness.period", "fractional"));
    EXPECT_TRUE(reports(with_spec("  health:\n    liveness:\n      tcp: {port: http}\n      successThreshold: 2\n"),
                        DiagnosticCode::invalid_value, "spec.health.liveness.successThreshold", "successThreshold 1"));
    EXPECT_TRUE(reports(with_spec("  health:\n    readiness:\n      tcp: {port: http}\n      failureThreshold: 0\n"),
                        DiagnosticCode::out_of_range, "spec.health.readiness.failureThreshold"));
}

TEST(ContractErrors, Failover) {
    EXPECT_TRUE(reports(with_spec("  failover:\n    strategy: standby\n"), DiagnosticCode::missing_field,
                        "spec.failover", "requires a 'standby' section"));
    EXPECT_TRUE(reports(with_spec("  failover:\n    strategy: restart\n    standby: {replicas: 1}\n"),
                        DiagnosticCode::conflicting_fields, "spec.failover.standby"));
    EXPECT_TRUE(reports(with_spec("  failover:\n    strategy: restrat\n"), DiagnosticCode::invalid_value,
                        "spec.failover.strategy"));
    EXPECT_TRUE(reports(with_spec("  failover:\n    maxRestarts: 2\n"), DiagnosticCode::missing_field, "spec.failover",
                        "'strategy'"));
    EXPECT_TRUE(reports(with_spec("  failover:\n    strategy: migrate\n    backoff: {initial: 10s, max: 5s}\n"),
                        DiagnosticCode::conflicting_fields, "spec.failover.backoff.max", "must not be less than"));
    EXPECT_TRUE(reports(with_spec("  failover:\n    strategy: migrate\n    backoff: {multiplier: 0.5}\n"),
                        DiagnosticCode::out_of_range, "spec.failover.backoff.multiplier"));
    EXPECT_TRUE(reports(with_spec("  failover:\n    strategy: migrate\n    backoff: {multiplier: fast}\n"),
                        DiagnosticCode::type_mismatch, "spec.failover.backoff.multiplier"));
    EXPECT_TRUE(reports(with_spec("  failover:\n    strategy: standby\n    standby: {replicas: 99, mode: lukewarm}\n"),
                        DiagnosticCode::out_of_range, "spec.failover.standby.replicas"));
    EXPECT_TRUE(reports(with_spec("  failover:\n    strategy: standby\n    standby: {replicas: 1, mode: lukewarm}\n"),
                        DiagnosticCode::invalid_value, "spec.failover.standby.mode"));
}

TEST(Contract, DependencyEntriesRecordTheirLocation) {
    const ServiceContract c = parse_valid(with_spec("  dependencies:\n    - db\n    - {service: cache, optional: true}\n"));
    ASSERT_EQ(c.dependencies.size(), 2u);
    EXPECT_EQ(c.dependencies[0].location.line, 20u);
    EXPECT_EQ(c.dependencies[0].location.column, 7u);
    EXPECT_EQ(c.dependencies[1].location.line, 21u);
    EXPECT_TRUE(c.dependencies[1].optional);
}

TEST(ContractErrors, Dependencies) {
    EXPECT_TRUE(reports(with_spec("  dependencies: db\n"), DiagnosticCode::type_mismatch, "spec.dependencies",
                        "expected a sequence"));
    EXPECT_TRUE(reports(with_spec("  dependencies: [db, db]\n"), DiagnosticCode::duplicate_entry,
                        "spec.dependencies[1]", "more than once"));
    EXPECT_TRUE(reports(with_spec("  dependencies: [Bad_Name]\n"), DiagnosticCode::invalid_value,
                        "spec.dependencies[0]", "lowercase"));
    EXPECT_TRUE(reports(with_spec("  dependencies: [{optional: true}]\n"), DiagnosticCode::missing_field,
                        "spec.dependencies[0]", "'service'"));
    EXPECT_TRUE(reports(with_spec("  dependencies: [{service: db, optional: maybe}]\n"), DiagnosticCode::type_mismatch,
                        "spec.dependencies[0].optional"));
    EXPECT_TRUE(reports(with_spec("  dependencies: [{service: db, weight: 2}]\n"), DiagnosticCode::unknown_field,
                        "spec.dependencies[0]", "'weight'"));
    EXPECT_TRUE(reports(with_spec("  dependencies: [42]\n"), DiagnosticCode::type_mismatch, "spec.dependencies[0]",
                        "expected a service name"));
}

TEST(ContractErrors, CollectsAllErrorsSortedBySourcePosition) {
    std::string text = replace_once(fixtures::kBaseYaml, "name: svc", "name: Bad_Name");
    text = replace_once(text, "cores: 1", "cores: 0");
    text = replace_once(text, "hostname: svc.internal", "hostname: -bad-");
    text += "  failover:\n    strategy: sometimes\n";
    const auto diagnostics = diagnose(text);
    ASSERT_EQ(diagnostics.size(), 4u) << render(diagnostics, text);
    EXPECT_EQ(diagnostics[0].path, "metadata.name");
    EXPECT_EQ(diagnostics[1].path, "spec.resources.cpu.cores");
    EXPECT_EQ(diagnostics[2].path, "spec.network.hostname");
    EXPECT_EQ(diagnostics[3].path, "spec.failover.strategy");
    for (std::size_t i = 1; i < diagnostics.size(); ++i) {
        EXPECT_LT(diagnostics[i - 1].location.offset, diagnostics[i].location.offset);
    }
}

TEST(ContractErrors, SyntaxErrorsStopBeforeValidation) {
    const std::string text = replace_once(fixtures::kBaseYaml, "  name: svc", "  name: svc\n  name: other");
    const ContractResult result = parse_contract(text);
    EXPECT_FALSE(result.ok());
    ASSERT_EQ(result.diagnostics.size(), 1u);
    EXPECT_EQ(result.diagnostics[0].code, DiagnosticCode::duplicate_key);
    EXPECT_EQ(result.diagnostics[0].location.line, 5u);

    const ContractResult json = parse_contract("{\"apiVersion\": \"blackbox/v1\",}");
    ASSERT_EQ(json.diagnostics.size(), 1u);
    EXPECT_EQ(json.diagnostics[0].code, DiagnosticCode::syntax_error);
}

// ---------------------------------------------------------------------------- rendering & files

TEST(Diagnostics, FormatsCompilerStyleMessage) {
    const std::string text = replace_once(fixtures::kBaseYaml, "cores: 1", "corez: 1");
    const auto diagnostics = diagnose(text);
    const Diagnostic* d = find_diagnostic(diagnostics, DiagnosticCode::unknown_field, "spec.resources.cpu");
    ASSERT_NE(d, nullptr);
    EXPECT_EQ(format_diagnostic(*d, "svc.yaml", text),
              "svc.yaml:8:7: error[E0103]: spec.resources.cpu: unknown field 'corez'\n"
              " 8 |       corez: 1\n"
              "   |       ^\n"
              "   = help: did you mean 'cores'?\n");
}

TEST(Diagnostics, FormatsWithoutSourceOrLocation) {
    Diagnostic d;
    d.code = DiagnosticCode::io_error;
    d.message = "cannot read";
    EXPECT_EQ(format_diagnostic(d, "x.yaml", ""), "x.yaml: error[E0001]: cannot read\n");
    d.severity = Severity::warning;
    d.location = SourceLocation{2, 3, 0};
    d.hint = "check it";
    EXPECT_EQ(format_diagnostic(d, "x.yaml", ""), "x.yaml:2:3: warning[E0001]: cannot read\n   = help: check it\n");
}

TEST(Diagnostics, CaretAlignsWithTabsAndMultibyteCharacters) {
    Diagnostic d;
    d.message = "m";
    d.location = SourceLocation{1, 4, 0};
    EXPECT_EQ(format_diagnostic(d, "f", "\t\xC3\xA9 x"), "f:1:4: error[E0003]: m\n 1 | \t\xC3\xA9 x\n   | \t  ^\n");
}

class ContractFiles : public ::testing::Test {
protected:
    void SetUp() override {
        std::random_device seed;
        directory_ = std::filesystem::temp_directory_path() / ("bb-contracts-test-" + std::to_string(seed()));
        std::filesystem::create_directories(directory_);
    }
    void TearDown() override {
        std::error_code ignored;
        std::filesystem::remove_all(directory_, ignored);
    }
    std::filesystem::path write(const std::string& name, std::string_view content) const {
        const auto path = directory_ / name;
        std::ofstream(path, std::ios::binary) << content;
        return path;
    }
    std::filesystem::path directory_;
};

TEST_F(ContractFiles, LoadsByExtension) {
    const ContractResult yaml = load_contract(write("c.yml", fixtures::kFullYaml));
    ASSERT_TRUE(yaml.ok()) << render(yaml.diagnostics);
    EXPECT_EQ(yaml.source_text, fixtures::kFullYaml);
    expect_full_contract(*yaml.contract);

    const ContractResult json = load_contract(write("c.json", fixtures::kFullJson));
    ASSERT_TRUE(json.ok()) << render(json.diagnostics);
    expect_full_contract(*json.contract);

    // A .json extension forces the JSON parser, so YAML content is a syntax error.
    const ContractResult forced = load_contract(write("yaml-in-disguise.json", fixtures::kBaseYaml));
    ASSERT_FALSE(forced.ok());
    EXPECT_EQ(forced.diagnostics[0].code, DiagnosticCode::syntax_error);
}

TEST_F(ContractFiles, ReportsIoErrors) {
    const ContractResult missing = load_contract(directory_ / "absent.yaml");
    ASSERT_EQ(missing.diagnostics.size(), 1u);
    EXPECT_EQ(missing.diagnostics[0].code, DiagnosticCode::io_error);
    EXPECT_NE(missing.diagnostics[0].message.find("absent.yaml"), std::string::npos);

    const ContractResult huge = load_contract(write("huge.yaml", std::string(kMaxContractFileBytes + 1, '#')));
    ASSERT_EQ(huge.diagnostics.size(), 1u);
    EXPECT_NE(huge.diagnostics[0].message.find("the limit is"), std::string::npos);

    const ContractResult directory = load_contract(directory_);
    ASSERT_EQ(directory.diagnostics.size(), 1u);
    EXPECT_NE(directory.diagnostics[0].message.find("is a directory"), std::string::npos);
}

}  // namespace
