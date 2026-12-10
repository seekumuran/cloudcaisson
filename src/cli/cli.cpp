// Command dispatch, option parsing and help for the `blackbox` CLI.

#include "blackbox/cli/cli.hpp"

#include "commands.hpp"

#include "blackbox/contracts/diagnostic.hpp"
#include "blackbox/version.hpp"

#include <array>
#include <limits>
#include <optional>
#include <ostream>
#include <string_view>
#include <vector>

namespace blackbox::cli {

namespace {

using Handler = int (*)(const Options&, const Streams&);

struct CommandSpec {
    std::string_view name;
    std::string_view summary;
    std::string_view help;
    std::size_t min_arguments;
    std::size_t max_arguments;
    bool accepts_strict;
    bool accepts_quiet;
    Handler handler;
};

constexpr std::size_t kUnlimited = std::numeric_limits<std::size_t>::max();

constexpr std::string_view kValidateHelp =
    "Usage: blackbox validate [--format=text|json] [--strict] [--quiet] <contract>...\n"
    "\n"
    "Parse and validate service contracts (YAML or JSON). Use '-' to read a contract\n"
    "from standard input. Diagnostics go to standard error; results to standard output.\n"
    "\n"
    "Options:\n"
    "  --format=text|json   Output format (default: text)\n"
    "  --strict             Treat warnings as errors\n"
    "  -q, --quiet          Print only diagnostics\n"
    "  -h, --help           Show this help\n"
    "\n"
    "Exit status: 0 if every contract is valid, 1 otherwise, 2 on usage errors.\n";

constexpr std::string_view kPlanHelp =
    "Usage: blackbox plan [--format=text|json] <topology>\n"
    "\n"
    "Load a topology and every contract it references, resolve the dependency graph\n"
    "into startup waves, and pack the services onto the topology's nodes.\n"
    "\n"
    "Options:\n"
    "  --format=text|json   Output format (default: text)\n"
    "  -h, --help           Show this help\n"
    "\n"
    "Exit status: 0 if the plan is feasible; 1 if a document is invalid, dependencies\n"
    "cannot be resolved, or the services do not fit; 2 on usage errors.\n";

constexpr std::string_view kInspectHelp =
    "Usage: blackbox inspect [--format=text|json] <contract-or-topology>\n"
    "\n"
    "Show a service contract with every default applied, or summarize a topology and\n"
    "the contracts it references. For contracts, --format=json prints a canonical\n"
    "contract document that 'blackbox validate' accepts.\n"
    "\n"
    "Options:\n"
    "  --format=text|json   Output format (default: text)\n"
    "  -h, --help           Show this help\n"
    "\n"
    "Exit status: 0 on success, 1 if the document is invalid, 2 on usage errors.\n";

constexpr std::array<CommandSpec, 3> kCommands{{
    {"validate", "Validate one or more service contracts", kValidateHelp, 1, kUnlimited, true, true, run_validate},
    {"plan", "Resolve a topology into startup waves and a node plan", kPlanHelp, 1, 1, false, false, run_plan},
    {"inspect", "Show a contract or topology with all defaults applied", kInspectHelp, 1, 1, false, false,
     run_inspect},
}};

void print_overview(std::ostream& out) {
    out << "blackbox - CloudCaisson control client\n"
           "\n"
           "Usage: blackbox <command> [options] [arguments]\n"
           "\n"
           "Commands:\n";
    for (const CommandSpec& command : kCommands) {
        std::string line = "  ";
        line += command.name;
        line.append(10 - command.name.size(), ' ');
        line += command.summary;
        out << line << '\n';
    }
    out << "  nse       NSE end-of-day demo: reset, load, ask, approve, audit\n"
           "  metrics   Computed-metric workflow demo (NSE dividend yield + sensor anomalies)\n"
           "  help     Show help for a command\n"
           "  version   Print the version\n"
           "\n"
           "Run 'blackbox help <command>' for details on a command.\n";
}

void print_version(std::ostream& out) {
    out << "blackbox " << kVersionString << '\n';
}

const CommandSpec* find_command(std::string_view name) {
    for (const CommandSpec& command : kCommands) {
        if (command.name == name) {
            return &command;
        }
    }
    return nullptr;
}

int unknown_command(std::string_view name, std::ostream& err) {
    std::array<std::string_view, kCommands.size() + 4> names{};
    for (std::size_t i = 0; i < kCommands.size(); ++i) {
        names[i] = kCommands[i].name;
    }
    names[kCommands.size()] = "help";
    names[kCommands.size() + 1] = "version";
    names[kCommands.size() + 2] = "nse";
    names[kCommands.size() + 3] = "metrics";
    err << "blackbox: unknown command '" << name << "'";
    if (const auto suggestion = contracts::closest_match(name, names)) {
        err << " (did you mean '" << *suggestion << "'?)";
    }
    err << "\nRun 'blackbox --help' for a list of commands.\n";
    return kExitUsage;
}

int usage_error(const CommandSpec& command, const std::string& message, std::ostream& err) {
    err << "blackbox " << command.name << ": " << message << "\nRun 'blackbox help " << command.name
        << "' for usage.\n";
    return kExitUsage;
}

int run_command(const CommandSpec& command, std::span<const std::string> args, const Streams& streams) {
    Options options;
    std::vector<std::string_view> known{"--format", "--help"};
    if (command.accepts_strict) {
        known.push_back("--strict");
    }
    if (command.accepts_quiet) {
        known.push_back("--quiet");
    }

    bool options_ended = false;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string& arg = args[i];
        if (options_ended || arg == "-" || arg.empty() || arg.front() != '-') {
            options.positionals.push_back(arg);
            continue;
        }
        if (arg == "--") {
            options_ended = true;
            continue;
        }
        if (arg == "-h" || arg == "--help") {
            streams.out << command.help;
            return kExitSuccess;
        }
        if (arg == "-q" && command.accepts_quiet) {
            options.quiet = true;
            continue;
        }
        const std::size_t equals = arg.find('=');
        const std::string name = arg.substr(0, equals);
        std::optional<std::string> value;
        if (equals != std::string::npos) {
            value = arg.substr(equals + 1);
        }
        if (name == "--format") {
            if (!value) {
                if (i + 1 >= args.size()) {
                    return usage_error(command, "option '--format' requires a value (text or json)", streams.err);
                }
                value = args[++i];
            }
            if (*value == "text") {
                options.format = OutputFormat::text;
            } else if (*value == "json") {
                options.format = OutputFormat::json;
            } else {
                return usage_error(command, "invalid value '" + *value + "' for '--format'; expected text or json",
                                   streams.err);
            }
            continue;
        }
        const bool is_flag = (name == "--strict" && command.accepts_strict) || (name == "--quiet" && command.accepts_quiet);
        if (is_flag) {
            if (value) {
                return usage_error(command, "option '" + name + "' does not take a value", streams.err);
            }
            (name == "--strict" ? options.strict : options.quiet) = true;
            continue;
        }
        std::string message = "unknown option '" + name + "'";
        if (const auto suggestion = contracts::closest_match(name, known)) {
            message += " (did you mean '" + std::string(*suggestion) + "'?)";
        }
        return usage_error(command, message, streams.err);
    }

