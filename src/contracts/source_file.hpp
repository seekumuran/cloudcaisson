#pragma once

// Internal helpers shared by the document loaders (contracts and topologies).

#include "blackbox/contracts/contract.hpp"
#include "blackbox/contracts/diagnostic.hpp"
#include "blackbox/contracts/document.hpp"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace blackbox::contracts::detail {

/// UTF-8 rendering of a path for messages.
[[nodiscard]] std::string display_path(const std::filesystem::path& path);

/// JSON if the first significant character is '{' or '[', YAML otherwise.
[[nodiscard]] Format sniff_format(std::string_view text) noexcept;

/// Resolves Format::auto_detect from the file extension (.json, .yaml, .yml), falling back
/// to sniffing the content.
[[nodiscard]] Format format_for(const std::filesystem::path& path, Format requested, std::string_view text) noexcept;

/// Parses text with the parser selected by `format` (auto_detect sniffs the content).
[[nodiscard]] DocumentResult parse_document(std::string_view text, Format format);

/// Reads a whole file of at most `max_bytes`. On failure returns an io_error diagnostic.
[[nodiscard]] std::optional<Diagnostic> read_source_file(const std::filesystem::path& path, std::uintmax_t max_bytes,
                                                         std::string& text);

/// Stable sort by source position; diagnostics without a location go last.
void sort_by_position(std::vector<Diagnostic>& diagnostics);

}  // namespace blackbox::contracts::detail
