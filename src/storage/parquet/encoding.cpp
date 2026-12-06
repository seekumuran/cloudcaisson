#include "encoding.hpp"

#include <algorithm>
#include <array>

namespace blackbox::storage::parquet::detail {

namespace {

constexpr std::size_t kMinRleRun = 8;

void put_uleb(std::vector<std::byte>& out, std::uint64_t value) {
    while (value >= 0x80u) {
        out.push_back(static_cast<std::byte>((value & 0x7Fu) | 0x80u));
        value >>= 7;
    }
    out.push_back(static_cast<std::byte>(value));
}

bool get_uleb(std::span<const std::byte> in, std::size_t& pos, std::uint64_t& value) {
    value = 0;
    for (int shift = 0; shift < 64; shift += 7) {
        if (pos >= in.size()) {
            return false;
        }
        const auto b = static_cast<std::uint8_t>(in[pos++]);
        value |= static_cast<std::uint64_t>(b & 0x7Fu) << shift;
        if ((b & 0x80u) == 0) {
            return true;
        }
    }
    return false;
}

std::size_t run_length(std::span<const std::uint32_t> values, std::size_t at) noexcept {
    std::size_t end = at + 1;
    while (end < values.size() && values[end] == values[at]) {
        ++end;
    }
    return end - at;
}

std::size_t value_bytes(int bit_width) noexcept { return static_cast<std::size_t>((bit_width + 7) / 8); }

constexpr std::array<std::uint32_t, 256> kCrc32Table = [] {
    std::array<std::uint32_t, 256> table{};
    for (std::uint32_t i = 0; i < 256; ++i) {
        std::uint32_t crc = i;
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc & 1u) != 0 ? (crc >> 1) ^ 0xEDB8'8320u : crc >> 1;
        }
        table[i] = crc;
    }
    return table;
}();

}  // namespace

int bit_width_for(std::uint32_t max_value) noexcept {
    int width = 1;
    while (width < 32 && (max_value >> width) != 0) {
        ++width;
    }
    return width;
}

void encode_rle_hybrid(std::span<const std::uint32_t> values, int bit_width, std::vector<std::byte>& out) {
    const std::size_t n = values.size();
    const std::size_t width_bytes = value_bytes(bit_width);
    std::size_t i = 0;
    while (i < n) {
        const std::size_t run = run_length(values, i);
        if (run >= kMinRleRun) {
            put_uleb(out, std::uint64_t{run} << 1);
            for (std::size_t b = 0; b < width_bytes; ++b) {
                out.push_back(static_cast<std::byte>((values[i] >> (8 * b)) & 0xFFu));
            }
            i += run;
            continue;
        }
        // Literal run: whole groups of 8 until a long repetition starts (or the input ends).
        const std::size_t start = i;
        do {
            i = std::min(i + 8, n);
        } while (i < n && run_length(values, i) < kMinRleRun);
        const std::size_t groups = (i - start + 7) / 8;
        put_uleb(out, (std::uint64_t{groups} << 1) | 1u);
        std::uint64_t buffer = 0;
        int bits = 0;
        for (std::size_t k = 0; k < groups * 8; ++k) {
            const std::uint64_t value = start + k < i ? values[start + k] : 0;  // pad the last group
            buffer |= value << bits;
            bits += bit_width;
            while (bits >= 8) {
                out.push_back(static_cast<std::byte>(buffer & 0xFFu));
                buffer >>= 8;
                bits -= 8;
            }
        }
        // groups * 8 * bit_width is a multiple of 8 bits, so nothing is left in the buffer.
    }
}

bool decode_rle_hybrid(std::span<const std::byte> in, int bit_width, std::size_t count, std::vector<std::uint32_t>& out,
                       std::size_t& consumed) {
    consumed = 0;
    if (bit_width < 1 || bit_width > 32) {
        return false;
    }
    const std::uint64_t limit = bit_width == 32 ? 0xFFFF'FFFFu : (std::uint64_t{1} << bit_width) - 1;
    const std::size_t width_bytes = value_bytes(bit_width);
    const std::size_t target = out.size() + count;
    std::size_t pos = 0;
    while (out.size() < target) {
        std::uint64_t header = 0;
        if (!get_uleb(in, pos, header)) {
            return false;
        }
        if ((header & 1u) != 0) {
            const std::uint64_t groups = header >> 1;
            const std::uint64_t bytes = groups * static_cast<std::uint64_t>(bit_width);
            if (groups == 0 || groups > in.size() || bytes > in.size() - pos) {
                return false;
            }
            std::uint64_t buffer = 0;
            int bits = 0;
            std::size_t at = pos;
            for (std::uint64_t k = 0; k < groups * 8; ++k) {
                while (bits < bit_width) {
                    buffer |= static_cast<std::uint64_t>(static_cast<std::uint8_t>(in[at++])) << bits;
                    bits += 8;
                }
                const auto value = static_cast<std::uint32_t>(buffer & limit);
                buffer >>= bit_width;
                bits -= bit_width;
                if (out.size() < target) {
                    out.push_back(value);
                }
            }
            pos += static_cast<std::size_t>(bytes);
        } else {
            const std::uint64_t run = header >> 1;
            if (run == 0 || width_bytes > in.size() - pos) {
                return false;
            }
            std::uint64_t value = 0;
            for (std::size_t b = 0; b < width_bytes; ++b) {
                value |= static_cast<std::uint64_t>(static_cast<std::uint8_t>(in[pos + b])) << (8 * b);
            }
            pos += width_bytes;
            if (value > limit || run > target - out.size()) {
                return false;  // over-long runs would mean the level/index counts disagree
            }
            out.insert(out.end(), static_cast<std::size_t>(run), static_cast<std::uint32_t>(value));
        }
    }
    consumed = pos;
    return true;
}

std::uint32_t crc32(std::span<const std::byte> data) noexcept {
    std::uint32_t crc = 0xFFFF'FFFFu;
    for (const std::byte b : data) {
        crc = kCrc32Table[(crc ^ static_cast<std::uint32_t>(b)) & 0xFFu] ^ (crc >> 8);
    }
    return ~crc;
}

void put_le32(std::vector<std::byte>& out, std::uint32_t value) {
    for (int i = 0; i < 4; ++i) {
        out.push_back(static_cast<std::byte>((value >> (8 * i)) & 0xFFu));
    }
}

void put_le64(std::vector<std::byte>& out, std::uint64_t value) {
    for (int i = 0; i < 8; ++i) {
        out.push_back(static_cast<std::byte>((value >> (8 * i)) & 0xFFu));
    }
}

std::uint32_t get_le32(std::span<const std::byte> in) noexcept {
    std::uint32_t value = 0;
    for (int i = 0; i < 4; ++i) {
        value |= static_cast<std::uint32_t>(static_cast<std::uint8_t>(in[static_cast<std::size_t>(i)])) << (8 * i);
    }
    return value;
}

std::uint64_t get_le64(std::span<const std::byte> in) noexcept {
    std::uint64_t value = 0;
    for (int i = 0; i < 8; ++i) {
        value |= static_cast<std::uint64_t>(static_cast<std::uint8_t>(in[static_cast<std::size_t>(i)])) << (8 * i);
    }
    return value;
}

}  // namespace blackbox::storage::parquet::detail
