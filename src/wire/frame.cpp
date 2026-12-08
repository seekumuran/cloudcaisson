#include "blackbox/wire/frame.hpp"

#include "blackbox/wire/crc32c.hpp"
#include "header_codec.hpp"

#include <algorithm>
#include <cstring>
#include <utility>

namespace blackbox::wire {

namespace detail {

std::uint32_t effective_limit(const DecoderLimits& limits) noexcept {
    return std::min(limits.max_payload_bytes, kMaxPayloadLimit);
}

HeaderCheck check_prefix(std::span<const std::byte> available) noexcept {
    for (std::size_t i = 0; i < kMagic.size() && i < available.size(); ++i) {
        if (available[i] != kMagic[i]) {
            return {WireError::bad_magic, layout::kMagic};
        }
    }
    if (available.size() > layout::kVersion &&
        std::to_integer<std::uint8_t>(available[layout::kVersion]) != kProtocolVersion) {
        return {WireError::unsupported_version, layout::kVersion};
    }
    if (available.size() > layout::kFlags) {
        const auto bits = std::to_integer<std::uint8_t>(available[layout::kFlags]);
        if ((bits & kReservedFlagMask) != 0) {
            return {WireError::reserved_flags, layout::kFlags};
        }
    }
    return {};
}

HeaderCheck check_semantics(const FrameHeader& header) noexcept {
    if (header.version != kProtocolVersion) {
        return {WireError::unsupported_version, layout::kVersion};
    }
    const FrameFlags flags = header.flags;
    if ((flags.bits() & kReservedFlagMask) != 0) {
        return {WireError::reserved_flags, layout::kFlags};
    }
    if (flags.has(FrameFlag::credit)) {
        // A credit grant stands alone: the increment rides in correlation_id, nothing else is set.
        if (flags.bits() != static_cast<std::uint8_t>(FrameFlag::credit)) {
            return {WireError::invalid_flags, layout::kFlags};
        }
        if (header.payload_length != 0) {
            return {WireError::invalid_credit, layout::kPayloadLength};
        }
        if (header.correlation_id == 0 || header.correlation_id > kMaxWindow) {
            return {WireError::invalid_credit, layout::kCorrelationId};
        }
        return {};
    }
    if (flags.has(FrameFlag::goaway)) {
        // A drain announcement stands alone, on the connection stream.
        if (flags.bits() != static_cast<std::uint8_t>(FrameFlag::goaway)) {
            return {WireError::invalid_flags, layout::kFlags};
        }
        if (header.stream_id != 0) {
            return {WireError::invalid_goaway, layout::kStreamId};
        }
        if (header.correlation_id > kMaxGoawayStreamId) {
            return {WireError::invalid_goaway, layout::kCorrelationId};
        }
        if (header.payload_length > kMaxGoawayReasonBytes) {
            return {WireError::invalid_goaway, layout::kPayloadLength};
        }
        return {};
    }
    if (flags.has(FrameFlag::error) && !flags.has(FrameFlag::response)) {
        return {WireError::invalid_flags, layout::kFlags};
    }
    if (flags.has(FrameFlag::more) &&
        (flags.has(FrameFlag::end_of_stream) || flags.has(FrameFlag::heartbeat))) {
        return {WireError::invalid_flags, layout::kFlags};
    }
    if (flags.has(FrameFlag::heartbeat)) {
        if (flags.has(FrameFlag::end_of_stream) || flags.has(FrameFlag::error)) {
            return {WireError::invalid_flags, layout::kFlags};
        }
        if (header.stream_id != 0) {
            return {WireError::invalid_heartbeat, layout::kStreamId};
        }
        if (header.payload_length != 0) {
            return {WireError::invalid_heartbeat, layout::kPayloadLength};
        }
    } else if (header.stream_id == 0) {
        return {WireError::invalid_stream_id, layout::kStreamId};
    }
    return {};
}

ParsedHeader parse_header(std::span<const std::byte, kHeaderSize> bytes, const DecoderLimits& limits) noexcept {
    ParsedHeader parsed;
    parsed.check = check_prefix(bytes);
    if (!parsed.check.ok()) {
        return parsed;
    }
    FrameHeader& h = parsed.header;
    h.version = std::to_integer<std::uint8_t>(bytes[layout::kVersion]);
    h.flags = FrameFlags::from_bits(std::to_integer<std::uint8_t>(bytes[layout::kFlags]));
    h.stream_id = load_be32(bytes.data() + layout::kStreamId);
    h.correlation_id = load_be64(bytes.data() + layout::kCorrelationId);
    h.payload_length = load_be32(bytes.data() + layout::kPayloadLength);
    h.checksum = load_be32(bytes.data() + layout::kChecksum);
    parsed.check = check_semantics(h);
    if (parsed.check.ok() && h.payload_length > effective_limit(limits)) {
        parsed.check = {WireError::payload_too_large, layout::kPayloadLength};
    }
    return parsed;
}

std::uint32_t frame_checksum(std::span<const std::byte> header_bytes, std::span<const std::byte> payload) noexcept {
    return crc32c_extend(crc32c(header_bytes.first(layout::kChecksum)), payload);
}

}  // namespace detail

std::string_view to_string(WireError error) noexcept {
    switch (error) {
        case WireError::none:
            return "none";
        case WireError::bad_magic:
            return "bad-magic";
        case WireError::unsupported_version:
            return "unsupported-version";
        case WireError::reserved_flags:
            return "reserved-flags";
        case WireError::invalid_flags:
            return "invalid-flags";
        case WireError::invalid_stream_id:
            return "invalid-stream-id";
        case WireError::invalid_heartbeat:
            return "invalid-heartbeat";
        case WireError::payload_too_large:
            return "payload-too-large";
        case WireError::checksum_mismatch:
            return "checksum-mismatch";
        case WireError::buffer_too_small:
            return "buffer-too-small";
        case WireError::invalid_credit:
            return "invalid-credit";
        case WireError::invalid_goaway:
            return "invalid-goaway";
    }
    return "unknown";
}

std::string_view describe(WireError error) noexcept {
    switch (error) {
        case WireError::none:
            return "no error";
        case WireError::bad_magic:
            return "frame does not start with the CloudCaisson-RPC magic bytes 0x42 0x58";
        case WireError::unsupported_version:
            return "unsupported protocol version";
        case WireError::reserved_flags:
            return "reserved flag bit 7 is set";
        case WireError::invalid_flags:
            return "invalid flag combination (error requires response; heartbeats allow only response; more "
                   "excludes end_of_stream; credit and goaway stand alone)";
        case WireError::invalid_stream_id:
            return "stream 0 is reserved for heartbeat frames";
        case WireError::invalid_heartbeat:
            return "heartbeat frames must use stream 0 and carry no payload";
        case WireError::payload_too_large:
            return "payload length exceeds the configured limit";
        case WireError::checksum_mismatch:
            return "CRC-32C checksum does not match the frame contents";
        case WireError::buffer_too_small:
            return "output buffer is too small for the encoded frame";
        case WireError::invalid_credit:
            return "credit frames carry no payload and grant 1 to 2^31-1 bytes";
        case WireError::invalid_goaway:
            return "goaway frames use stream 0, name a 32-bit stream ID and carry at most 1 KiB of reason text";
    }
    return "unknown error";
}

DecodeResult decode_frame(std::span<const std::byte> buffer, const DecoderLimits& limits) noexcept {
    DecodeResult result;
    auto fail = [&result](detail::HeaderCheck check) {
        result.status = DecodeStatus::error;
        result.error = check.error;
        result.error_offset = check.offset;
        return result;
    };

    if (buffer.size() < kHeaderSize) {
        if (const auto check = detail::check_prefix(buffer); !check.ok()) {
            return fail(check);
        }
        result.bytes_needed = kHeaderSize - buffer.size();
        return result;
    }
    const auto parsed = detail::parse_header(buffer.first<kHeaderSize>(), limits);
    if (!parsed.check.ok()) {
        return fail(parsed.check);
    }
    const std::size_t total = kHeaderSize + parsed.header.payload_length;
    if (buffer.size() < total) {
        result.bytes_needed = total - buffer.size();
        return result;
    }
    const auto payload = buffer.subspan(kHeaderSize, parsed.header.payload_length);
    if (detail::frame_checksum(buffer, payload) != parsed.header.checksum) {
        return fail({WireError::checksum_mismatch, layout::kChecksum});
    }
    result.status = DecodeStatus::frame;
    result.frame = FrameView{parsed.header, payload, buffer.first(total)};
    return result;
}

DecodeResult FrameCursor::next() noexcept {
    DecodeResult result = decode_frame(buffer_.subspan(position_), limits_);
    if (result.status == DecodeStatus::frame) {
        position_ += result.frame.bytes.size();
    } else if (result.status == DecodeStatus::error) {
        result.error_offset += position_;
    }
    return result;
}

WireError validate_header(const FrameHeader& header) noexcept {
    return detail::check_semantics(header).error;
}

EncodedHeader encode_header(const FrameHeader& header, std::span<const std::byte> payload) noexcept {
    EncodedHeader encoded;
    if (payload.size() > kMaxPayloadLimit) {
        encoded.error = WireError::payload_too_large;
        return encoded;
    }
    FrameHeader effective = header;
    effective.payload_length = static_cast<std::uint32_t>(payload.size());
    if (const WireError error = validate_header(effective); error != WireError::none) {
        encoded.error = error;
        return encoded;
    }
    std::byte* p = encoded.bytes.data();
    p[layout::kMagic] = kMagic[0];
    p[layout::kMagic + 1] = kMagic[1];
    p[layout::kVersion] = static_cast<std::byte>(effective.version);
    p[layout::kFlags] = static_cast<std::byte>(effective.flags.bits());
    detail::store_be32(p + layout::kStreamId, effective.stream_id);
    detail::store_be64(p + layout::kCorrelationId, effective.correlation_id);
    detail::store_be32(p + layout::kPayloadLength, effective.payload_length);
    detail::store_be32(p + layout::kChecksum, detail::frame_checksum(encoded.bytes, payload));
    return encoded;
}

EncodeResult encode_frame_into(const FrameHeader& header, std::span<const std::byte> payload,
                               std::span<std::byte> out) noexcept {
    const EncodedHeader encoded = encode_header(header, payload);
    if (!encoded.ok()) {
        return {encoded.error, 0};
    }
    const std::size_t total = encoded_size(payload.size());
    if (out.size() < total) {
        return {WireError::buffer_too_small, 0};
    }
    // Payload first: if it overlaps the header region, the header write must not clobber it
    // before it is moved. memmove handles any overlap; in-place payloads are left untouched.
    std::byte* const payload_destination = out.data() + kHeaderSize;
    if (!payload.empty() && payload.data() != payload_destination) {
        std::memmove(payload_destination, payload.data(), payload.size());
    }
    std::memcpy(out.data(), encoded.bytes.data(), kHeaderSize);
    return {WireError::none, total};
}

EncodedFrame encode_frame(const FrameHeader& header, std::span<const std::byte> payload) {
    EncodedFrame frame;
    const EncodedHeader encoded = encode_header(header, payload);
    if (!encoded.ok()) {
        frame.error = encoded.error;
        return frame;
    }
    std::vector<std::byte> storage(encoded_size(payload.size()));
    std::memcpy(storage.data(), encoded.bytes.data(), kHeaderSize);
    if (!payload.empty()) {
        std::memcpy(storage.data() + kHeaderSize, payload.data(), payload.size());
    }
    frame.bytes = BufferSlice::adopt(std::move(storage));
    return frame;
}

}  // namespace blackbox::wire
