#include "source_file.hpp"

#include "text.hpp"

#include <algorithm>
#include <fstream>
#include <iterator>
#include <system_error>

namespace blackbox::contracts::detail {

std::string display_path(const std::filesystem::path& path) {
    const std::u8string utf8 = path.u8string();
    return std::string(utf8.begin(), utf8.end());
}

Format sniff_format(std::string_view text) noexcept {
    std::size_t pos = has_bom(text) ? 3 : 0;
    while (pos < text.size() && (text[pos] == ' ' || text[pos] == '\t' || text[pos] == '\n' || text[pos] == '\r')) {
        ++pos;
    }
    if (pos < text.size() && (text[pos] == '{' || text[pos] == '[')) {
        return Format::json;
    }
    return Format::yaml;
}

Format format_for(const std::filesystem::path& path, Format requested, std::string_view text) noexcept {
    if (requested != Format::auto_detect) {
        return requested;
    }
    const std::filesystem::path extension = path.extension();
    if (extension == ".json") {
        return Format::json;
    }
    if (extension == ".yaml" || extension == ".yml") {
        return Format::yaml;
    }
    return sniff_format(text);
}

DocumentResult parse_document(std::string_view text, Format format) {
    if (format == Format::auto_detect) {
        format = sniff_format(text);
    }
    return format == Format::json ? parse_json(text) : parse_yaml(text);
}

std::optional<Diagnostic> read_source_file(const std::filesystem::path& path, std::uintmax_t max_bytes,
                                           std::string& text) {
    const std::string name = display_path(path);
    auto failure = [](std::string message) {
        return Diagnostic{Severity::error, DiagnosticCode::io_error, {}, std::move(message), SourceLocation{}, {}};
    };
    std::error_code ec;
    if (std::filesystem::is_directory(path, ec)) {
        return failure("'" + name + "' is a directory, not a file");
    }
    const std::uintmax_t size = std::filesystem::file_size(path, ec);
    if (ec) {
        return failure("cannot read '" + name + "': " + ec.message());
    }
    if (size > max_bytes) {
        return failure("'" + name + "' is " + std::to_string(size) + " bytes; the limit is " +
                       std::to_string(max_bytes) + " bytes");
    }
    std::ifstream stream(path, std::ios::binary);
    if (!stream) {
        return failure("cannot open '" + name + "'");
    }
    text.assign(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
    if (stream.bad()) {
        return failure("error while reading '" + name + "'");
    }
    return std::nullopt;
}

void sort_by_position(std::vector<Diagnostic>& diagnostics) {
    std::stable_sort(diagnostics.begin(), diagnostics.end(), [](const Diagnostic& a, const Diagnostic& b) {
        if (a.location.known() != b.location.known()) {
            return a.location.known();
        }
        return a.location.offset < b.location.offset;
    });
}

}  // namespace blackbox::contracts::detail
