#include "blackbox/wire/frame_decoder.hpp"

#include "header_codec.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <utility>

namespace blackbox::wire {

FrameDecoder::FrameDecoder(DecoderLimits limits) noexcept : limits_(limits) {}

void FrameDecoder::feed(BufferSlice chunk) {
    if (chunk.empty() || failure_) {
        return;
    }
    buffered_ += chunk.size();
    chunks_.push_back(std::move(chunk));
}

void FrameDecoder::reset() noexcept {
    chunks_.clear();
    buffered_ = 0;
    stream_offset_ = 0;
    failure_.reset();
}

StreamDecodeResult FrameDecoder::fail(WireError error, std::uint64_t offset) {
    StreamDecodeResult result;
    result.status = DecodeStatus::error;
    result.error = error;
    result.error_offset = offset;
    failure_ = result;
    chunks_.clear();  // The rest of the stream cannot be framed; release it.
    buffered_ = 0;
    return result;
}

void FrameDecoder::copy_out(std::size_t count, std::byte* destination) const {
    for (const BufferSlice& chunk : chunks_) {
        if (count == 0) {
            return;
        }
        const std::size_t take = std::min(count, chunk.size());
        std::memcpy(destination, chunk.data(), take);
        destination += take;
        count -= take;
    }
}

void FrameDecoder::consume(std::size_t count) {
    buffered_ -= count;
    stream_offset_ += count;
    while (count > 0) {
        BufferSlice& front = chunks_.front();
        if (front.size() <= count) {
            count -= front.size();
            chunks_.pop_front();
        } else {
            front = front.subslice(count);
            count = 0;
        }
    }
}

StreamDecodeResult FrameDecoder::next() {
    if (failure_) {
        return *failure_;
    }
    StreamDecodeResult result;

    // The header, viewed in place when the first chunk holds it, otherwise gathered.
    std::array<std::byte, kHeaderSize> gathered{};
    const std::size_t header_available = std::min(buffered_, kHeaderSize);
    std::span<const std::byte> header;
    if (!chunks_.empty() && chunks_.front().size() >= header_available) {
        header = chunks_.front().bytes().first(header_available);
    } else {
        copy_out(header_available, gathered.data());
        header = std::span<const std::byte>(gathered).first(header_available);
    }

    if (header_available < kHeaderSize) {
        if (const auto check = detail::check_prefix(header); !check.ok()) {
            return fail(check.error, stream_offset_ + check.offset);
        }
        result.bytes_needed = kHeaderSize - header_available;
        return result;
    }
    const auto parsed = detail::parse_header(header.first<kHeaderSize>(), limits_);
    if (!parsed.check.ok()) {
        return fail(parsed.check.error, stream_offset_ + parsed.check.offset);
    }

    const std::size_t total = kHeaderSize + parsed.header.payload_length;
    if (buffered_ < total) {
        result.bytes_needed = total - buffered_;
        return result;
    }

    BufferSlice frame_bytes;
    if (chunks_.front().size() >= total) {
        frame_bytes = chunks_.front().subslice(0, total);  // zero-copy
    } else {
        std::vector<std::byte> joined(total);
        copy_out(total, joined.data());
        frame_bytes = BufferSlice::adopt(std::move(joined));
        ++stats_.reassembled_frames;
        stats_.bytes_copied += total;
    }

    const auto bytes = frame_bytes.bytes();
    if (detail::frame_checksum(bytes, bytes.subspan(kHeaderSize)) != parsed.header.checksum) {
        return fail(WireError::checksum_mismatch, stream_offset_ + layout::kChecksum);
    }

    consume(total);
    ++stats_.frames;
    stats_.bytes_consumed += total;
    result.status = DecodeStatus::frame;
    result.frame = Frame{parsed.header, frame_bytes.subslice(kHeaderSize)};
    return result;
}

}  // namespace blackbox::wire
