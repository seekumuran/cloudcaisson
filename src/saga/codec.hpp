#pragma once

// Internal: little-endian, bounds-checked byte writer/reader for the saga event and instance
// encodings and the SagaLog framing.
//
//   str:      u32 length, bytes
//   data:     u32 count, then { str key, str value } in key order
//   indices:  u32 count, then u32 each

#include "blackbox/saga/saga.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace blackbox::saga::detail {

class ByteWriter {
public:
    explicit ByteWriter(std::vector<std::byte>& out) noexcept : out_(out) {}
    void u8(std::uint8_t v) { out_.push_back(static_cast<std::byte>(v)); }
    void u32(std::uint32_t v) { put(v, 4); }
    void u64(std::uint64_t v) { put(v, 8); }
    void str(std::string_view s) {
        u32(static_cast<std::uint32_t>(s.size()));
        for (const char c : s) {
            out_.push_back(static_cast<std::byte>(c));
        }
    }
    void data(const SagaData& d) {
        u32(static_cast<std::uint32_t>(d.size()));
        for (const auto& [key, value] : d) {
            str(key);
            str(value);
        }
    }
    /// Fixed-size bytes, no length prefix.
    void raw(std::span<const std::byte> bytes) { out_.insert(out_.end(), bytes.begin(), bytes.end()); }
    /// u32 length, then the bytes.
    void blob(std::span<const std::byte> bytes) {
        u32(static_cast<std::uint32_t>(bytes.size()));
        raw(bytes);
    }
    void indices(const std::vector<std::uint32_t>& v) {
        u32(static_cast<std::uint32_t>(v.size()));
        for (const std::uint32_t i : v) {
            u32(i);
        }
    }

private:
    void put(std::uint64_t v, int width) {
        for (int i = 0; i < width; ++i) {
            out_.push_back(static_cast<std::byte>((v >> (8 * i)) & 0xFFu));
        }
    }
    std::vector<std::byte>& out_;
};

/// Any overrun makes ok() false; later reads return zeros / fail.
class ByteReader {
public:
    explicit ByteReader(std::span<const std::byte> in) noexcept : in_(in) {}
    std::uint8_t u8() { return static_cast<std::uint8_t>(get(1)); }
    std::uint32_t u32() { return static_cast<std::uint32_t>(get(4)); }
    std::uint64_t u64() { return get(8); }

    bool str(std::string& out) {
        const std::uint32_t n = u32();
        if (!ok_ || n > remaining()) {
            ok_ = false;
            return false;
        }
        out.resize(n);
        for (std::uint32_t i = 0; i < n; ++i) {
            out[i] = static_cast<char>(in_[pos_ + i]);
        }
        pos_ += n;
        return true;
    }
    bool data(SagaData& out) {
        const std::uint32_t n = u32();
        if (!ok_ || n > remaining() / 8) {  // each pair takes at least two length prefixes
            ok_ = false;
            return false;
        }
        out.clear();
        for (std::uint32_t i = 0; i < n; ++i) {
            std::string key;
            std::string value;
            if (!str(key) || !str(value)) {
                return false;
            }
            if (!out.empty() && !(std::prev(out.end())->first < key)) {
                ok_ = false;  // keys must be strictly increasing (canonical form)
                return false;
            }
            out.emplace_hint(out.end(), std::move(key), std::move(value));
        }
        return true;
    }
    /// Fills `out` exactly (fixed size, no prefix).
    bool raw(std::span<std::byte> out) {
        if (!ok_ || out.size() > remaining()) {
            ok_ = false;
            return false;
        }
        std::copy_n(in_.begin() + static_cast<std::ptrdiff_t>(pos_), out.size(), out.begin());
        pos_ += out.size();
        return true;
    }
    bool blob(std::vector<std::byte>& out) {
        const std::uint32_t n = u32();
        if (!ok_ || n > remaining()) {
            ok_ = false;
            return false;
        }
        out.resize(n);
        return raw(out);
    }
    bool indices(std::vector<std::uint32_t>& out) {
        const std::uint32_t n = u32();
        if (!ok_ || n > remaining() / 4) {
            ok_ = false;
            return false;
        }
        out.resize(n);
        for (std::uint32_t& i : out) {
            i = u32();
        }
        return ok_;
    }

    [[nodiscard]] bool ok() const noexcept { return ok_; }
    [[nodiscard]] bool at_end() const noexcept { return pos_ == in_.size(); }
    [[nodiscard]] std::size_t remaining() const noexcept { return in_.size() - pos_; }
    [[nodiscard]] std::size_t position() const noexcept { return pos_; }

private:
    std::uint64_t get(int width) {
        const auto w = static_cast<std::size_t>(width);
        if (!ok_ || remaining() < w) {
            ok_ = false;
            return 0;
        }
        std::uint64_t v = 0;
        for (std::size_t i = 0; i < w; ++i) {
            v |= static_cast<std::uint64_t>(in_[pos_ + i]) << (8 * i);
        }
        pos_ += w;
        return v;
    }

    std::span<const std::byte> in_;
    std::size_t pos_{0};
    bool ok_{true};
};

}  // namespace blackbox::saga::detail
