#pragma once

#include "blackbox/wire/frame.hpp"

#include <gtest/gtest.h>

#include <cstddef>
#include <random>
#include <string_view>
#include <vector>

namespace blackbox::wire::testing {

inline std::vector<std::byte> bytes_of(std::string_view text) {
    std::vector<std::byte> out;
    out.reserve(text.size());
    for (const char c : text) {
        out.push_back(static_cast<std::byte>(c));
    }
    return out;
}

inline std::vector<std::byte> random_bytes(std::mt19937_64& rng, std::size_t count) {
    std::uniform_int_distribution<int> byte(0, 255);
    std::vector<std::byte> out(count);
    for (std::byte& b : out) {
        b = static_cast<std::byte>(byte(rng));
    }
    return out;
}

inline FrameHeader request(std::uint32_t stream_id, std::uint64_t correlation_id, FrameFlags flags = {}) {
    FrameHeader header;
    header.stream_id = stream_id;
    header.correlation_id = correlation_id;
    header.flags = flags;
    return header;
}

/// Encodes a frame that must be valid.
inline std::vector<std::byte> frame_bytes(const FrameHeader& header, std::span<const std::byte> payload) {
    const EncodedFrame encoded = encode_frame(header, payload);
    EXPECT_TRUE(encoded.ok()) << to_string(encoded.error);
    const auto bytes = encoded.bytes.bytes();
    return std::vector<std::byte>(bytes.begin(), bytes.end());
}

/// A random header that satisfies every semantic rule.
inline FrameHeader random_valid_header(std::mt19937_64& rng) {
    FrameHeader header;
    header.correlation_id = rng();
    if (std::bernoulli_distribution(0.1)(rng)) {
        header.flags = FrameFlag::heartbeat;
        if (std::bernoulli_distribution(0.5)(rng)) {
            header.flags |= FrameFlag::response;
        }
        return header;
    }
    header.stream_id = std::uniform_int_distribution<std::uint32_t>(1, 0xFFFF'FFFFu)(rng);
    std::uint8_t bits = static_cast<std::uint8_t>(std::uniform_int_distribution<int>(0, 7)(rng));  // eos|response|error
    if ((bits & 0x04u) != 0) {
        bits = static_cast<std::uint8_t>(bits | 0x02u);  // error requires response
    }
    header.flags = FrameFlags::from_bits(bits);
    return header;
}

}  // namespace blackbox::wire::testing
