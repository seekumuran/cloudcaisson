#include "avro.hpp"

#include <algorithm>
#include <array>
#include <limits>
#include <random>

namespace blackbox::storage::iceberg::detail {

namespace {

constexpr std::array<std::byte, 4> kAvroMagic = {std::byte{'O'}, std::byte{'b'}, std::byte{'j'}, std::byte{1}};
constexpr std::size_t kSyncSize = 16;

std::span<const std::byte> as_bytes(std::string_view text) noexcept {
    return std::as_bytes(std::span(text.data(), text.size()));
}

}  // namespace

// ----------------------------------------------------------------------------------------------
// Encoder / decoder
// ----------------------------------------------------------------------------------------------

void AvroEncoder::write_long(std::int64_t value) {
    std::uint64_t zigzag = (static_cast<std::uint64_t>(value) << 1) ^ static_cast<std::uint64_t>(value >> 63);
    while (zigzag >= 0x80u) {
        out_.push_back(static_cast<std::byte>((zigzag & 0x7Fu) | 0x80u));
        zigzag >>= 7;
    }
    out_.push_back(static_cast<std::byte>(zigzag));
}

void AvroEncoder::write_bytes(std::span<const std::byte> value) {
    write_long(static_cast<std::int64_t>(value.size()));
    out_.insert(out_.end(), value.begin(), value.end());
}

void AvroEncoder::write_string(std::string_view value) { write_bytes(as_bytes(value)); }

std::int64_t AvroDecoder::read_long() {
    std::uint64_t value = 0;
    for (int shift = 0; shift < 64 && ok_; shift += 7) {
        if (pos_ >= in_.size()) {
            ok_ = false;
            return 0;
        }
        const auto b = static_cast<std::uint8_t>(in_[pos_++]);
        value |= static_cast<std::uint64_t>(b & 0x7Fu) << shift;
        if ((b & 0x80u) == 0) {
            return static_cast<std::int64_t>(value >> 1) ^ -static_cast<std::int64_t>(value & 1u);
        }
    }
    ok_ = false;
    return 0;
}

std::int32_t AvroDecoder::read_int() {
    const std::int64_t value = read_long();
    if (value < std::numeric_limits<std::int32_t>::min() || value > std::numeric_limits<std::int32_t>::max()) {
        ok_ = false;
        return 0;
    }
    return static_cast<std::int32_t>(value);
}

bool AvroDecoder::read_bool() {
    if (!ok_ || pos_ >= in_.size()) {
        ok_ = false;
        return false;
    }
    const auto b = static_cast<std::uint8_t>(in_[pos_++]);
    if (b > 1) {
        ok_ = false;
    }
    return b == 1;
}

std::vector<std::byte> AvroDecoder::read_bytes() {
    const std::int64_t size = read_long();
    if (!ok_ || size < 0 || static_cast<std::uint64_t>(size) > in_.size() - pos_) {
        ok_ = false;
        return {};
    }
    const auto first = in_.begin() + static_cast<std::ptrdiff_t>(pos_);
    std::vector<std::byte> out(first, first + static_cast<std::ptrdiff_t>(size));
    pos_ += static_cast<std::size_t>(size);
    return out;
}

std::string AvroDecoder::read_string() {
    const std::vector<std::byte> bytes = read_bytes();
    std::string out(bytes.size(), '\0');
    std::transform(bytes.begin(), bytes.end(), out.begin(), [](std::byte b) { return static_cast<char>(b); });
    return out;
}

std::int64_t AvroDecoder::read_union(std::int64_t branches) {
    const std::int64_t branch = read_long();
    if (branch < 0 || branch >= branches) {
        ok_ = false;
        return 0;
    }
    return branch;
}

std::int64_t AvroDecoder::read_block() {
    std::int64_t count = read_long();
    if (count < 0) {
        if (count == std::numeric_limits<std::int64_t>::min()) {
            ok_ = false;
            return 0;
        }
        count = -count;
        static_cast<void>(read_long());  // block size in bytes
    }
    // Every item takes at least one byte, so a count beyond the bytes left is corrupt.
    if (!ok_ || static_cast<std::uint64_t>(count) > in_.size() - pos_ + 1) {
        ok_ = false;
        return 0;
    }
    return count;
}

// ----------------------------------------------------------------------------------------------
// Object container files
// ----------------------------------------------------------------------------------------------

const std::string* AvroFile::value(std::string_view key) const noexcept {
    for (const auto& [k, v] : metadata) {
        if (k == key) {
            return &v;
        }
    }
    return nullptr;
}

void write_avro_file(std::string_view schema, const std::vector<std::pair<std::string, std::string>>& metadata,
                     std::span<const std::byte> data, std::int64_t count, std::vector<std::byte>& out) {
    std::array<std::byte, kSyncSize> sync{};
    std::random_device device;
    for (auto& b : sync) {
        b = static_cast<std::byte>(device() & 0xFFu);
    }
    out.insert(out.end(), kAvroMagic.begin(), kAvroMagic.end());
    AvroEncoder enc(out);
    enc.write_long(static_cast<std::int64_t>(metadata.size() + 2));
    enc.write_string("avro.schema");
    enc.write_bytes(as_bytes(schema));
    enc.write_string("avro.codec");
    enc.write_bytes(as_bytes("null"));
    for (const auto& [key, value] : metadata) {
        enc.write_string(key);
        enc.write_bytes(as_bytes(value));
    }
    enc.write_long(0);
    out.insert(out.end(), sync.begin(), sync.end());
    if (count > 0) {
        enc.write_long(count);
        enc.write_long(static_cast<std::int64_t>(data.size()));
        out.insert(out.end(), data.begin(), data.end());
        out.insert(out.end(), sync.begin(), sync.end());
    }
}

bool read_avro_file(std::span<const std::byte> file, AvroFile& out) {
    if (file.size() < kAvroMagic.size() + kSyncSize || !std::equal(kAvroMagic.begin(), kAvroMagic.end(), file.begin())) {
        return false;
    }
    AvroDecoder dec(file.subspan(kAvroMagic.size()));
    AvroFile result;
    bool have_schema = false;
    for (std::int64_t n = dec.read_block(); n > 0 && dec.ok(); n = dec.read_block()) {
        for (std::int64_t i = 0; i < n && dec.ok(); ++i) {
            const std::string key = dec.read_string();
            const std::string value = dec.read_string();
            if (key == "avro.schema") {
                result.schema = value;
                have_schema = true;
            } else if (key == "avro.codec") {
                if (value != "null") {
                    return false;  // compressed blocks are not supported
                }
            } else {
                result.metadata.emplace_back(key, value);
            }
        }
    }
    if (!dec.ok() || !have_schema) {
        return false;
    }
    std::size_t at = kAvroMagic.size() + dec.position();
    if (file.size() - at < kSyncSize) {
        return false;
    }
    const auto sync = file.subspan(at, kSyncSize);
    at += kSyncSize;
    while (at < file.size()) {
        AvroDecoder block(file.subspan(at));
        const std::int64_t count = block.read_long();
        const std::int64_t size = block.read_long();
        if (!block.ok() || count <= 0 || size < 0) {
            return false;
        }
        at += block.position();
        if (static_cast<std::uint64_t>(size) > file.size() - at ||
            file.size() - at - static_cast<std::size_t>(size) < kSyncSize) {
            return false;
        }
        const auto data = file.subspan(at, static_cast<std::size_t>(size));
        at += data.size();
        if (!std::equal(sync.begin(), sync.end(), file.begin() + static_cast<std::ptrdiff_t>(at))) {
            return false;
        }
        at += kSyncSize;
        result.data.insert(result.data.end(), data.begin(), data.end());
        if (count > std::numeric_limits<std::int64_t>::max() - result.count) {
            return false;
        }
        result.count += count;
    }
    out = std::move(result);
    return true;
}

}  // namespace blackbox::storage::iceberg::detail
