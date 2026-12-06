#pragma once

// bb-runtime element types: the dtype vocabulary of the safetensors format.
//
// Every dtype has a fixed width in *bits*. Most are whole bytes; the OCP microscaling types F4
// (E2M1) and F6 (E2M3 / E3M2) are packed sub-byte formats, so a tensor of them is only valid when
// its element count times the bit width is a whole number of bytes (the safetensors rule).
//
// Names are the exact upper-case spellings used in safetensors headers ("F32", "BF16", ...).

#include <cstdint>
#include <optional>
#include <string_view>

namespace blackbox::runtime {

enum class DType : std::uint8_t {
    BOOL,
    F4,        ///< OCP MX FP4 E2M1, packed two per byte.
    F6_E2M3,   ///< OCP MX FP6 E2M3, packed four per three bytes.
    F6_E3M2,   ///< OCP MX FP6 E3M2, packed four per three bytes.
    U8,
    I8,
    F8_E5M2,
    F8_E4M3,
    F8_E8M0,   ///< OCP MX shared scale (exponent only).
    I16,
    U16,
    F16,
    BF16,
    I32,
    U32,
    F32,
    F64,
    I64,
    U64,
    C64,       ///< Complex: two little-endian F32 (real, imaginary).
};

inline constexpr std::size_t kDTypeCount = static_cast<std::size_t>(DType::C64) + 1;

/// Width of one element in bits (4, 6, 8, 16, 32 or 64).
[[nodiscard]] constexpr std::uint32_t dtype_bits(DType dtype) noexcept {
    switch (dtype) {
        case DType::F4: return 4;
        case DType::F6_E2M3:
        case DType::F6_E3M2: return 6;
        case DType::BOOL:
        case DType::U8:
        case DType::I8:
        case DType::F8_E5M2:
        case DType::F8_E4M3:
        case DType::F8_E8M0: return 8;
        case DType::I16:
        case DType::U16:
        case DType::F16:
        case DType::BF16: return 16;
        case DType::I32:
        case DType::U32:
        case DType::F32: return 32;
        case DType::F64:
        case DType::I64:
        case DType::U64:
        case DType::C64: return 64;
    }
    return 0;
}

/// Width of one element in bytes, or nullopt for the packed sub-byte types.
[[nodiscard]] constexpr std::optional<std::uint32_t> dtype_size(DType dtype) noexcept {
    const std::uint32_t bits = dtype_bits(dtype);
    if (bits % 8 != 0) {
        return std::nullopt;
    }
    return bits / 8;
}

/// The safetensors spelling, e.g. "BF16".
[[nodiscard]] std::string_view dtype_name(DType dtype) noexcept;

/// Parses a safetensors dtype spelling (case-sensitive, as the format requires).
[[nodiscard]] std::optional<DType> parse_dtype(std::string_view name) noexcept;

/// The dtype whose in-memory representation is exactly T on a little-endian host, used by the
/// typed tensor accessors. Only defined for the arithmetic types that map one-to-one.
template <typename T>
struct dtype_of;
template <> struct dtype_of<std::uint8_t>  { static constexpr DType value = DType::U8; };
template <> struct dtype_of<std::int8_t>   { static constexpr DType value = DType::I8; };
template <> struct dtype_of<std::int16_t>  { static constexpr DType value = DType::I16; };
template <> struct dtype_of<std::uint16_t> { static constexpr DType value = DType::U16; };
template <> struct dtype_of<std::int32_t>  { static constexpr DType value = DType::I32; };
template <> struct dtype_of<std::uint32_t> { static constexpr DType value = DType::U32; };
template <> struct dtype_of<float>         { static constexpr DType value = DType::F32; };
template <> struct dtype_of<double>        { static constexpr DType value = DType::F64; };
template <> struct dtype_of<std::int64_t>  { static constexpr DType value = DType::I64; };
template <> struct dtype_of<std::uint64_t> { static constexpr DType value = DType::U64; };
template <> struct dtype_of<bool>          { static constexpr DType value = DType::BOOL; };

template <typename T>
inline constexpr DType dtype_of_v = dtype_of<T>::value;

}  // namespace blackbox::runtime
