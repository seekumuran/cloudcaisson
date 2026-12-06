#pragma once

#include "blackbox/cli/cli.hpp"

#include <string>
#include <vector>

namespace blackbox::cli {

enum class OutputFormat { text, json };

/// A parsed command line for one command.
struct Options {
    std::vector<std::string> positionals;
    OutputFormat format{OutputFormat::text};
    bool strict{false};
    bool quiet{false};
};

int run_validate(const Options& options, const Streams& streams);
int run_plan(const Options& options, const Streams& streams);
int run_inspect(const Options& options, const Streams& streams);

}  // namespace blackbox::cli
