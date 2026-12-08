#include "blackbox/wire/frame_decoder.hpp"

#include "wire_test_support.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <random>
#include <set>
#include <utility>

namespace {

using namespace blackbox::wire;
using namespace blackbox::wire::testing;

struct Message {
    FrameHeader header;
    std::vector<std::byte> payload;
    std::vector<std::byte> encoded;
};

std::vector<Message> make_messages(std::mt19937_64& rng, std::size_t count, std::size_t max_payload) {
    std::vector<Message> messages;
    for (std::size_t i = 0; i < count; ++i) {
        Message m;
        m.header = random_valid_header(rng);
        const std::size_t length =
            m.header.flags.has(FrameFlag::heartbeat) ? 0 : std::uniform_int_distribution<std::size_t>(0, max_payload)(rng);
        m.payload = random_bytes(rng, length);
        m.encoded = frame_bytes(m.header, m.payload);
        messages.push_back(std::move(m));
    }
    return messages;
}

std::vector<std::byte> concat(const std::vector<Message>& messages) {
    std::vector<std::byte> stream;
    for (const Message& m : messages) {
        stream.insert(stream.end(), m.encoded.begin(), m.encoded.end());
    }
    return stream;
}

std::vector<Frame> drain(FrameDecoder& decoder) {
    std::vector<Frame> frames;
    while (true) {
        StreamDecodeResult result = decoder.next();
        if (result.status != DecodeStatus::frame) {
            EXPECT_EQ(result.status, DecodeStatus::need_more) << to_string(result.error);
            return frames;
        }
        frames.push_back(std::move(result.frame));
    }
}

void expect_matches(const std::vector<Frame>& frames, const std::vector<Message>& messages) {
    ASSERT_EQ(frames.size(), messages.size());
    for (std::size_t i = 0; i < frames.size(); ++i) {
        EXPECT_EQ(frames[i].header.stream_id, messages[i].header.stream_id);
        EXPECT_EQ(frames[i].header.correlation_id, messages[i].header.correlation_id);
        EXPECT_EQ(frames[i].header.flags, messages[i].header.flags);
        EXPECT_TRUE(std::ranges::equal(frames[i].payload.bytes(), messages[i].payload)) << "frame " << i;
    }
}

TEST(FrameDecoder, OneChunkManyFramesIsZeroCopy) {
    std::mt19937_64 rng(1);
    const auto messages = make_messages(rng, 50, 200);
    const BufferSlice chunk = BufferSlice::adopt(concat(messages));
    FrameDecoder decoder;
    decoder.feed(chunk);
    const auto frames = drain(decoder);
    expect_matches(frames, messages);
    for (const Frame& frame : frames) {
        if (!frame.payload.empty()) {
            EXPECT_TRUE(frame.payload.shares_storage_with(chunk));
        }
    }
    EXPECT_EQ(decoder.stats().frames, 50u);
    EXPECT_EQ(decoder.stats().bytes_copied, 0u);
    EXPECT_EQ(decoder.stats().reassembled_frames, 0u);
    EXPECT_EQ(decoder.stats().bytes_consumed, chunk.size());
    EXPECT_EQ(decoder.buffered_bytes(), 0u);
}

TEST(FrameDecoder, ByteAtATime) {
    std::mt19937_64 rng(2);
    const auto messages = make_messages(rng, 5, 40);
    const auto stream = concat(messages);
    FrameDecoder decoder;
    std::vector<Frame> frames;
    std::size_t frame_start = 0;
    for (std::size_t i = 0; i < stream.size(); ++i) {
        decoder.feed(BufferSlice::copy_of(std::span(stream).subspan(i, 1)));
        StreamDecodeResult result = decoder.next();
        if (result.status == DecodeStatus::frame) {
            frame_start = i + 1;
            frames.push_back(std::move(result.frame));
            continue;
        }
        ASSERT_EQ(result.status, DecodeStatus::need_more);
        const std::size_t have = i + 1 - frame_start;
        const std::size_t frame_size = messages[frames.size()].encoded.size();
        EXPECT_EQ(result.bytes_needed, have < kHeaderSize ? kHeaderSize - have : frame_size - have);
    }
    expect_matches(frames, messages);
    EXPECT_EQ(decoder.stats().reassembled_frames, 5u);  // every frame straddled 1-byte chunks
    EXPECT_EQ(decoder.stats().bytes_copied, stream.size());
}

TEST(FrameDecoder, CopiesExactlyTheFramesThatStraddleChunks) {
    std::mt19937_64 rng(3);
    for (int trial = 0; trial < 100; ++trial) {
        const auto messages = make_messages(rng, 20, 120);
        const auto stream = concat(messages);

        std::set<std::size_t> boundaries;
        const std::size_t cuts = std::uniform_int_distribution<std::size_t>(0, 15)(rng);
        for (std::size_t c = 0; c < cuts; ++c) {
            boundaries.insert(std::uniform_int_distribution<std::size_t>(1, stream.size() - 1)(rng));
        }
        std::uint64_t expected_reassembled = 0;
        std::uint64_t expected_copied = 0;
        std::size_t start = 0;
        for (const Message& m : messages) {
            const std::size_t end = start + m.encoded.size();
            if (boundaries.lower_bound(start + 1) != boundaries.end() && *boundaries.lower_bound(start + 1) < end) {
                ++expected_reassembled;
                expected_copied += m.encoded.size();
            }
            start = end;
        }

        FrameDecoder decoder;
        std::vector<Frame> frames;
        std::size_t previous = 0;
        boundaries.insert(stream.size());
        for (const std::size_t boundary : boundaries) {
            decoder.feed(BufferSlice::copy_of(std::span(stream).subspan(previous, boundary - previous)));
            previous = boundary;
            for (auto& frame : drain(decoder)) {
                frames.push_back(std::move(frame));
            }
        }
        expect_matches(frames, messages);
        ASSERT_EQ(decoder.stats().reassembled_frames, expected_reassembled) << "trial " << trial;
        ASSERT_EQ(decoder.stats().bytes_copied, expected_copied) << "trial " << trial;
    }
}

TEST(FrameDecoder, PayloadsOutliveTheDecoderAndTheirChunk) {
    std::vector<Frame> frames;
    {
        FrameDecoder decoder;
        decoder.feed(BufferSlice::adopt(frame_bytes(request(1, 1), bytes_of("long-lived payload"))));
        frames = drain(decoder);
    }
    ASSERT_EQ(frames.size(), 1u);
    EXPECT_TRUE(std::ranges::equal(frames[0].payload.bytes(), bytes_of("long-lived payload")));
    EXPECT_EQ(frames[0].payload.use_count(), 1);
}

TEST(FrameDecoder, MalformedFrameIsStickyUntilReset) {
    const auto good = frame_bytes(request(1, 1), bytes_of("ok"));
    std::vector<std::byte> stream = good;
    stream.push_back(std::byte{'X'});
    FrameDecoder decoder;
    decoder.feed(BufferSlice::adopt(stream));

    EXPECT_EQ(decoder.next().status, DecodeStatus::frame);
    const StreamDecodeResult error = decoder.next();
    EXPECT_EQ(error.status, DecodeStatus::error);
    EXPECT_EQ(error.error, WireError::bad_magic);
    EXPECT_EQ(error.error_offset, good.size());
    EXPECT_TRUE(decoder.failed());
    EXPECT_EQ(decoder.buffered_bytes(), 0u);  // the unframeable remainder is released

    decoder.feed(BufferSlice::adopt(frame_bytes(request(2, 2), {})));
    EXPECT_EQ(decoder.buffered_bytes(), 0u);  // ignored after failure
    EXPECT_EQ(decoder.next().error, WireError::bad_magic);

    decoder.reset();
    EXPECT_FALSE(decoder.failed());
    decoder.feed(BufferSlice::adopt(frame_bytes(request(2, 2), {})));
    EXPECT_EQ(decoder.next().status, DecodeStatus::frame);
}

TEST(FrameDecoder, OversizedFrameRejectedFromHeaderAlone) {
    FrameDecoder decoder(DecoderLimits{1024});
    const auto frame = frame_bytes(request(1, 1), std::vector<std::byte>(2048));
    decoder.feed(BufferSlice::copy_of(std::span(frame).first(kHeaderSize)));
    const StreamDecodeResult result = decoder.next();
    EXPECT_EQ(result.status, DecodeStatus::error);
    EXPECT_EQ(result.error, WireError::payload_too_large);
    EXPECT_EQ(result.error_offset, 16u);
}

TEST(FrameDecoder, GarbageRejectedFromTheFirstByte) {
    FrameDecoder decoder;
    decoder.feed(BufferSlice::adopt(bytes_of("G")));
    EXPECT_EQ(decoder.next().error, WireError::bad_magic);
}

TEST(FrameDecoder, HeaderSplitAcrossChunksStillValidatesEarly) {
    FrameDecoder decoder;
    decoder.feed(BufferSlice::copy_of(std::vector<std::byte>{kMagic[0]}));
    EXPECT_EQ(decoder.next().status, DecodeStatus::need_more);
    decoder.feed(BufferSlice::copy_of(std::vector<std::byte>{kMagic[1], std::byte{0x07}}));
    const StreamDecodeResult result = decoder.next();
    EXPECT_EQ(result.error, WireError::unsupported_version);
    EXPECT_EQ(result.error_offset, 2u);
}

TEST(FrameDecoder, ChecksumErrorOffsetIsAbsolute) {
    const auto first = frame_bytes(request(1, 1), bytes_of("first"));
    auto second = frame_bytes(request(1, 2), bytes_of("second"));
    second[kHeaderSize] ^= std::byte{0x20};
    FrameDecoder decoder;
    decoder.feed(BufferSlice::adopt(first));
    decoder.feed(BufferSlice::adopt(second));
    EXPECT_EQ(decoder.next().status, DecodeStatus::frame);
    const StreamDecodeResult result = decoder.next();
    EXPECT_EQ(result.error, WireError::checksum_mismatch);
    EXPECT_EQ(result.error_offset, first.size() + layout::kChecksum);
}

TEST(FrameDecoder, EmptyChunksAreIgnored) {
    FrameDecoder decoder;
    decoder.feed(BufferSlice{});
    decoder.feed(BufferSlice::adopt({}));
    EXPECT_EQ(decoder.buffered_bytes(), 0u);
    const StreamDecodeResult result = decoder.next();
    EXPECT_EQ(result.status, DecodeStatus::need_more);
    EXPECT_EQ(result.bytes_needed, kHeaderSize);
}

}  // namespace
