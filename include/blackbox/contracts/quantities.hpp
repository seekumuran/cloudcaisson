#pragma once

#include "blackbox/contracts/parsed.hpp"

#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>

namespace blackbox::contracts {

/// Parses a byte quantity: "<number>[.<fraction>][unit]".
/// Units: B, KB, MB, GB, TB, PB (powers of 1000) and KiB, MiB, GiB, TiB, PiB (powers of 1024).
/// A bare number means bytes. Fractions are allowed only when the result is a whole
/// number of bytes ("1.5GiB" is valid, "1.5B" is not). Overflow is an error.
[[nodiscard]] Parsed<std::uint64_t> parse_byte_size(std::string_view text);

/// Parses a duration: one or more "<integer><unit>" terms with units d, h, m, s, ms,
/// each used at most once and in descending order ("1h30m", "250ms", "2m5s").
[[nodiscard]] Parsed<std::chrono::milliseconds> parse_duration(std::string_view text);

/// Parses a CPU quantity into millicores: "500m", "2", or "0.25" (at most 3 decimal places).
[[nodiscard]] Parsed<std::uint32_t> parse_millicores(std::string_view text);

/// Formats a byte count with the largest binary unit that represents it exactly
/// ("16GiB", "1536GiB", "1000B", "0B"). The result round-trips through parse_byte_size.
[[nodiscard]] std::string format_byte_size(std::uint64_t bytes);

/// Formats a duration in the canonical form accepted by parse_duration ("1h30m", "0s").
[[nodiscard]] std::string format_duration(std::chrono::milliseconds value);

}  // namespace blackbox::contracts
