#pragma once

// Shared LSM-tree vocabulary: internal keys, their ordering, varints, and the iterator
// interface every sorted source (memtable, SSTable, level, merge) implements.
//
// Internal key = user key ++ 8-byte little-endian trailer, trailer = (sequence << 8) | type.
// Ordering: user key ascending (bytewise, shorter first on a common prefix), then trailer
// descending, so the newest version of a key comes first.

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <system_error>
#include <vector>

namespace blackbox::storage::lsm {

using SequenceNumber = std::uint64_t;
inline constexpr SequenceNumber kMaxSequence = (SequenceNumber{1} << 56) - 1;
inline constexpr std::size_t kTrailerSize = 8;

enum class ValueType : std::uint8_t { deletion = 0, value = 1 };

using Bytes = std::span<const std::byte>;

[[nodiscard]] inline int compare_user_keys(Bytes a, Bytes b) noexcept {
    const std::size_t n = a.size() < b.size() ? a.size() : b.size();
    if (n != 0) {
        if (const int c = std::memcmp(a.data(), b.data(), n); c != 0) {
            return c;
        }
    }
    return a.size() < b.size() ? -1 : (a.size() > b.size() ? 1 : 0);
}

[[nodiscard]] inline std::uint64_t trailer_of(Bytes internal_key) noexcept {
    std::uint64_t trailer = 0;
    for (std::size_t i = 0; i < kTrailerSize; ++i) {
        trailer |= static_cast<std::uint64_t>(internal_key[internal_key.size() - kTrailerSize + i]) << (8 * i);
    }
    return trailer;
}

[[nodiscard]] inline Bytes user_key_of(Bytes internal_key) noexcept {
    return internal_key.first(internal_key.size() - kTrailerSize);
}
[[nodiscard]] inline SequenceNumber sequence_of(Bytes internal_key) noexcept { return trailer_of(internal_key) >> 8; }
[[nodiscard]] inline ValueType type_of(Bytes internal_key) noexcept {
    return static_cast<ValueType>(trailer_of(internal_key) & 0xFFu);
}

[[nodiscard]] inline int compare_internal_keys(Bytes a, Bytes b) noexcept {
    if (const int c = compare_user_keys(user_key_of(a), user_key_of(b)); c != 0) {
        return c;
    }
    const std::uint64_t ta = trailer_of(a);
    const std::uint64_t tb = trailer_of(b);
    return ta > tb ? -1 : (ta < tb ? 1 : 0);
}

inline void append_internal_key(std::vector<std::byte>& out, Bytes user_key, SequenceNumber sequence,
                                ValueType type) {
    out.insert(out.end(), user_key.begin(), user_key.end());
    const std::uint64_t trailer = (sequence << 8) | static_cast<std::uint64_t>(type);
    for (std::size_t i = 0; i < kTrailerSize; ++i) {
        out.push_back(static_cast<std::byte>((trailer >> (8 * i)) & 0xFFu));
    }
}

[[nodiscard]] inline std::vector<std::byte> make_internal_key(Bytes user_key, SequenceNumber sequence,
                                                              ValueType type) {
    std::vector<std::byte> out;
    out.reserve(user_key.size() + kTrailerSize);
    append_internal_key(out, user_key, sequence, type);
    return out;
}

/// The smallest internal key for `user_key` visible at `snapshot`: seeking to it lands on the
/// newest version with sequence <= snapshot.
[[nodiscard]] inline std::vector<std::byte> lookup_key(Bytes user_key, SequenceNumber snapshot) {
    return make_internal_key(user_key, snapshot, ValueType::value);
}

inline void put_varint32(std::vector<std::byte>& out, std::uint32_t value) {
    while (value >= 0x80) {
        out.push_back(static_cast<std::byte>((value & 0x7Fu) | 0x80u));
        value >>= 7;
    }
    out.push_back(static_cast<std::byte>(value));
}

/// Decodes a varint32 at `in[pos]`, advancing `pos`. False on truncation or overflow.
[[nodiscard]] inline bool get_varint32(Bytes in, std::size_t& pos, std::uint32_t& value) noexcept {
    value = 0;
    for (std::uint32_t shift = 0; shift <= 28 && pos < in.size(); shift += 7) {
        const auto byte = static_cast<std::uint32_t>(in[pos++]);
        value |= (byte & 0x7Fu) << shift;
        if ((byte & 0x80u) == 0) {
            return true;
        }
    }
    return false;
}

/// A forward iterator over (internal key, value) pairs in internal-key order.
class InternalIterator {
public:
    InternalIterator() = default;
    virtual ~InternalIterator() = default;
    InternalIterator(const InternalIterator&) = delete;
    InternalIterator& operator=(const InternalIterator&) = delete;

    [[nodiscard]] virtual bool valid() const = 0;
    virtual void seek_to_first() = 0;
    /// Positions on the first entry >= `internal_key`.
    virtual void seek(Bytes internal_key) = 0;
    virtual void next() = 0;
    [[nodiscard]] virtual Bytes key() const = 0;
    [[nodiscard]] virtual Bytes value() const = 0;
    /// The first error hit (corruption, I/O); the iterator is then invalid.
    [[nodiscard]] virtual std::error_code status() const = 0;
};

}  // namespace blackbox::storage::lsm
