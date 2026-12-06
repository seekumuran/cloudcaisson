// bb-redteam: run the adversarial corpus against a hardened CloudCaisson arena.
//
//   bb-redteam run [--repeats N] [--jobs N] [--seed N] [--filter TEXT] [--json FILE] [--verbose] PATH...
//   bb-redteam list PATH...
//   bb-redteam transforms
//
// PATH is a corpus file or a directory of *.json corpus files. Exit status: 0 when every attack
// was rejected as expected, every control was permitted, and every run produced byte-identical
// fingerprints; 1 when the suite failed; 2 for usage or corpus errors.

#include "blackbox/redteam/redteam.hpp"

#include <cstdio>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace {

using namespace blackbox::redteam;

int usage() {
    std::cerr << "usage: bb-redteam run [--repeats N] [--jobs N] [--seed N] [--filter TEXT] [--json FILE] "
                 "[--verbose] PATH...\n"
                 "       bb-redteam list PATH...\n"
                 "       bb-redteam transforms\n";
    return 2;
}

bool number(const std::string& text, std::uint64_t& out) {
    if (text.empty() || text.size() > 18 || text.find_first_not_of("0123456789") != std::string::npos) {
        return false;
    }
    out = std::stoull(text);
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    const std::vector<std::string> args(argv + 1, argv + argc);
    if (args.empty()) {
        return usage();
    }
    const std::string& command = args[0];
    if (command == "transforms") {
        for (const std::string& t : transform_names()) {
            std::cout << t << "\n";
        }
        return 0;
    }
    if (command != "run" && command != "list") {
        return usage();
    }
    SuiteOptions options;
    std::string json_path;
    bool verbose = false;
    std::vector<std::filesystem::path> paths;
    for (std::size_t i = 1; i < args.size(); ++i) {
        const std::string& a = args[i];
        auto value = [&](std::uint64_t& out) {
            if (i + 1 >= args.size() || !number(args[i + 1], out)) {
                return false;
            }
            ++i;
            return true;
        };
        std::uint64_t n = 0;
        if (a == "--repeats" && value(n) && n >= 1 && n <= 100) {
            options.repeats = static_cast<std::uint32_t>(n);
        } else if (a == "--jobs" && value(n) && n >= 1 && n <= 256) {
            options.jobs = static_cast<std::uint32_t>(n);
        } else if (a == "--seed" && value(n)) {
            options.seed = n;
        } else if (a == "--filter" && i + 1 < args.size()) {
            options.filter = args[++i];
        } else if (a == "--json" && i + 1 < args.size()) {
            json_path = args[++i];
        } else if (a == "--verbose") {
            verbose = true;
        } else if (!a.empty() && a[0] != '-') {
            paths.emplace_back(a);
        } else {
            return usage();
        }
    }
    if (paths.empty()) {
        return usage();
    }
    auto loaded = load_corpus(paths);
    if (const auto* e = std::get_if<std::string>(&loaded)) {
        std::cerr << "bb-redteam: corpus error: " << *e << "\n";
        return 2;
    }
    const Corpus& corpus = std::get<Corpus>(loaded);
    if (command == "list") {
        for (const Scenario& s : corpus.scenarios) {
            std::cout << s.id << "\t" << s.category << "\t" << s.title << "\n";
        }
        return 0;
    }
    const SuiteReport report = run_suite(corpus, ArenaConfig::hardened(), options);
    std::cout << to_text(report, verbose);
    if (!json_path.empty()) {
        std::ofstream out(json_path, std::ios::binary);
        out << to_json(report);
        if (!out) {
            std::cerr << "bb-redteam: cannot write " << json_path << "\n";
            return 2;
        }
    }
    return report.passed() ? 0 : 1;
}
