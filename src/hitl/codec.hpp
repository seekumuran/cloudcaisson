#pragma once

// Internal: little-endian, bounds-checked byte writer/reader for bb-hitl's canonical encodings
// (request digests, signed decision messages, log records). str = u32 length + bytes.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace blackbox::hitl::detail {

class ByteWriter {
public:
    explicit ByteWriter(std::vector<std::byte>& out) noexcept : out_(out) {}
    void u8(std::uint8_t v) { out_.push_back(static_cast<std::byte>(v)); }
    void u32(std::uint32_t v) { put(v, 4); }
    void i64(std::int64_t v) { put(static_cast<std::uint64_t>(v), 8); }
    void str(std::string_view s) {
        u32(static_cast<std::uint32_t>(s.size()));
        for (const char c : s) {
            out_.push_back(static_cast<std::byte>(c));
        }
    }
    void raw(std::span<const std::byte> b) { out_.insert(out_.end(), b.begin(), b.end()); }

private:
    void put(std::uint64_t v, int width) {
        for (int i = 0; i < width; ++i) {
            out_.push_back(static_cast<std::byte>((v >> (8 * i)) & 0xFFu));
        }
    }
    std::vector<std::byte>& out_;
};

/// Any overrun makes ok() false; later reads return zeros / empty values.
class ByteReader {
public:
    explicit ByteReader(std::span<const std::byte> in) noexcept : in_(in) {}
    std::uint8_t u8() { return static_cast<std::uint8_t>(get(1)); }
    std::uint32_t u32() { return static_cast<std::uint32_t>(get(4)); }
    std::int64_t i64() { return static_cast<std::int64_t>(get(8)); }
    std::string str() {
        const std::uint32_t n = u32();
        if (!ok_ || n > remaining()) {
            ok_ = false;
            return {};
        }
        std::string s(n, '\0');
        for (std::uint32_t i = 0; i < n; ++i) {
            s[i] = static_cast<char>(in_[pos_ + i]);
        }
        pos_ += n;
        return s;
    }
    template <std::size_t N>
    void raw(std::array<std::byte, N>& out) {
        if (!ok_ || N > remaining()) {
            ok_ = false;
            return;
        }
        for (std::size_t i = 0; i < N; ++i) {
            out[i] = in_[pos_ + i];
        }
        pos_ += N;
    }
    /// A count of items each at least `min_item_bytes` long: fails if they cannot all fit.
    std::uint32_t count(std::size_t min_item_bytes) {
        const std::uint32_t n = u32();
        if (ok_ && n > remaining() / std::max<std::size_t>(min_item_bytes, 1)) {
            ok_ = false;
            return 0;
        }
        return ok_ ? n : 0;
    }
    [[nodiscard]] bool ok() const noexcept { return ok_; }
    [[nodiscard]] bool done() const noexcept { return ok_ && pos_ == in_.size(); }
    [[nodiscard]] std::size_t remaining() const noexcept { return in_.size() - pos_; }

private:
    std::uint64_t get(std::size_t width) {
        if (!ok_ || width > remaining()) {
            ok_ = false;
            return 0;
        }
        std::uint64_t v = 0;
        for (std::size_t i = 0; i < width; ++i) {
            v |= static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(in_[pos_ + i])) << (8 * i);
        }
        pos_ += width;
        return v;
    }

    std::span<const std::byte> in_;
    std::size_t pos_{0};
    bool ok_{true};
};

}  // namespace blackbox::hitl::detail
