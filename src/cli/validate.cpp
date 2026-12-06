// blackbox validate: parse and validate service contracts.

#include "commands.hpp"
#include "render.hpp"

#include "blackbox/contracts/contract.hpp"

#include <ostream>

namespace blackbox::cli {

using namespace blackbox::contracts;

namespace {

struct FileReport {
    std::string name;
    std::string source;
    ContractResult result;
    bool valid{false};
};

}  // namespace

int run_validate(const Options& options, const Streams& streams) {
    std::vector<FileReport> reports;
    bool stdin_used = false;
    for (const std::string& argument : options.positionals) {
        FileReport report;
        if (argument == "-") {
            if (stdin_used) {
                streams.err << "blackbox validate: standard input ('-') can only be read once\n";
                return kExitUsage;
            }
            stdin_used = true;
            InputFile input = read_input(argument, streams.in);
            report.name = input.name;
            if (input.error) {
                report.result.diagnostics.push_back(
                    Diagnostic{Severity::error, DiagnosticCode::io_error, {}, *input.error, SourceLocation{}, {}});
            } else {
                report.result = parse_contract(input.text);
                report.source = std::move(input.text);
            }
        } else {
            report.name = argument;
            report.result = load_contract(std::filesystem::path(argument));
            report.source = report.result.source_text;
        }
        const bool warnings = count_severity(report.result.diagnostics, Severity::warning) > 0;
        report.valid = report.result.ok() && !(options.strict && warnings);
        reports.push_back(std::move(report));
    }

    std::size_t valid_count = 0;
    for (const FileReport& report : reports) {
        valid_count += report.valid ? 1 : 0;
    }
    const bool all_valid = valid_count == reports.size();

    if (options.format == OutputFormat::json) {
        JsonWriter json(streams.out);
        json.begin_object();
        json.key("valid").boolean(all_valid);
        json.key("strict").boolean(options.strict);
        json.key("files").begin_array();
        for (const FileReport& report : reports) {
            json.begin_object();
            json.key("file").string(report.name);
            json.key("valid").boolean(report.valid);
            if (report.result.contract) {
                json.key("service").string(report.result.contract->metadata.name);
            } else {
                json.key("service").null();
            }
            json.key("errors").number(count_severity(report.result.diagnostics, Severity::error));
            json.key("warnings").number(count_severity(report.result.diagnostics, Severity::warning));
            json.key("diagnostics").begin_array();
            for (const Diagnostic& diagnostic : report.result.diagnostics) {
                write_diagnostic_json(json, diagnostic, report.name);
            }
            json.end_array();
            json.end_object();
        }
        json.end_array();
        json.end_object();
        json.finish();
        return all_valid ? kExitSuccess : kExitFailure;
    }

    for (const FileReport& report : reports) {
        for (const Diagnostic& diagnostic : report.result.diagnostics) {
            streams.err << format_diagnostic(diagnostic, report.name, report.source);
        }
        if (options.quiet) {
            continue;
        }
        if (report.valid) {
            streams.out << report.name << ": ok (" << report.result.contract->metadata.name << ")";
            if (!report.result.diagnostics.empty()) {
                streams.out << " with " << count_summary(report.result.diagnostics);
            }
            streams.out << '\n';
        } else {
            streams.out << report.name << ": invalid (" << count_summary(report.result.diagnostics)
                        << (report.result.ok() ? "; warnings are errors with --strict" : "") << ")\n";
        }
    }
    if (!options.quiet && reports.size() > 1) {
        streams.out << '\n'
                    << reports.size() << " contracts checked: " << valid_count << " valid, "
                    << (reports.size() - valid_count) << " invalid\n";
    }
    return all_valid ? kExitSuccess : kExitFailure;
}

}  // namespace blackbox::cli
