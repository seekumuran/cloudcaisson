#pragma once

// CloudCaisson-RPC wire framing.
//
// Every frame is a fixed 24-byte header followed by `payload_length` payload bytes.
// All integers are big-endian (network byte order):
//
//   offset  size  field           notes
//   ------  ----  --------------  ------------------------------------------------------
//        0     2  magic           0x42 0x58 ("BX")
//        2     1  version         kProtocolVersion (1)
//        3     1  flags           FrameFlag bits; bit 7 is reserved and must be 0
//        4     4  stream_id       0 is the connection stream (heartbeats only)
//        8     8  correlation_id  matches responses to requests
//       16     4  payload_length  number of payload bytes after the header
//       20     4  checksum        CRC-32C over header bytes [0, 20) followed by the payload
//       24     n  payload
//
// Semantic rules (enforced by both encoder and decoder):
//   - `error` requires `response` (only responses carry error status).
//   - `heartbeat` frames use stream 0, carry no payload, and may only add `response`
//     (a pong); every other frame except `credit` uses a non-zero stream.
//   - `more` marks a fragment: the message continues in the next frame of the same
//     stream. It excludes `end_of_stream` (which goes on the final fragment) and `heartbeat`.
//   - `credit` frames grant flow-control credit: no other flag, no payload, the increment
//     (1..kMaxWindow bytes) in correlation_id, stream_id 0 for the connection window.
//   - `goaway` frames announce that the sender is draining: no other flag, stream_id 0,
//     correlation_id = the highest peer-initiated stream ID the sender has processed or will
//     process (0..2^32-1), optional UTF-8 reason text as the payload. Peer streams above
//     that ID were not processed and are safe to retry elsewhere.
//   - Decoders reject payload lengths above their configured limit as soon as the header
//     arrives, before buffering any payload.

#include "blackbox/wire/buffer_slice.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace blackbox::wire {

inline constexpr std::size_t kHeaderSize = 24;
inline constexpr std::array<std::byte, 2> kMagic{std::byte{0x42}, std::byte{0x58}};
inline constexpr std::uint8_t kProtocolVersion = 1;
inline constexpr std::uint32_t kDefaultMaxPayload = 16u * 1024u * 1024u;
/// Largest payload any decoder accepts, so header + payload always fits in 32 bits.
inline constexpr std::uint32_t kMaxPayloadLimit = 0xFFFF'FFFFu - kHeaderSize;
/// Flow control: every window starts at kInitialWindow on both sides; receivers enlarge
/// windows with credit frames. A window never exceeds kMaxWindow.
inline constexpr std::uint32_t kInitialWindow = 64u * 1024u;
inline constexpr std::uint32_t kMaxWindow = 0x7FFF'FFFFu;

/// Byte offsets of the header fields.
namespace layout {
inline constexpr std::size_t kMagic = 0;
inline constexpr std::size_t kVersion = 2;
inline constexpr std::size_t kFlags = 3;
inline constexpr std::size_t kStreamId = 4;
inline constexpr std::size_t kCorrelationId = 8;
inline constexpr std::size_t kPayloadLength = 16;
inline constexpr std::size_t kChecksum = 20;
}  // namespace layout

enum class FrameFlag : std::uint8_t {
    end_of_stream = 0x01,  ///< Last frame the sender will send on this stream.
    response = 0x02,       ///< Answers the request with the same correlation ID.
    error = 0x04,          ///< Payload is an error status (requires `response`).
    heartbeat = 0x08,      ///< Connection liveness ping (or pong with `response`).
    more = 0x10,           ///< Fragment: the message continues in the next frame of this stream.
    credit = 0x20,         ///< Flow-control credit grant (increment in correlation_id).
    goaway = 0x40,         ///< Draining: last processed peer stream ID in correlation_id.
};

inline constexpr std::uint8_t kReservedFlagMask = 0x80;
/// Largest stream ID a GOAWAY frame may name (stream IDs are 32-bit).
inline constexpr std::uint64_t kMaxGoawayStreamId = 0xFFFF'FFFFu;
/// Largest GOAWAY reason, in bytes.
inline constexpr std::uint32_t kMaxGoawayReasonBytes = 1024;

class FrameFlags {
public:
    constexpr FrameFlags() noexcept = default;
    constexpr FrameFlags(FrameFlag flag) noexcept : bits_(static_cast<std::uint8_t>(flag)) {}  // NOLINT: implicit by design

    [[nodiscard]] static constexpr FrameFlags from_bits(std::uint8_t bits) noexcept {
        FrameFlags flags;
        flags.bits_ = bits;
        return flags;
    }
    [[nodiscard]] constexpr std::uint8_t bits() const noexcept { return bits_; }
    [[nodiscard]] constexpr bool has(FrameFlag flag) const noexcept {
        return (bits_ & static_cast<std::uint8_t>(flag)) != 0;
    }
    constexpr FrameFlags& operator|=(FrameFlags other) noexcept {
        bits_ = static_cast<std::uint8_t>(bits_ | other.bits_);
        return *this;
    }
    friend constexpr FrameFlags operator|(FrameFlags a, FrameFlags b) noexcept { return a |= b; }
    friend constexpr bool operator==(FrameFlags, FrameFlags) noexcept = default;

private:
    std::uint8_t bits_{0};
};

