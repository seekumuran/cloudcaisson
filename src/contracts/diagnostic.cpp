#include "blackbox/contracts/diagnostic.hpp"

#include "text.hpp"

#include <algorithm>

namespace blackbox::contracts {

std::string_view to_string(Severity severity) noexcept {
    switch (severity) {
        case Severity::warning:
            return "warning";
        case Severity::error:
            return "error";
    }
    return "error";
}

std::string_view to_string(DiagnosticCode code) noexcept {
    switch (code) {
        case DiagnosticCode::io_error:
            return "io-error";
        case DiagnosticCode::invalid_encoding:
            return "invalid-encoding";
        case DiagnosticCode::syntax_error:
            return "syntax-error";
        case DiagnosticCode::unsupported_feature:
            return "unsupported-feature";
        case DiagnosticCode::duplicate_key:
            return "duplicate-key";
        case DiagnosticCode::nesting_too_deep:
            return "nesting-too-deep";
        case DiagnosticCode::type_mismatch:
            return "type-mismatch";
        case DiagnosticCode::missing_field:
            return "missing-field";
        case DiagnosticCode::unknown_field:
            return "unknown-field";
        case DiagnosticCode::invalid_value:
            return "invalid-value";
        case DiagnosticCode::out_of_range:
            return "out-of-range";
        case DiagnosticCode::duplicate_entry:
            return "duplicate-entry";
        case DiagnosticCode::unresolved_reference:
            return "unresolved-reference";
        case DiagnosticCode::conflicting_fields:
            return "conflicting-fields";
        case DiagnosticCode::ineffective_setting:
            return "ineffective-setting";
        case DiagnosticCode::dependency_cycle:
            return "dependency-cycle";
        case DiagnosticCode::resource_exceeds_capacity:
            return "resource-exceeds-capacity";
    }
    return "unknown";
}

std::string format_diagnostic(const Diagnostic& diagnostic, std::string_view source_name,
                              std::string_view source_text) {
    std::string out(source_name);
    if (diagnostic.location.known()) {
        out += ':';
        out += std::to_string(diagnostic.location.line);
        out += ':';
        out += std::to_string(diagnostic.location.column);
    }
    out += ": ";
    out += to_string(diagnostic.severity);

    const std::string code = std::to_string(static_cast<unsigned>(diagnostic.code));
    out += "[E";
    out.append(4 - std::min<std::size_t>(4, code.size()), '0');
    out += code;
    out += "]: ";

    if (!diagnostic.path.empty()) {
        out += diagnostic.path;
        out += ": ";
    }
    out += diagnostic.message;
    out += '\n';

    std::size_t gutter = 1;
    if (diagnostic.location.known() && !source_text.empty()) {
        const detail::LineIndex index(source_text);
        const std::size_t line_index = diagnostic.location.line - 1;
        if (line_index < index.line_count()) {
            const std::string number = std::to_string(diagnostic.location.line);
            gutter = number.size();
            const std::string_view line = index.line_text(line_index);

            out += ' ';
            out += number;
            out += " | ";
            out += line;
            out += '\n';

            out += ' ';
            out.append(gutter, ' ');
            out += " | ";
            std::uint32_t column = 1;
            for (std::size_t i = 0; i < line.size() && column < diagnostic.location.column; ++i) {
                const auto byte = static_cast<unsigned char>(line[i]);
                if ((byte & 0xC0u) == 0x80u) {
                    continue;
                }
                out += byte == '\t' ? '\t' : ' ';
                ++column;
            }
            out += "^\n";
        }
    }

    if (!diagnostic.hint.empty()) {
        out += ' ';
        out.append(gutter, ' ');
        out += " = help: ";
        out += diagnostic.hint;
        out += '\n';
    }
    return out;
}

std::optional<std::string_view> closest_match(std::string_view word, std::span<const std::string_view> candidates) {
    return detail::closest_match(word, candidates);
}

bool has_errors(const std::vector<Diagnostic>& diagnostics) noexcept {
    return std::any_of(diagnostics.begin(), diagnostics.end(),
                       [](const Diagnostic& d) { return d.severity == Severity::error; });
}

}  // namespace blackbox::contracts
