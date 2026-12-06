#pragma once

// Internal: CRC-32C and little-endian codecs for the page-file metadata layouts.
//
// bb-storage may depend only on `core` (docs/ARCHITECTURE.md), so it cannot reuse bb-wire's
// hardware CRC. Metadata pages are checksummed only on open and sync, so a table-driven
// implementation is fast enough. Same polynomial and result as blackbox::wire::crc32c.

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace blackbox::storage::detail {

inline constexpr std::array<std::uint32_t, 256> kCrc32cTable = [] {
    std::array<std::uint32_t, 256> table{};
    for (std::uint32_t i = 0; i < 256; ++i) {
        std::uint32_t crc = i;
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc & 1u) != 0 ? (crc >> 1) ^ 0x82F6'3B78u : crc >> 1;
        }
        table[i] = crc;
    }
    return table;
}();

/// Continues a checksum: crc32c_extend(crc32c(a), b) == crc32c(a ++ b).
[[nodiscard]] inline std::uint32_t crc32c_extend(std::uint32_t crc, std::span<const std::byte> data) noexcept {
    crc = ~crc;
    for (const std::byte b : data) {
        crc = kCrc32cTable[(crc ^ static_cast<std::uint32_t>(b)) & 0xFFu] ^ (crc >> 8);
    }
    return ~crc;
}

[[nodiscard]] inline std::uint32_t crc32c(std::span<const std::byte> data) noexcept { return crc32c_extend(0, data); }

inline void store_le16(std::span<std::byte> out, std::uint16_t value) noexcept {
    out[0] = static_cast<std::byte>(value & 0xFFu);
    out[1] = static_cast<std::byte>(value >> 8);
}

[[nodiscard]] inline std::uint16_t load_le16(std::span<const std::byte> in) noexcept {
    return static_cast<std::uint16_t>(static_cast<unsigned>(in[0]) | (static_cast<unsigned>(in[1]) << 8));
}

inline void store_le32(std::span<std::byte> out, std::uint32_t value) noexcept {
    for (std::size_t i = 0; i < 4; ++i) {
        out[i] = static_cast<std::byte>((value >> (8 * i)) & 0xFFu);
    }
}

inline void store_le64(std::span<std::byte> out, std::uint64_t value) noexcept {
    for (std::size_t i = 0; i < 8; ++i) {
        out[i] = static_cast<std::byte>((value >> (8 * i)) & 0xFFu);
    }
}

[[nodiscard]] inline std::uint32_t load_le32(std::span<const std::byte> in) noexcept {
    std::uint32_t value = 0;
    for (std::size_t i = 0; i < 4; ++i) {
        value |= static_cast<std::uint32_t>(in[i]) << (8 * i);
    }
    return value;
}

[[nodiscard]] inline std::uint64_t load_le64(std::span<const std::byte> in) noexcept {
    std::uint64_t value = 0;
    for (std::size_t i = 0; i < 8; ++i) {
        value |= static_cast<std::uint64_t>(in[i]) << (8 * i);
    }
    return value;
}

}  // namespace blackbox::storage::detail