constexpr FrameFlags operator|(FrameFlag a, FrameFlag b) noexcept {
    return FrameFlags(a) | FrameFlags(b);
}

struct FrameHeader {
    std::uint8_t version{kProtocolVersion};
    FrameFlags flags;
    std::uint32_t stream_id{0};
    std::uint64_t correlation_id{0};
    std::uint32_t payload_length{0};  ///< Computed by the encoder; filled in by the decoder.
    std::uint32_t checksum{0};        ///< Computed by the encoder; filled in by the decoder.

    friend bool operator==(const FrameHeader&, const FrameHeader&) noexcept = default;
};

enum class WireError : std::uint8_t {
    none,
    bad_magic,
    unsupported_version,
    reserved_flags,
    invalid_flags,
    invalid_stream_id,
    invalid_heartbeat,
    payload_too_large,
    checksum_mismatch,
    buffer_too_small,
    invalid_credit,
    invalid_goaway,
};

/// Stable identifier, e.g. "checksum-mismatch".
[[nodiscard]] std::string_view to_string(WireError error) noexcept;
/// One-line human-readable explanation.
[[nodiscard]] std::string_view describe(WireError error) noexcept;

struct DecoderLimits {
    std::uint32_t max_payload_bytes{kDefaultMaxPayload};  ///< Clamped to kMaxPayloadLimit.
};

// ------------------------------------------------------------------------------ decoding

enum class DecodeStatus : std::uint8_t { frame, need_more, error };

/// A decoded frame viewing the caller's buffer; nothing is copied.
struct FrameView {
    FrameHeader header;
    std::span<const std::byte> payload;  ///< Inside the decoded buffer.
    std::span<const std::byte> bytes;    ///< The whole frame (header + payload) inside the buffer.
};

struct DecodeResult {
    DecodeStatus status{DecodeStatus::need_more};
    FrameView frame;                  ///< Valid when status == frame.
    std::size_t bytes_needed{0};      ///< need_more: additional bytes required before progress.
    WireError error{WireError::none};  ///< error: what was wrong.
    std::size_t error_offset{0};      ///< error: offset of the offending field within the buffer.
};

/// Decodes the frame at the start of `buffer` without copying. Malformed headers are
/// rejected as soon as the offending bytes are present (a wrong first magic byte fails
/// with a 1-byte buffer); a too-large payload length fails once the header is complete,
/// before the payload is needed.
[[nodiscard]] DecodeResult decode_frame(std::span<const std::byte> buffer, const DecoderLimits& limits = {}) noexcept;

/// Iterates the frames of one contiguous buffer (e.g. a receive buffer) without copying.
/// Error offsets are relative to the start of the whole buffer.
class FrameCursor {
public:
    explicit FrameCursor(std::span<const std::byte> buffer, DecoderLimits limits = {}) noexcept
        : buffer_(buffer), limits_(limits) {}

    /// The next frame; advances only when a frame is returned.
    [[nodiscard]] DecodeResult next() noexcept;
    [[nodiscard]] std::span<const std::byte> remaining() const noexcept { return buffer_.subspan(position_); }
    [[nodiscard]] std::size_t position() const noexcept { return position_; }

private:
    std::span<const std::byte> buffer_;
    DecoderLimits limits_;
    std::size_t position_{0};
};

// ------------------------------------------------------------------------------ encoding

/// Checks the semantic rules for a header whose payload_length is already set
/// (version, flags, stream and heartbeat rules). Magic and checksum are not part of it.
[[nodiscard]] WireError validate_header(const FrameHeader& header) noexcept;

[[nodiscard]] constexpr std::size_t encoded_size(std::size_t payload_size) noexcept {
    return kHeaderSize + payload_size;
}

struct EncodeResult {
    WireError error{WireError::none};
    std::size_t size{0};  ///< Bytes written on success.

    [[nodiscard]] bool ok() const noexcept { return error == WireError::none; }
};

/// Writes header + payload into `out`. header.payload_length and header.checksum are
/// ignored and computed. `payload` may already live at out[kHeaderSize...] (then it is
/// not moved), enabling in-place framing: reserve 24 bytes, write the payload, encode.
[[nodiscard]] EncodeResult encode_frame_into(const FrameHeader& header, std::span<const std::byte> payload,
                                             std::span<std::byte> out) noexcept;

struct EncodedHeader {
    WireError error{WireError::none};
    std::array<std::byte, kHeaderSize> bytes{};

    [[nodiscard]] bool ok() const noexcept { return error == WireError::none; }
};

/// Encodes just the header for `payload` (checksum included) so the caller can send
/// header and payload with scatter/gather I/O without assembling them.
[[nodiscard]] EncodedHeader encode_header(const FrameHeader& header, std::span<const std::byte> payload) noexcept;

struct EncodedFrame {
    WireError error{WireError::none};
    BufferSlice bytes;

    [[nodiscard]] bool ok() const noexcept { return error == WireError::none; }
};

/// Allocates and encodes a complete frame.
[[nodiscard]] EncodedFrame encode_frame(const FrameHeader& header, std::span<const std::byte> payload);

}  // namespace blackbox::wire
