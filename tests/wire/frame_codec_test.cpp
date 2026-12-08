#include "blackbox/wire/crc32c.hpp"
#include "blackbox/wire/frame.hpp"
#include "blackbox/wire/frame_decoder.hpp"

#include "wire_test_support.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstring>
#include <random>
#include <set>

namespace {

using namespace blackbox::wire;
using namespace blackbox::wire::testing;

std::vector<std::byte> hex(std::initializer_list<int> values) {
    std::vector<std::byte> out;
    for (const int v : values) {
        out.push_back(static_cast<std::byte>(v));
    }
    return out;
}

DecodeResult expect_error(std::span<const std::byte> buffer, WireError error, std::size_t offset,
                          const DecoderLimits& limits = {}) {
    const DecodeResult result = decode_frame(buffer, limits);
    EXPECT_EQ(result.status, DecodeStatus::error);
    EXPECT_EQ(result.error, error) << to_string(result.error);
    EXPECT_EQ(result.error_offset, offset);
    return result;
}

// Overwrites header bytes in an encoded frame without fixing the checksum, so the
// decoder's semantic checks (which precede the checksum) are what reject it.
std::vector<std::byte> patched(std::vector<std::byte> frame, std::size_t offset, std::initializer_list<int> values) {
    for (const int v : values) {
        frame[offset++] = static_cast<std::byte>(v);
    }
    return frame;
}

// ------------------------------------------------------------------------------ layout

TEST(FrameLayout, GoldenBytes) {
    FrameHeader header = request(0x0102'0304u, 0x0A0B'0C0D'0E0F'1011ull, FrameFlag::response | FrameFlag::end_of_stream);
    const std::vector<std::byte> payload = bytes_of("hi");
    const std::vector<std::byte> frame = frame_bytes(header, payload);
    ASSERT_EQ(frame.size(), 26u);

    const std::vector<std::byte> expected_prefix = hex({
        0x42, 0x58,                                      // magic "BX"
        0x01,                                            // version
        0x03,                                            // flags: end_of_stream | response
        0x01, 0x02, 0x03, 0x04,                          // stream id
        0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F, 0x10, 0x11,  // correlation id
        0x00, 0x00, 0x00, 0x02,                          // payload length
    });
    EXPECT_TRUE(std::equal(expected_prefix.begin(), expected_prefix.end(), frame.begin()));

    const std::uint32_t crc = crc32c_extend(crc32c(std::span(frame).first(20)), payload);
    EXPECT_EQ(frame[20], static_cast<std::byte>(crc >> 24u));
    EXPECT_EQ(frame[21], static_cast<std::byte>(crc >> 16u));
    EXPECT_EQ(frame[22], static_cast<std::byte>(crc >> 8u));
    EXPECT_EQ(frame[23], static_cast<std::byte>(crc));
    EXPECT_EQ(frame[24], std::byte{'h'});
    EXPECT_EQ(frame[25], std::byte{'i'});
}

TEST(FrameLayout, OffsetsMatchTheDocumentedLayout) {
    static_assert(kHeaderSize == 24);
    static_assert(layout::kChecksum + 4 == kHeaderSize);
    static_assert(encoded_size(100) == 124);
    EXPECT_EQ(layout::kPayloadLength, 16u);
}

// ------------------------------------------------------------------------------ round trips

TEST(FrameCodec, RoundTripsRandomFrames) {
    std::mt19937_64 rng(42);
    for (int trial = 0; trial < 500; ++trial) {
        const FrameHeader header = random_valid_header(rng);
        const bool heartbeat = header.flags.has(FrameFlag::heartbeat);
        const std::size_t length = heartbeat ? 0 : std::uniform_int_distribution<std::size_t>(0, 300)(rng);
        const std::vector<std::byte> payload = random_bytes(rng, length);
        const std::vector<std::byte> frame = frame_bytes(header, payload);

        const DecodeResult result = decode_frame(frame);
        ASSERT_EQ(result.status, DecodeStatus::frame) << to_string(result.error);
        EXPECT_EQ(result.frame.header.version, header.version);
        EXPECT_EQ(result.frame.header.flags, header.flags);
        EXPECT_EQ(result.frame.header.stream_id, header.stream_id);
        EXPECT_EQ(result.frame.header.correlation_id, header.correlation_id);
        EXPECT_EQ(result.frame.header.payload_length, length);
        EXPECT_TRUE(std::ranges::equal(result.frame.payload, payload));
        EXPECT_EQ(result.frame.bytes.size(), frame.size());
    }
}

TEST(FrameCodec, DecodingIsZeroCopy) {
    const std::vector<std::byte> frame = frame_bytes(request(9, 1), bytes_of("payload bytes"));
    const DecodeResult result = decode_frame(frame);
    ASSERT_EQ(result.status, DecodeStatus::frame);
    EXPECT_EQ(result.frame.bytes.data(), frame.data());
    EXPECT_EQ(result.frame.payload.data(), frame.data() + kHeaderSize);
}

TEST(FrameCodec, TrailingBytesAreLeftForTheNextFrame) {
    std::vector<std::byte> buffer = frame_bytes(request(1, 1), bytes_of("a"));
    buffer.push_back(std::byte{0x42});
    const DecodeResult result = decode_frame(buffer);
    ASSERT_EQ(result.status, DecodeStatus::frame);
    EXPECT_EQ(result.frame.bytes.size(), buffer.size() - 1);
}

TEST(FrameCodec, HeartbeatPingAndPong) {
    FrameHeader ping;
    ping.flags = FrameFlag::heartbeat;
    ping.correlation_id = 77;
    FrameHeader pong = ping;
    pong.flags |= FrameFlag::response;
    for (const FrameHeader& header : {ping, pong}) {
        const DecodeResult result = decode_frame(frame_bytes(header, {}));
        ASSERT_EQ(result.status, DecodeStatus::frame);
        EXPECT_TRUE(result.frame.payload.empty());
        EXPECT_EQ(result.frame.header.correlation_id, 77u);
    }
}

// ------------------------------------------------------------------------------ encoding

TEST(FrameEncoding, ScatterGatherHeaderMatchesContiguousFrame) {
    const std::vector<std::byte> payload = bytes_of("scatter/gather payload");
    const FrameHeader header = request(5, 6, FrameFlag::end_of_stream);
    const EncodedHeader encoded = encode_header(header, payload);
    ASSERT_TRUE(encoded.ok());
    std::vector<std::byte> joined(encoded.bytes.begin(), encoded.bytes.end());
    joined.insert(joined.end(), payload.begin(), payload.end());
    EXPECT_EQ(joined, frame_bytes(header, payload));
}

TEST(FrameEncoding, EncodeIntoCallerBuffer) {
    const std::vector<std::byte> payload = bytes_of("into");
    std::vector<std::byte> out(encoded_size(payload.size()) + 10, std::byte{0xEE});
    const EncodeResult result = encode_frame_into(request(1, 2), payload, out);
    ASSERT_TRUE(result.ok());
    EXPECT_EQ(result.size, 28u);
    EXPECT_EQ(out[28], std::byte{0xEE});  // nothing written past the frame
    EXPECT_EQ(decode_frame(out).status, DecodeStatus::frame);

    std::vector<std::byte> small(27);
    const EncodeResult too_small = encode_frame_into(request(1, 2), payload, small);
    EXPECT_EQ(too_small.error, WireError::buffer_too_small);
    EXPECT_EQ(too_small.size, 0u);
}

TEST(FrameEncoding, InPlaceAndOverlappingPayloads) {
    const std::vector<std::byte> payload = bytes_of("in-place payload");
    const std::vector<std::byte> expected = frame_bytes(request(3, 4), payload);

    // Payload already written after a reserved header: framed without moving it.
    std::vector<std::byte> in_place(encoded_size(payload.size()));
    std::copy(payload.begin(), payload.end(), in_place.begin() + kHeaderSize);
    const auto in_place_payload = std::span<const std::byte>(in_place).subspan(kHeaderSize);
    ASSERT_TRUE(encode_frame_into(request(3, 4), in_place_payload, in_place).ok());
    EXPECT_EQ(in_place, expected);

    // Payload at the start of the output buffer: moved, not clobbered.
    std::vector<std::byte> overlapping(encoded_size(payload.size()));
    std::copy(payload.begin(), payload.end(), overlapping.begin());
    const auto overlapping_payload = std::span<const std::byte>(overlapping).first(payload.size());
    ASSERT_TRUE(encode_frame_into(request(3, 4), overlapping_payload, overlapping).ok());
    EXPECT_EQ(overlapping, expected);
}

TEST(FrameEncoding, RejectsInvalidHeaders) {
    const std::vector<std::byte> payload = bytes_of("x");
    auto encode_error = [&](FrameHeader header, std::span<const std::byte> body) {
        const WireError framed = encode_frame(header, body).error;
        EXPECT_EQ(encode_header(header, body).error, framed);
        return framed;
    };
    FrameHeader header = request(1, 1);
    header.version = 2;
    EXPECT_EQ(encode_error(header, payload), WireError::unsupported_version);
    EXPECT_EQ(encode_error(request(1, 1, FrameFlags::from_bits(0x80)), payload), WireError::reserved_flags);
    EXPECT_EQ(encode_error(request(1, 1, FrameFlag::error), payload), WireError::invalid_flags);
    EXPECT_EQ(encode_error(request(0, 1), payload), WireError::invalid_stream_id);
    EXPECT_EQ(encode_error(request(1, 1, FrameFlag::heartbeat), {}), WireError::invalid_heartbeat);
    EXPECT_EQ(encode_error(request(0, 1, FrameFlag::heartbeat), payload), WireError::invalid_heartbeat);
    EXPECT_EQ(encode_error(request(0, 1, FrameFlag::heartbeat | FrameFlag::end_of_stream), {}), WireError::invalid_flags);
    EXPECT_EQ(encode_error(request(1, 1, FrameFlag::error | FrameFlag::response), payload), WireError::none);
    EXPECT_EQ(validate_header(request(0, 1)), WireError::invalid_stream_id);
}

TEST(FrameEncoding, GoawayFramesStandAloneOnStreamZero) {
    const std::vector<std::byte> reason = bytes_of("draining");
    EXPECT_EQ(encode_frame(request(0, 7, FrameFlag::goaway), reason).error, WireError::none);
    EXPECT_EQ(encode_frame(request(0, 0, FrameFlag::goaway), {}).error, WireError::none);  // nothing processed
    EXPECT_EQ(encode_frame(request(0, kMaxGoawayStreamId, FrameFlag::goaway), {}).error, WireError::none);
    EXPECT_EQ(encode_frame(request(3, 7, FrameFlag::goaway), {}).error, WireError::invalid_goaway);
    EXPECT_EQ(encode_frame(request(0, kMaxGoawayStreamId + 1, FrameFlag::goaway), {}).error,
              WireError::invalid_goaway);
    EXPECT_EQ(encode_frame(request(0, 7, FrameFlag::goaway | FrameFlag::response), {}).error,
              WireError::invalid_flags);
    const std::vector<std::byte> too_long(kMaxGoawayReasonBytes + 1, std::byte{'x'});
    EXPECT_EQ(encode_frame(request(0, 7, FrameFlag::goaway), too_long).error, WireError::invalid_goaway);

    // And the decoder agrees.
    const std::vector<std::byte> frame = frame_bytes(request(0, 7, FrameFlag::goaway), reason);
    FrameDecoder decoder;
    decoder.feed(BufferSlice::copy_of(frame));
    const StreamDecodeResult result = decoder.next();
    ASSERT_EQ(result.status, DecodeStatus::frame) << to_string(result.error);
    EXPECT_TRUE(result.frame.header.flags.has(FrameFlag::goaway));
    EXPECT_EQ(result.frame.header.correlation_id, 7u);
}

// ------------------------------------------------------------------------------ malformed frames

TEST(FrameDecoding, ReportsExactBytesNeededForEveryPrefix) {
    const std::vector<std::byte> frame = frame_bytes(request(1, 1), bytes_of("0123456789"));
    for (std::size_t length = 0; length < frame.size(); ++length) {
        const DecodeResult result = decode_frame(std::span(frame).first(length));
        ASSERT_EQ(result.status, DecodeStatus::need_more) << length;
        const std::size_t expected = length < kHeaderSize ? kHeaderSize - length : frame.size() - length;
        EXPECT_EQ(result.bytes_needed, expected) << length;
    }
}

TEST(FrameDecoding, RejectsGarbageBeforeTheHeaderIsComplete) {
    expect_error(hex({0x00}), WireError::bad_magic, 0);
    expect_error(hex({0x42, 0x00}), WireError::bad_magic, 0);
    expect_error(hex({'G', 'E', 'T', ' '}), WireError::bad_magic, 0);  // e.g. an HTTP client
    expect_error(hex({0x42, 0x58, 0x02}), WireError::unsupported_version, 2);
    expect_error(hex({0x42, 0x58, 0x01, 0x80}), WireError::reserved_flags, 3);
    EXPECT_EQ(decode_frame(hex({0x42, 0x58, 0x01, 0x03})).status, DecodeStatus::need_more);
}

TEST(FrameDecoding, RejectsSemanticViolationsInCompleteHeaders) {
    const std::vector<std::byte> frame = frame_bytes(request(7, 1), bytes_of("abc"));
    expect_error(patched(frame, 4, {0, 0, 0, 0}), WireError::invalid_stream_id, 4);
    expect_error(patched(frame, 3, {0x04}), WireError::invalid_flags, 3);
    expect_error(patched(frame, 3, {0x08}), WireError::invalid_heartbeat, 4);  // heartbeat on stream 7
    expect_error(patched(frame, 3, {0x09}), WireError::invalid_flags, 3);
    const auto heartbeat_with_payload = patched(patched(frame, 3, {0x08}), 4, {0, 0, 0, 0});
    expect_error(heartbeat_with_payload, WireError::invalid_heartbeat, 16);
}

TEST(FrameDecoding, RejectsOversizedPayloadBeforeItArrives) {
    const std::vector<std::byte> frame = frame_bytes(request(1, 1), std::vector<std::byte>(17));
    const auto header_only = std::span(frame).first(kHeaderSize);
    expect_error(header_only, WireError::payload_too_large, 16, DecoderLimits{16});
    EXPECT_EQ(decode_frame(frame, DecoderLimits{17}).status, DecodeStatus::frame);

    // A hostile 4 GiB length is rejected even with the limit set to the maximum.
    const auto hostile = patched(std::vector<std::byte>(frame.begin(), frame.begin() + 24), 16, {0xFF, 0xFF, 0xFF, 0xFF});
    expect_error(hostile, WireError::payload_too_large, 16, DecoderLimits{0xFFFF'FFFFu});
    expect_error(patched(std::vector<std::byte>(hostile), 16, {0x01, 0x00, 0x00, 0x01}), WireError::payload_too_large, 16);
}

TEST(FrameDecoding, ChecksumCoversHeaderAndPayload) {
    const std::vector<std::byte> frame = frame_bytes(request(1, 99), bytes_of("checksummed"));
    std::vector<std::byte> payload_corrupt = frame;
    payload_corrupt.back() ^= std::byte{0x01};
    expect_error(payload_corrupt, WireError::checksum_mismatch, 20);
    // The correlation id has no semantic rule; only the checksum protects it.
    expect_error(patched(frame, 15, {0x00}), WireError::checksum_mismatch, 20);
    std::vector<std::byte> checksum_corrupt = frame;
    checksum_corrupt[21] ^= std::byte{0x40};
    expect_error(checksum_corrupt, WireError::checksum_mismatch, 20);
}

TEST(FrameDecoding, NoSingleBitFlipIsAccepted) {
    const std::vector<std::byte> original = frame_bytes(request(0x1234, 0xFEED, FrameFlag::response), bytes_of("sixteen byte msg"));
    std::set<WireError> seen;
    for (std::size_t i = 0; i < original.size(); ++i) {
        for (unsigned bit = 0; bit < 8; ++bit) {
            std::vector<std::byte> flipped = original;
            flipped[i] ^= static_cast<std::byte>(1u << bit);
            const DecodeResult result = decode_frame(flipped);
            ASSERT_NE(result.status, DecodeStatus::frame) << "flip of byte " << i << " bit " << bit << " was accepted";
            if (result.status == DecodeStatus::error) {
                seen.insert(result.error);
            }
        }
    }
    // Flags 0x02 (response): flipping bit 3 makes a heartbeat on a non-zero stream.
    for (const WireError expected : {WireError::bad_magic, WireError::unsupported_version, WireError::reserved_flags,
                                     WireError::invalid_heartbeat, WireError::checksum_mismatch,
                                     WireError::payload_too_large}) {
        EXPECT_TRUE(seen.contains(expected)) << to_string(expected);
    }
}

TEST(FrameCursor, IteratesFramesInOneBuffer) {
    std::vector<std::byte> buffer;
    for (std::uint32_t i = 1; i <= 10; ++i) {
        const auto frame = frame_bytes(request(i, i * 100), std::vector<std::byte>(i, std::byte{0x5A}));
        buffer.insert(buffer.end(), frame.begin(), frame.end());
    }
    buffer.push_back(kMagic[0]);  // start of an incomplete frame

    FrameCursor cursor(buffer);
    for (std::uint32_t i = 1; i <= 10; ++i) {
        const DecodeResult result = cursor.next();
        ASSERT_EQ(result.status, DecodeStatus::frame);
        EXPECT_EQ(result.frame.header.stream_id, i);
        EXPECT_EQ(result.frame.payload.size(), i);
        EXPECT_GE(result.frame.payload.data(), buffer.data());
        EXPECT_LT(result.frame.payload.data(), buffer.data() + buffer.size());
    }
    const DecodeResult tail = cursor.next();
    EXPECT_EQ(tail.status, DecodeStatus::need_more);
    EXPECT_EQ(tail.bytes_needed, 23u);
    EXPECT_EQ(cursor.remaining().size(), 1u);
}

TEST(FrameCursor, ErrorOffsetsAreAbsolute) {
    const auto first = frame_bytes(request(1, 1), bytes_of("one"));
    auto second = frame_bytes(request(2, 2), bytes_of("two"));
    second.back() ^= std::byte{0xFF};
    std::vector<std::byte> buffer = first;
    buffer.insert(buffer.end(), second.begin(), second.end());
    FrameCursor cursor(buffer);
    ASSERT_EQ(cursor.next().status, DecodeStatus::frame);
    const DecodeResult result = cursor.next();
    EXPECT_EQ(result.error, WireError::checksum_mismatch);
    EXPECT_EQ(result.error_offset, first.size() + 20);
    EXPECT_EQ(cursor.position(), first.size());  // does not advance past a bad frame
}

TEST(WireError, NamesAndDescriptionsAreDistinct) {
    std::set<std::string_view> names;
    std::set<std::string_view> descriptions;
    for (int e = 0; e <= static_cast<int>(WireError::invalid_credit); ++e) {
        const auto error = static_cast<WireError>(e);
        EXPECT_TRUE(names.insert(to_string(error)).second);
        EXPECT_TRUE(descriptions.insert(describe(error)).second);
    }
}

}  // namespace
