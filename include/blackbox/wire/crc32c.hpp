#pragma once

// CRC-32C (Castagnoli, reflected polynomial 0x82F63B78), as used by iSCSI, SCTP and ext4.
// Uses the SSE4.2 crc32 instruction when the CPU supports it, otherwise a portable
// slicing-by-8 table implementation. Both produce identical results.

#include <cstddef>
#include <cstdint>
#include <span>

namespace blackbox::wire {

/// CRC-32C of `data`. crc32c("123456789") == 0xE3069283.
[[nodiscard]] std::uint32_t crc32c(std::span<const std::byte> data) noexcept;

/// Continues a checksum: crc32c_extend(crc32c(a), b) == crc32c(a ++ b).
[[nodiscard]] std::uint32_t crc32c_extend(std::uint32_t crc, std::span<const std::byte> data) noexcept;

/// The portable implementation, with crc32c_extend semantics (exposed for testing and benchmarks).
[[nodiscard]] std::uint32_t crc32c_extend_portable(std::uint32_t crc, std::span<const std::byte> data) noexcept;

/// True when crc32c() uses the hardware instruction on this machine.
[[nodiscard]] bool crc32c_hardware_accelerated() noexcept;

}  // namespace blackbox::wire
