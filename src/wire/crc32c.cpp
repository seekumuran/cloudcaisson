#include "blackbox/wire/crc32c.hpp"

#include <array>
#include <cstring>

#if defined(__x86_64__) && (defined(__clang__) || defined(__GNUC__))
#define BLACKBOX_WIRE_SSE42_CRC 1
#include <nmmintrin.h>
#endif

namespace blackbox::wire {

namespace {

constexpr std::uint32_t kPolynomial = 0x82F6'3B78u;  // Castagnoli, bit-reflected

using Tables = std::array<std::array<std::uint32_t, 256>, 8>;

// tables[0] is the classic byte-at-a-time table; tables[k] advances a byte that is k
// positions further from the end, which lets the loop fold 8 bytes per iteration.
constexpr Tables make_tables() noexcept {
    Tables tables{};
    for (std::uint32_t i = 0; i < 256; ++i) {
        std::uint32_t crc = i;
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc & 1u) != 0 ? (crc >> 1u) ^ kPolynomial : crc >> 1u;
        }
        tables[0][i] = crc;
    }
    for (std::size_t i = 0; i < 256; ++i) {
        for (std::size_t k = 1; k < 8; ++k) {
            const std::uint32_t previous = tables[k - 1][i];
            tables[k][i] = (previous >> 8u) ^ tables[0][previous & 0xFFu];
        }
    }
    return tables;
}

constexpr Tables kTables = make_tables();

std::uint32_t load_le32(const std::byte* p) noexcept {
    return std::to_integer<std::uint32_t>(p[0]) | (std::to_integer<std::uint32_t>(p[1]) << 8u) |
           (std::to_integer<std::uint32_t>(p[2]) << 16u) | (std::to_integer<std::uint32_t>(p[3]) << 24u);
}

// `state` is the raw (pre-inverted) register.
std::uint32_t update_portable(std::uint32_t state, const std::byte* p, std::size_t n) noexcept {
    while (n >= 8) {
        const std::uint32_t low = state ^ load_le32(p);
        const std::uint32_t high = load_le32(p + 4);
        state = kTables[7][low & 0xFFu] ^ kTables[6][(low >> 8u) & 0xFFu] ^ kTables[5][(low >> 16u) & 0xFFu] ^
                kTables[4][low >> 24u] ^ kTables[3][high & 0xFFu] ^ kTables[2][(high >> 8u) & 0xFFu] ^
                kTables[1][(high >> 16u) & 0xFFu] ^ kTables[0][high >> 24u];
        p += 8;
        n -= 8;
    }
    while (n > 0) {
        state = (state >> 8u) ^ kTables[0][(state ^ std::to_integer<std::uint32_t>(*p)) & 0xFFu];
        ++p;
        --n;
    }
    return state;
}

#ifdef BLACKBOX_WIRE_SSE42_CRC

__attribute__((target("sse4.2"))) std::uint32_t update_sse42(std::uint32_t state, const std::byte* p,
                                                             std::size_t n) noexcept {
    std::uint64_t wide = state;
    while (n >= 8) {
        std::uint64_t word = 0;
        std::memcpy(&word, p, sizeof(word));  // x86-64 is little-endian, matching the reflected CRC
        wide = _mm_crc32_u64(wide, word);
        p += 8;
        n -= 8;
    }
    auto narrow = static_cast<std::uint32_t>(wide);
    while (n > 0) {
        narrow = _mm_crc32_u8(narrow, std::to_integer<std::uint8_t>(*p));
        ++p;
        --n;
    }
    return narrow;
}

bool detect_sse42() noexcept {
    __builtin_cpu_init();
    return __builtin_cpu_supports("sse4.2") != 0;
}

#endif

}  // namespace

bool crc32c_hardware_accelerated() noexcept {
#ifdef BLACKBOX_WIRE_SSE42_CRC
    static const bool available = detect_sse42();
    return available;
#else
    return false;
#endif
}

std::uint32_t crc32c_extend_portable(std::uint32_t crc, std::span<const std::byte> data) noexcept {
    return ~update_portable(~crc, data.data(), data.size());
}

std::uint32_t crc32c_extend(std::uint32_t crc, std::span<const std::byte> data) noexcept {
#ifdef BLACKBOX_WIRE_SSE42_CRC
    if (crc32c_hardware_accelerated()) {
        return ~update_sse42(~crc, data.data(), data.size());
    }
#endif
    return crc32c_extend_portable(crc, data);
}

std::uint32_t crc32c(std::span<const std::byte> data) noexcept {
    return crc32c_extend(0, data);
}

}  // namespace blackbox::wire
