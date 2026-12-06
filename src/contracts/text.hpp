#pragma once

// Internal text utilities shared by the contract parsers. Not part of the public API.

#include "blackbox/contracts/diagnostic.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace blackbox::contracts::detail {

/// True when the text starts with a UTF-8 byte order mark.
[[nodiscard]] bool has_bom(std::string_view text) noexcept;

/// Maps byte offsets to line/column positions. Lines end at "\n", "\r\n" or a lone "\r".
class LineIndex {
public:
    explicit LineIndex(std::string_view text);

    [[nodiscard]] std::size_t line_count() const noexcept { return starts_.size(); }
    /// First byte of a line (0-based index), skipping a leading byte order mark on line 0.
    [[nodiscard]] std::size_t line_begin(std::size_t line) const noexcept;
    /// One past the last byte of a line, excluding the line terminator.
    [[nodiscard]] std::size_t line_end(std::size_t line) const noexcept { return ends_[line]; }
    [[nodiscard]] std::string_view line_text(std::size_t line) const noexcept;
    /// 0-based line index containing `offset` (offsets past the end map to the last line).
    [[nodiscard]] std::size_t line_of(std::size_t offset) const noexcept;
    [[nodiscard]] SourceLocation locate(std::size_t offset) const noexcept;

private:
    std::string_view text_;
    std::vector<std::size_t> starts_;
    std::vector<std::size_t> ends_;
};

/// Offset of the first byte that is not part of a well-formed UTF-8 sequence
/// (overlong forms, surrogates and code points above U+10FFFF are rejected).
[[nodiscard]] std::optional<std::size_t> find_invalid_utf8(std::string_view text) noexcept;

void append_utf8(std::string& out, char32_t code_point);

/// Human-readable description of the character at `offset`: "'x'", "line break", "U+00E9", "end of input".
[[nodiscard]] std::string describe_char(std::string_view text, std::size_t offset);

/// "[+-]?[0-9]+" to int64; nullopt on malformed input or overflow.
[[nodiscard]] std::optional<std::int64_t> parse_int64(std::string_view text) noexcept;

/// Decimal floating-point literal (optional leading '+'); nullopt on malformed input or overflow.
[[nodiscard]] std::optional<double> parse_double(std::string_view text) noexcept;

/// Shortest round-trip representation of a double.
[[nodiscard]] std::string format_double(double value);

/// Case-insensitive (ASCII) Levenshtein distance.
[[nodiscard]] std::size_t edit_distance(std::string_view a, std::string_view b);

/// The candidate closest to `word`, if it is close enough to be a plausible typo.
[[nodiscard]] std::optional<std::string_view> closest_match(std::string_view word,
                                                            std::span<const std::string_view> candidates);

}  // namespace blackbox::contracts::detail
