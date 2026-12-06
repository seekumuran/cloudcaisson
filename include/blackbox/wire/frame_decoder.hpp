#pragma once

#include "blackbox/wire/buffer_slice.hpp"
#include "blackbox/wire/frame.hpp"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>

namespace blackbox::wire {

/// A decoded frame that owns (a share of) its payload storage.
struct Frame {
    FrameHeader header;
    BufferSlice payload;
};

struct DecoderStats {
    std::uint64_t frames{0};
    std::uint64_t bytes_consumed{0};
    std::uint64_t reassembled_frames{0};  ///< Frames that straddled chunks and had to be joined.
    std::uint64_t bytes_copied{0};        ///< Bytes copied to join straddling frames.
};

struct StreamDecodeResult {
    DecodeStatus status{DecodeStatus::need_more};
    Frame frame;                       ///< Valid when status == frame.
    std::size_t bytes_needed{0};       ///< need_more: additional bytes required.
    WireError error{WireError::none};  ///< error: what was wrong.
    std::uint64_t error_offset{0};     ///< error: absolute offset in the byte stream.
};

/// Incremental decoder for a byte stream that arrives in arbitrary chunks (e.g. socket
/// reads). Chunks are retained by reference, not copied: a frame that lies entirely
/// within one chunk is returned as a slice of that chunk. Only frames straddling chunk
/// boundaries are joined into fresh storage (counted in stats()).
///
/// A malformed frame makes the decoder fail permanently: framing is lost, so the
/// connection must be dropped. next() keeps returning the same error until reset().
class FrameDecoder {
public:
    explicit FrameDecoder(DecoderLimits limits = {}) noexcept;

    /// Appends received bytes. Empty chunks and chunks fed after a failure are ignored.
    void feed(BufferSlice chunk);

    /// Decodes the next frame if enough bytes are buffered.
    [[nodiscard]] StreamDecodeResult next();

    [[nodiscard]] std::size_t buffered_bytes() const noexcept { return buffered_; }
    [[nodiscard]] bool failed() const noexcept { return failure_.has_value(); }
    [[nodiscard]] const DecoderStats& stats() const noexcept { return stats_; }

    /// Discards buffered bytes and any failure; the stream offset restarts at 0.
    void reset() noexcept;

private:
    StreamDecodeResult fail(WireError error, std::uint64_t offset);
    void copy_out(std::size_t count, std::byte* destination) const;
    void consume(std::size_t count);

    DecoderLimits limits_;
    std::deque<BufferSlice> chunks_;
    std::size_t buffered_{0};
    std::uint64_t stream_offset_{0};
    std::optional<StreamDecodeResult> failure_;
    DecoderStats stats_;
};

}  // namespace blackbox::wire
