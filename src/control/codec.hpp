#pragma once

// Internal: little-endian byte writer/reader shared by the wire codec and the WAL, plus the
// encodings of entries, members and snapshots they both carry.
//
//   entry:     u64 term, u64 index, u8 type, u32 length, data
//   members:   u32 count, then { u64 id, u32 length, address }   (count may be 0)
//   snapshot:  u64 last_index, u64 last_term, members, u32 length, data

#include "blackbox/control/raft.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace blackbox::control::detail {

class ByteWriter {
public:
    explicit ByteWriter(std::vector<std::byte>& out) noexcept : out_(out) {}
    void u8(std::uint8_t v) { out_.push_back(static_cast<std::byte>(v)); }
    void u32(std::uint32_t v) { put(v, 4); }
    void u64(std::uint64_t v) { put(v, 8); }
    void bytes(std::span<const std::byte> data) {
        u32(static_cast<std::uint32_t>(data.size()));
        out_.insert(out_.end(), data.begin(), data.end());
    }
    void entry(const LogEntry& e);
    void members(std::span<const Member> members);
    void snapshot(const Snapshot& s);

private:
    void put(std::uint64_t v, int width) {
        for (int i = 0; i < width; ++i) {
            out_.push_back(static_cast<std::byte>((v >> (8 * i)) & 0xFFu));
        }
    }
    std::vector<std::byte>& out_;
};

/// Bounds-checked reader: any overrun makes ok() false and later reads return zeros.
class ByteReader {
public:
    explicit ByteReader(std::span<const std::byte> in) noexcept : in_(in) {}
    std::uint8_t u8() { return static_cast<std::uint8_t>(get(1)); }
    std::uint32_t u32() { return static_cast<std::uint32_t>(get(4)); }
    std::uint64_t u64() { return get(8); }
    std::vector<std::byte> bytes();
    bool entry(LogEntry& out);
    bool members(std::vector<Member>& out);
    bool snapshot(Snapshot& out);

    [[nodiscard]] bool ok() const noexcept { return ok_; }
    [[nodiscard]] bool at_end() const noexcept { return pos_ == in_.size(); }
    [[nodiscard]] std::size_t remaining() const noexcept { return in_.size() - pos_; }

private:
    std::uint64_t get(int width);
    std::span<const std::byte> in_;
    std::size_t pos_{0};
    bool ok_{true};
};

}  // namespace blackbox::control::detail
