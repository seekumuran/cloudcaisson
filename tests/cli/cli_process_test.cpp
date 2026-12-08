// End-to-end tests that run the real `blackbox` executable as a child process, checking
// exit statuses and that results and diagnostics land on the right streams.

#include "cli_test_support.hpp"

#include "blackbox/version.hpp"

#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#ifndef _WIN32
#include <sys/wait.h>
#endif

namespace {

using namespace blackbox::cli::testing;

struct ProcessResult {
    int status;
    std::string out;
    std::string err;
};

std::string quote(const std::string& text) {
    return "\"" + text + "\"";
}

std::string slurp(const std::filesystem::path& path) {
    std::ifstream stream(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
}

class ProcessTest : public TempDirTest {
protected:
    ProcessResult run_process(const std::vector<std::string>& args) const {
        const auto out_file = root_ / "stdout.txt";
        const auto err_file = root_ / "stderr.txt";
        std::string command = quote(BLACKBOX_CLI_EXECUTABLE);
        for (const std::string& arg : args) {
            command += " " + quote(arg);
        }
        command += " > " + quote(out_file.string()) + " 2> " + quote(err_file.string());
#ifdef _WIN32
        // cmd.exe strips one pair of outer quotes from the whole command line.
        command = "\"" + command + "\"";
        const int status = std::system(command.c_str());
#else
        int raw = std::system(command.c_str());  // not const: macOS W* macros cast &raw to int*
        const int status = WIFEXITED(raw) ? WEXITSTATUS(raw) : -1;
#endif
        return ProcessResult{status, slurp(out_file), slurp(err_file)};
    }
};

TEST_F(ProcessTest, Version) {
    const ProcessResult r = run_process({"--version"});
    EXPECT_EQ(r.status, 0);
    EXPECT_TRUE(contains(r.out, "blackbox " + std::string(blackbox::kVersionString)));
}

TEST_F(ProcessTest, UsageErrorExitsWithTwo) {
    const ProcessResult r = run_process({"valdate", "x.yaml"});
    EXPECT_EQ(r.status, 2);
    EXPECT_TRUE(r.out.empty());
    EXPECT_TRUE(contains(r.err, "did you mean 'validate'?"));
}

TEST_F(ProcessTest, ValidateSeparatesResultsFromDiagnostics) {
    const std::string good = write("good.yaml", contract_yaml("good"));
    const std::string bad = write("bad.yaml", contract_yaml("bad", {}, "0"));
    const ProcessResult r = run_process({"validate", good, bad});
    EXPECT_EQ(r.status, 1);
    EXPECT_TRUE(contains(r.out, "good.yaml: ok (good)"));
    EXPECT_TRUE(contains(r.out, "bad.yaml: invalid (1 error, 0 warnings)"));
    EXPECT_FALSE(contains(r.out, "error["));
    EXPECT_TRUE(contains(r.err, "bad.yaml:8:14: error[E0105]: spec.resources.cpu.cores"));
}

TEST_F(ProcessTest, PlansTheExampleDeployment) {
    const ProcessResult r = run_process({"plan", std::string(BLACKBOX_EXAMPLES_DIR) + "/deployment/topology.yaml"});
    EXPECT_EQ(r.status, 0) << r.err;
    EXPECT_TRUE(contains(r.out, "plan 'ml-inference': ok (4 services on 2 nodes)"));
}

TEST_F(ProcessTest, CyclicTopologyExitsWithOne) {
    write("a.yaml", contract_yaml("a", {"b"}));
    write("b.yaml", contract_yaml("b", {"a"}));
    const std::string topology = write("topology.yaml", topology_yaml("    - a.yaml\n    - b.yaml\n"));
    const ProcessResult r = run_process({"plan", "--format=json", topology});
    EXPECT_EQ(r.status, 1);
    EXPECT_TRUE(contains(r.out, "\"valid\": false"));
    EXPECT_TRUE(contains(r.out, "circular dependency: a -> b -> a"));
}

}  // namespace
