#pragma once

// Internal: Parquet value and level encodings, and the page CRC.
//
// RLE / bit-packing hybrid (Encodings.md, "RLE"), used for definition levels and dictionary
// indices. The stream is a sequence of runs, each starting with a ULEB128 header:
//   * header & 1 == 0: RLE run of (header >> 1) copies of one value, stored little-endian in
//     ceil(bit_width / 8) bytes;
//   * header & 1 == 1: bit-packed run of (header >> 1) groups of 8 values, each value
//     bit_width bits, packed LSB-first. Only the stream's final group may be padded.
// The encoder emits an RLE run for every repetition of 8 or more and bit-packs the rest.
//
// The page CRC is the standard CRC-32 (IEEE 802.3, reflected 0xEDB88320), not CRC-32C.

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace blackbox::storage::parquet::detail {

/// Bits needed for values 0..max_value (at least 1).
[[nodiscard]] int bit_width_for(std::uint32_t max_value) noexcept;

void encode_rle_hybrid(std::span<const std::uint32_t> values, int bit_width, std::vector<std::byte>& out);

/// Decodes exactly `count` values. Returns false on truncated or malformed input; `consumed`
/// receives the bytes used.
bool decode_rle_hybrid(std::span<const std::byte> in, int bit_width, std::size_t count, std::vector<std::uint32_t>& out,
                       std::size_t& consumed);

[[nodiscard]] std::uint32_t crc32(std::span<const std::byte> data) noexcept;

void put_le32(std::vector<std::byte>& out, std::uint32_t value);
void put_le64(std::vector<std::byte>& out, std::uint64_t value);
[[nodiscard]] std::uint32_t get_le32(std::span<const std::byte> in) noexcept;
[[nodiscard]] std::uint64_t get_le64(std::span<const std::byte> in) noexcept;

}  // namespace blackbox::storage::parquet::detail
