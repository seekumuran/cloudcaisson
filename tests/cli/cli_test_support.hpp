#pragma once

#include "blackbox/cli/cli.hpp"

#include "contracts/fixtures.hpp"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <random>
#include <sstream>
#include <string>
#include <vector>

namespace blackbox::cli::testing {

struct CliResult {
    int status;
    std::string out;
    std::string err;
};

inline CliResult run_cli(const std::vector<std::string>& args, const std::string& input = {}) {
    std::istringstream in(input);
    std::ostringstream out;
    std::ostringstream err;
    const int status = run(args, Streams{in, out, err});
    return CliResult{status, out.str(), err.str()};
}

inline bool contains(const std::string& haystack, std::string_view needle) {
    return haystack.find(needle) != std::string::npos;
}

/// A minimal valid contract named `name`, with optional dependencies and resources.
inline std::string contract_yaml(const std::string& name, const std::vector<std::string>& dependencies = {},
                                 const std::string& cores = "1", const std::string& memory = "1GiB") {
    std::string text(contracts::fixtures::kBaseYaml);
    auto replace = [&text](std::string_view from, const std::string& to) {
        text.replace(text.find(from), from.size(), to);
    };
    replace("name: svc", "name: " + name);
    replace("cores: 1", "cores: " + cores);
    replace("size: 1GiB", "size: " + memory);
    if (!dependencies.empty()) {
        text += "  dependencies:\n";
        for (const std::string& dependency : dependencies) {
            text += "    - " + dependency + "\n";
        }
    }
    return text;
}

/// Temporary working directory, removed after the test.
class TempDirTest : public ::testing::Test {
protected:
    void SetUp() override {
        std::random_device seed;
        root_ = std::filesystem::temp_directory_path() / ("bb-cli-test-" + std::to_string(seed()));
        std::filesystem::create_directories(root_);
    }
    void TearDown() override {
        std::error_code ignored;
        std::filesystem::remove_all(root_, ignored);
    }
    /// Writes a file and returns its path as a generic (forward-slash) string.
    std::string write(const std::string& relative, std::string_view content) const {
        const auto path = root_ / relative;
        std::filesystem::create_directories(path.parent_path());
        std::ofstream(path, std::ios::binary) << content;
        return path.generic_string();
    }
    static std::string topology_yaml(const std::string& contracts_block, const std::string& nodes_block =
                                                                             "    cpu: 8\n    memory: 32GiB\n") {
        return "apiVersion: blackbox/v1\nkind: Topology\nmetadata:\n  name: test-topology\nspec:\n  contracts:\n" +
               contracts_block + "  nodes:\n" + nodes_block;
    }
    std::filesystem::path root_;
};

}  // namespace blackbox::cli::testing
