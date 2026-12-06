// bb-chaos: runs one deterministic fault plan and prints its trace.
//
//   bb-chaos run <plan.json | ->  [--trace <file>] [--summary-only]
//       Runs the plan. The trace (JSON lines, summary last) goes to stdout, or to <file> with
//       only the summary line on stdout; --summary-only prints just the summary.
//       Exit status: 0 every invariant held, 1 violations found, 2 bad usage or plan.
//   bb-chaos validate <plan.json | ->
//       Parses the plan and reports the first problem.
//   bb-chaos points
//       Lists every fail point a plan may arm, one per line.
//   bb-chaos rng <seed> <count>
//       Prints the first <count> SplitMix64 outputs for <seed> (parity with python/chaos/rng.py).

#include "blackbox/chaos/plan.hpp"
#include "blackbox/chaos/rng.hpp"
#include "blackbox/chaos/sim.hpp"

#include <charconv>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <iterator>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace blackbox::chaos;

int usage() {
    std::fputs(
        "usage: bb-chaos run <plan.json|-> [--trace <file>] [--summary-only]\n"
        "       bb-chaos validate <plan.json|->\n"
        "       bb-chaos points\n"
        "       bb-chaos rng <seed> <count>\n",
        stderr);
    return 2;
}

bool read_input(const std::string& path, std::string& out) {
    if (path == "-") {
        out.assign(std::istreambuf_iterator<char>(std::cin), std::istreambuf_iterator<char>());
        return true;
    }
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return false;
    }
    std::ostringstream buffer;
    buffer << in.rdbuf();
    out = buffer.str();
    return true;
}

bool load_plan(const std::string& path, ChaosPlan& plan) {
    std::string text;
    if (!read_input(path, text)) {
        std::fprintf(stderr, "bb-chaos: cannot read %s\n", path.c_str());
        return false;
    }
    std::string error;
    if (parse_plan(text, plan, error)) {
        std::fprintf(stderr, "bb-chaos: invalid plan: %s\n", error.c_str());
        return false;
    }
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    const std::vector<std::string> args(argv + 1, argv + argc);
    if (args.empty()) {
        return usage();
    }
    if (args[0] == "points" && args.size() == 1) {
        for (const std::string_view p : known_fail_points()) {
            std::printf("%.*s\n", static_cast<int>(p.size()), p.data());
        }
        return 0;
    }
    if (args[0] == "rng" && args.size() == 3) {
        std::uint64_t seed = 0;
        std::uint64_t count = 0;
        const auto parse = [](const std::string& text, std::uint64_t& out) {
            const auto r = std::from_chars(text.data(), text.data() + text.size(), out);
            return r.ec == std::errc{} && r.ptr == text.data() + text.size();
        };
        if (!parse(args[1], seed) || !parse(args[2], count)) {
            return usage();
        }
        Rng rng(seed);
        for (std::uint64_t i = 0; i < count; ++i) {
            std::printf("%llu\n", static_cast<unsigned long long>(rng.next()));
        }
        return 0;
    }
    if (args[0] == "validate" && args.size() == 2) {
        ChaosPlan plan;
        if (!load_plan(args[1], plan)) {
            return 2;
        }
        std::printf("ok: seed %llu, %u nodes, %zu faults, %u sagas\n", static_cast<unsigned long long>(plan.seed),
                    plan.nodes, plan.faults.size(), plan.sagas.count);
        return 0;
    }
    if (args[0] != "run" || args.size() < 2) {
        return usage();
    }
    std::string trace_path;
    bool summary_only = false;
    for (std::size_t i = 2; i < args.size(); ++i) {
        if (args[i] == "--trace" && i + 1 < args.size()) {
            trace_path = args[++i];
        } else if (args[i] == "--summary-only") {
            summary_only = true;
        } else {
            return usage();
        }
    }
    ChaosPlan plan;
    if (!load_plan(args[1], plan)) {
        return 2;
    }
    const ChaosResult result = run_chaos(plan);
    if (!trace_path.empty()) {
        std::ofstream out(trace_path, std::ios::binary | std::ios::trunc);
        for (const std::string& line : result.trace) {
            out << line << '\n';
        }
        if (!out) {
            std::fprintf(stderr, "bb-chaos: cannot write %s\n", trace_path.c_str());
            return 2;
        }
    }
    if (summary_only || !trace_path.empty()) {
        std::fwrite(result.trace.back().data(), 1, result.trace.back().size(), stdout);
        std::fputc('\n', stdout);
    } else {
        for (const std::string& line : result.trace) {
            std::fwrite(line.data(), 1, line.size(), stdout);
            std::fputc('\n', stdout);
        }
    }
    return result.ok() ? 0 : 1;
}
