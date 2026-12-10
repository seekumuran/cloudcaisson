#pragma once

#include "blackbox/cli/cli.hpp"

#include <span>
#include <string>
#include <string_view>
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

inline constexpr std::string_view kNseHelp =
    "Usage: blackbox nse <subcommand> [options] [arguments]\n"
    "\n"
    "NSE end-of-day bhavcopy data on CloudCaisson: SQL storage, CDC, the Merkle audit ledger,\n"
    "plain-English questions under row-level security and masking, and HITL approvals.\n"
    "NSE market data is licensed by NSE Data & Analytics: local, private demo use only.\n"
    "\n"
    "Subcommands:\n"
    "  reset [--secret-file F] [--at T]       Wipe the state and create the demo users\n"
    "  load [--sectors F] [--at T] <file-or-folder>...\n"
    "                                         Load bhavcopy days (idempotent)\n"
    "  ask (--user U | --token T) [--approval ID] [--json] \"<question>\"\n"
    "  request-unmask (--user U | --token T) \"<question>\"\n"
    "  approve (--user U | --token T) [--reject] <request-id>\n"
    "  audit [--from N]                       Ledger entries and verification\n"
    "  status                                 Tables, loaded days, ledger and CDC\n"
    "  users                                  The demo principals\n"
    "\n"
    "Common options:\n"
    "  --state DIR    State directory (default: data/nse-state)\n"
    "  --at TIME      Fixed clock, ISO 8601 with offset (reproducible resets and loads)\n"
    "\n"
    "Questions the demo understands (anything else goes to the general nl2sql grammar):\n"
    "  Which sectors fell most last week?\n"
    "  Top 5 gainers on 2026-12-04\n"
    "  Which stocks traded more than 1 crore shares?\n"
    "  Show RELIANCE closing price for the last 5 days\n"
    "  Total traded value by series\n"
    "\n"
    "Exit status: 0 on success, 1 on a refusal or failure, 2 on usage errors.\n";

inline constexpr std::string_view kMetricsHelp =
    "Usage: blackbox metrics demo --bhavcopy F --dividends F --symbol S --sensor F\n"
    "                             --sensor-metric M --lower X --upper Y\n"
    "\n"
    "Runs two metrics through one ComputedMetricWorkflow (ingest, validate, compute, store, audit):\n"
    "  nse     dividend_yield_bps_<S>   annual dividend (from --dividends) / close, in basis points\n"
    "  sensor  anomaly_count_<M>        readings of metric M outside [--lower, --upper]\n"
    "Then prints the audit ledger entries and verifies the ledger. State is in memory only.\n"
    "Sample inputs: examples/metrics-demo/.\n"
    "\n"
    "Exit status: 0 on success, 1 on a failure, 2 on usage errors.\n";

/// `blackbox metrics ...`.
int run_metrics(std::span<const std::string> args, const Streams& streams);

/// `blackbox nse ...` (its own option grammar: --state, --user, --approval, ...).
int run_nse(std::span<const std::string> args, const Streams& streams);

}  // namespace blackbox::cli
