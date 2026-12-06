#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace blackbox::contracts {

/// Position of a character in the source text.
struct SourceLocation {
    std::uint32_t line{0};    ///< 1-based; 0 means "unknown".
    std::uint32_t column{0};  ///< 1-based, counted in Unicode code points.
    std::size_t offset{0};    ///< Byte offset into the source text.

    [[nodiscard]] constexpr bool known() const noexcept { return line != 0; }

    friend constexpr bool operator==(const SourceLocation&, const SourceLocation&) noexcept = default;
};

enum class Severity : std::uint8_t { warning, error };

/// Stable diagnostic codes. Values are rendered as `E<code>` and must never be renumbered.
enum class DiagnosticCode : std::uint16_t {
    // Input and syntax.
    io_error = 1,
    invalid_encoding = 2,
    syntax_error = 3,
    unsupported_feature = 4,
    duplicate_key = 5,
    nesting_too_deep = 6,
    // Schema.
    type_mismatch = 101,
    missing_field = 102,
    unknown_field = 103,
    invalid_value = 104,
    out_of_range = 105,
    duplicate_entry = 106,
    unresolved_reference = 107,
    conflicting_fields = 108,
    ineffective_setting = 109,
    // Deployment resolution.
    dependency_cycle = 110,
    resource_exceeds_capacity = 111,
};

[[nodiscard]] std::string_view to_string(Severity severity) noexcept;
[[nodiscard]] std::string_view to_string(DiagnosticCode code) noexcept;

struct Diagnostic {
    Severity severity{Severity::error};
    DiagnosticCode code{DiagnosticCode::syntax_error};
    std::string path;  ///< Dotted schema path such as "spec.network.ports[1].port"; empty for syntax errors.
    std::string message;
    SourceLocation location;
    std::string hint;  ///< Optional remediation advice; empty when there is none.
};

/// Renders a diagnostic in compiler style, including the offending source line and a caret:
///
///     contract.yaml:12:7: error[E0103]: spec.resources.cpu: unknown field 'corez'
///      12 |       corez: 4
///         |       ^
///         = help: did you mean 'cores'?
///
/// `source_text` may be empty, in which case the snippet is omitted.
[[nodiscard]] std::string format_diagnostic(const Diagnostic& diagnostic, std::string_view source_name,
                                            std::string_view source_text);

[[nodiscard]] bool has_errors(const std::vector<Diagnostic>& diagnostics) noexcept;

/// The candidate closest to `word` (case-insensitive edit distance) if it is close enough
/// to be a plausible typo; used for "did you mean" hints.
[[nodiscard]] std::optional<std::string_view> closest_match(std::string_view word,
                                                            std::span<const std::string_view> candidates);

}  // namespace blackbox::contracts
