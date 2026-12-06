// Deterministic fuzzing of both decoders. Every accepted frame must be canonical (it
// re-encodes to exactly the bytes it was decoded from); nothing may crash or trip ASan/UBSan.

#include "blackbox/wire/frame_decoder.hpp"

#include "wire_test_support.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <random>

namespace {

using namespace blackbox::wire;
using namespace blackbox::wire::testing;

std::vector<std::byte> valid_stream(std::mt19937_64& rng, std::size_t frames) {
    std::vector<std::byte> stream;
    for (std::size_t i = 0; i < frames; ++i) {
        const FrameHeader header = random_valid_header(rng);
        const std::size_t length =
            header.flags.has(FrameFlag::heartbeat) ? 0 : std::uniform_int_distribution<std::size_t>(0, 64)(rng);
        const auto frame = frame_bytes(header, random_bytes(rng, length));
        stream.insert(stream.end(), frame.begin(), frame.end());
    }
    return stream;
}

void mutate(std::vector<std::byte>& data, std::mt19937_64& rng) {
    if (data.empty()) {
        return;
    }
    std::uniform_int_distribution<std::size_t> position(0, data.size() - 1);
    switch (std::uniform_int_distribution<int>(0, 3)(rng)) {
        case 0:
            data[position(rng)] ^= static_cast<std::byte>(1u << std::uniform_int_distribution<unsigned>(0, 7)(rng));
            break;
        case 1:
            data[position(rng)] = static_cast<std::byte>(std::uniform_int_distribution<int>(0, 255)(rng));
            break;
        case 2:
            data.erase(data.begin() + static_cast<std::ptrdiff_t>(position(rng)));
            break;
        default:
            data.insert(data.begin() + static_cast<std::ptrdiff_t>(position(rng)),
                        static_cast<std::byte>(std::uniform_int_distribution<int>(0, 255)(rng)));
            break;
    }
}

void expect_canonical(const FrameHeader& header, std::span<const std::byte> payload, std::span<const std::byte> bytes) {
    const EncodedFrame reencoded = encode_frame(header, payload);
    ASSERT_TRUE(reencoded.ok()) << "decoder accepted a header the encoder rejects: " << to_string(reencoded.error);
    ASSERT_TRUE(std::ranges::equal(reencoded.bytes.bytes(), bytes));
}

TEST(WireFuzz, MutatedStreamsThroughTheCursor) {
    std::mt19937_64 rng(0xF00D);
    for (int iteration = 0; iteration < 3000; ++iteration) {
        std::vector<std::byte> data = valid_stream(rng, 4);
        const int mutations = std::uniform_int_distribution<int>(1, 3)(rng);
        for (int m = 0; m < mutations; ++m) {
            mutate(data, rng);
        }
        FrameCursor cursor(data, DecoderLimits{4096});
        for (int guard = 0; guard < 16; ++guard) {
            const DecodeResult result = cursor.next();
            if (result.status != DecodeStatus::frame) {
                if (result.status == DecodeStatus::error) {
                    ASSERT_LT(result.error_offset, data.size());
                }
                break;
            }
            expect_canonical(result.frame.header, result.frame.payload, result.frame.bytes);
            if (::testing::Test::HasFatalFailure()) {
                return;
            }
        }
    }
}

TEST(WireFuzz, MutatedStreamsThroughTheStreamingDecoder) {
    std::mt19937_64 rng(0xBEEF);
    for (int iteration = 0; iteration < 2000; ++iteration) {
        std::vector<std::byte> data = valid_stream(rng, 4);
        mutate(data, rng);
        FrameDecoder decoder(DecoderLimits{4096});
        std::size_t offset = 0;
        bool done = false;
        while (offset < data.size() && !done) {
            const std::size_t take = std::min(data.size() - offset, std::uniform_int_distribution<std::size_t>(1, 40)(rng));
            decoder.feed(BufferSlice::copy_of(std::span(data).subspan(offset, take)));
            offset += take;
            while (true) {
                const StreamDecodeResult result = decoder.next();
                if (result.status == DecodeStatus::frame) {
                    ASSERT_LE(result.frame.payload.size(), 4096u);
                    continue;
                }
                if (result.status == DecodeStatus::error) {
                    ASSERT_LT(result.error_offset, data.size() + kHeaderSize);
                    done = true;
                }
                break;
            }
        }
    }
}

TEST(WireFuzz, RandomNoiseIsRejectedQuickly) {
    std::mt19937_64 rng(0xAB);
    for (int iteration = 0; iteration < 2000; ++iteration) {
        const auto noise = random_bytes(rng, std::uniform_int_distribution<std::size_t>(1, 256)(rng));
        const DecodeResult result = decode_frame(noise);
        if (noise[0] != kMagic[0]) {
            ASSERT_EQ(result.error, WireError::bad_magic);
        }
        ASSERT_NE(result.status, DecodeStatus::frame);
    }
}

}  // namespace
