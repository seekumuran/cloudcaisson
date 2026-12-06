#pragma once

// bb-cli: the `blackbox` command-line control client.
//
//   blackbox validate [--format=text|json] [--strict] [--quiet] <contract>...
//   blackbox plan     [--format=text|json] <topology>
//   blackbox inspect  [--format=text|json] <contract-or-topology>
//   blackbox help [<command>] | --help | --version
//
// run() is the whole program minus process concerns, so it can be driven in-process
// (tests, embedding) with arbitrary streams.

#include <iosfwd>
#include <span>
#include <string>

namespace blackbox::cli {

inline constexpr int kExitSuccess = 0;  ///< Everything valid / plan feasible.
inline constexpr int kExitFailure = 1;  ///< Invalid input, unresolved dependencies, infeasible plan, I/O errors.
inline constexpr int kExitUsage = 2;    ///< Malformed command line.

struct Streams {
    std::istream& in;
    std::ostream& out;  ///< Results (reports, plans, JSON documents).
    std::ostream& err;  ///< Diagnostics and usage errors.
};

/// Runs one command. `args` excludes the program name. Returns the process exit status.
[[nodiscard]] int run(std::span<const std::string> args, const Streams& streams);

}  // namespace blackbox::cli
