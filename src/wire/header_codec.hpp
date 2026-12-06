#pragma once

// Internal header parsing/validation shared by the contiguous and streaming decoders.

#include "blackbox/wire/frame.hpp"

#include <cstddef>
#include <cstdint>
#include <span>

namespace blackbox::wire::detail {

inline std::uint32_t load_be32(const std::byte* p) noexcept {
    return (std::to_integer<std::uint32_t>(p[0]) << 24u) | (std::to_integer<std::uint32_t>(p[1]) << 16u) |
           (std::to_integer<std::uint32_t>(p[2]) << 8u) | std::to_integer<std::uint32_t>(p[3]);
}

inline std::uint64_t load_be64(const std::byte* p) noexcept {
    return (std::uint64_t{load_be32(p)} << 32u) | load_be32(p + 4);
}

inline void store_be32(std::byte* p, std::uint32_t value) noexcept {
    p[0] = static_cast<std::byte>(value >> 24u);
    p[1] = static_cast<std::byte>(value >> 16u);
    p[2] = static_cast<std::byte>(value >> 8u);
    p[3] = static_cast<std::byte>(value);
}

inline void store_be64(std::byte* p, std::uint64_t value) noexcept {
    store_be32(p, static_cast<std::uint32_t>(value >> 32u));
    store_be32(p + 4, static_cast<std::uint32_t>(value));
}

struct HeaderCheck {
    WireError error{WireError::none};
    std::size_t offset{0};

    [[nodiscard]] bool ok() const noexcept { return error == WireError::none; }
};

struct ParsedHeader {
    FrameHeader header;
    HeaderCheck check;
};

/// Validates whatever prefix of the header is available (magic, version, flags), so
/// garbage is rejected without waiting for a full header.
[[nodiscard]] HeaderCheck check_prefix(std::span<const std::byte> available) noexcept;

/// Parses and validates a complete header (everything except the checksum).
[[nodiscard]] ParsedHeader parse_header(std::span<const std::byte, kHeaderSize> bytes,
                                        const DecoderLimits& limits) noexcept;

/// Semantic header rules; returns the offset of the offending field.
[[nodiscard]] HeaderCheck check_semantics(const FrameHeader& header) noexcept;

/// CRC-32C over the first 20 header bytes followed by the payload.
[[nodiscard]] std::uint32_t frame_checksum(std::span<const std::byte> header_bytes,
                                           std::span<const std::byte> payload) noexcept;

[[nodiscard]] std::uint32_t effective_limit(const DecoderLimits& limits) noexcept;

}  // namespace blackbox::wire::detail