    const std::size_t count = options.positionals.size();
    if (count < command.min_arguments) {
        return usage_error(command, "missing argument", streams.err);
    }
    if (count > command.max_arguments) {
        return usage_error(command, "expected " + std::to_string(command.max_arguments) + " argument" +
                                        (command.max_arguments == 1 ? "" : "s") + ", got " + std::to_string(count),
                           streams.err);
    }
    return command.handler(options, streams);
}

}  // namespace

int run(std::span<const std::string> args, const Streams& streams) {
    if (args.empty()) {
        print_overview(streams.err);
        return kExitUsage;
    }
    const std::string& first = args.front();
    if (first == "-h" || first == "--help") {
        print_overview(streams.out);
        return kExitSuccess;
    }
    if (first == "--version" || first == "version") {
        if (args.size() > 1) {
            streams.err << "blackbox version: unexpected argument '" << args[1] << "'\n";
            return kExitUsage;
        }
        print_version(streams.out);
        return kExitSuccess;
    }
    if (first == "help") {
        if (args.size() == 1) {
            print_overview(streams.out);
            return kExitSuccess;
        }
        if (args.size() > 2) {
            streams.err << "blackbox help: expected at most one command name\n";
            return kExitUsage;
        }
        if (const CommandSpec* command = find_command(args[1])) {
            streams.out << command->help;
            return kExitSuccess;
        }
        if (args[1] == "nse") {
            streams.out << kNseHelp;
            return kExitSuccess;
        }
        if (args[1] == "metrics") {
            streams.out << kMetricsHelp;
            return kExitSuccess;
        }
        return unknown_command(args[1], streams.err);
    }
    if (!first.empty() && first.front() == '-') {
        streams.err << "blackbox: unknown option '" << first << "'\nRun 'blackbox --help' for usage.\n";
        return kExitUsage;
    }
    if (first == "nse") {
        return run_nse(args.subspan(1), streams);
    }
    if (first == "metrics") {
        return run_metrics(args.subspan(1), streams);
    }
    const CommandSpec* command = find_command(first);
    if (command == nullptr) {
        return unknown_command(first, streams.err);
    }
    return run_command(*command, args.subspan(1), streams);
}

}  // namespace blackbox::cli
