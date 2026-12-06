#pragma once

// Internal: the record-file layout shared by SagaLog and IdempotencyStore.
//   header (24 bytes): magic[8] | u64 value | u32 CRC-32C of the first 16 bytes | u32 zero
//   record:            u32 body length | u32 CRC-32C of body | body
// A record whose frame runs past the end of the file or whose checksum fails is a torn tail.

#include "codec.hpp"

#include "blackbox/storage/log_storage.hpp"
#include "blackbox/storage/storage_error.hpp"
#include "blackbox/wire/crc32c.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <system_error>
#include <vector>

namespace blackbox::saga::detail {

inline constexpr std::size_t kFileHeaderSize = 24;
inline constexpr std::size_t kRecordHeaderSize = 8;
inline constexpr std::uint32_t kMaxRecordBody = 256u << 20;

using Magic = std::array<std::byte, 8>;

inline std::vector<std::byte> file_header(const Magic& magic, std::uint64_t value) {
    std::vector<std::byte> out(magic.begin(), magic.end());
    ByteWriter w(out);
    w.u64(value);
    w.u32(wire::crc32c(std::span(out).first(16)));
    w.u32(0);
    return out;
}

/// Appends `body` to `out` as one framed record.
inline void frame_record(std::vector<std::byte>& out, std::span<const std::byte> body) {
    ByteWriter w(out);
    w.u32(static_cast<std::uint32_t>(body.size()));
    w.u32(wire::crc32c(body));
    out.insert(out.end(), body.begin(), body.end());
}

inline std::error_code read_exact(storage::LogStorage& file, std::uint64_t offset, std::span<std::byte> out) {
    std::size_t read = 0;
    if (std::error_code ec = file.read_at(offset, out, read)) {
        return ec;
    }
    return read == out.size() ? std::error_code{} : make_error_code(storage::StorageErrc::short_read);
}

/// True if the file is at least a header long and starts with exactly `expected`.
inline bool header_matches(storage::LogStorage& file, std::uint64_t size, const std::vector<std::byte>& expected) {
    std::array<std::byte, kFileHeaderSize> head{};
    return size >= kFileHeaderSize && !read_exact(file, 0, head) &&
           std::equal(head.begin(), head.end(), expected.begin(), expected.end());
}

enum class ScanResult { ok, rejected };

/// Feeds every intact record after the header to `apply`, stopping at the torn tail. `end`
/// receives the offset after the last intact record. If `apply` returns false the scan stops
/// with ScanResult::rejected (a checksummed record the caller cannot accept).
inline std::error_code scan_records(storage::LogStorage& file, std::uint64_t size,
                                    const std::function<bool(std::span<const std::byte>)>& apply, std::uint64_t& end,
                                    ScanResult& result) {
    result = ScanResult::ok;
    std::uint64_t offset = kFileHeaderSize;
    std::vector<std::byte> body;
    while (size - offset >= kRecordHeaderSize) {
        std::array<std::byte, kRecordHeaderSize> frame{};
        if (std::error_code ec = read_exact(file, offset, frame)) {
            return ec;
        }
        ByteReader r(frame);
        const std::uint32_t length = r.u32();
        const std::uint32_t crc = r.u32();
        if (length == 0 || length > kMaxRecordBody || length > size - offset - kRecordHeaderSize) {
            break;
        }
        body.resize(length);
        if (std::error_code ec = read_exact(file, offset + kRecordHeaderSize, body)) {
            return ec;
        }
        if (wire::crc32c(body) != crc) {
            break;
        }
        if (!apply(body)) {
            result = ScanResult::rejected;
            break;
        }
        offset += kRecordHeaderSize + length;
    }
    end = offset;
    return {};
}

/// Drops everything after `end` (a torn tail) durably.
inline std::error_code truncate_tail(storage::LogStorage& file, std::uint64_t end) {
    if (std::error_code ec = file.truncate(end)) {
        return ec;
    }
    return file.sync();
}

}  // namespace blackbox::saga::detail
