#pragma once

// Shared output helpers for the bb-cli commands.

#include "json_writer.hpp"

#include "blackbox/contracts/contract.hpp"
#include "blackbox/contracts/diagnostic.hpp"
#include "blackbox/contracts/resolution.hpp"

#include <cstdint>
#include <filesystem>
#include <iosfwd>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace blackbox::cli {

/// Cores as a decimal: "4", "2.5", "0.125" (accepted by contracts as a CPU quantity).
[[nodiscard]] std::string format_cpu(std::uint64_t millicores);

/// "cpu=15.5 memory=68GiB vram=48GiB gpus=2 nvme=1536GiB" (CPU in decimal cores).
[[nodiscard]] std::string format_envelope(const contracts::ResourceEnvelope& envelope);

/// Forward-slash path for stable, platform-independent output.
[[nodiscard]] std::string display_path(const std::filesystem::path& path);

[[nodiscard]] std::size_t count_severity(const std::vector<contracts::Diagnostic>& diagnostics,
                                         contracts::Severity severity);
/// "2 errors, 1 warning"
[[nodiscard]] std::string count_summary(const std::vector<contracts::Diagnostic>& diagnostics);

/// Left-aligned text table; the last column is not padded.
class Table {
public:
    explicit Table(std::vector<std::string> headers);
    void add_row(std::vector<std::string> cells);
    void print(std::ostream& out, std::string_view indent = "  ") const;

private:
    std::vector<std::vector<std::string>> rows_;
};

/// "  label          value" with a fixed label column.
void print_field(std::ostream& out, std::string_view label, std::string_view value);

void write_diagnostic_json(JsonWriter& json, const contracts::Diagnostic& diagnostic, std::string_view file);
void write_envelope_json(JsonWriter& json, const contracts::ResourceEnvelope& envelope);
/// The contract as a canonical ServiceContract document with every default made explicit.
void write_contract_json(JsonWriter& json, const contracts::ServiceContract& contract);

/// Reads a whole input file ('-' = `in`) of at most kMaxContractFileBytes.
struct InputFile {
    std::string name;
    std::string text;
    std::optional<std::string> error;
};
[[nodiscard]] InputFile read_input(const std::string& argument, std::istream& in);

}  // namespace blackbox::cli
