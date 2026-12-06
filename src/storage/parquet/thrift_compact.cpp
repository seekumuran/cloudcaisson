#include "thrift_compact.hpp"

#include <limits>

namespace blackbox::storage::parquet::detail {

// ----------------------------------------------------------------------------------------------
// Writer
// ----------------------------------------------------------------------------------------------

void CompactWriter::varint(std::uint64_t value) {
    while (value >= 0x80u) {
        out_.push_back(static_cast<std::byte>((value & 0x7Fu) | 0x80u));
        value >>= 7;
    }
    out_.push_back(static_cast<std::byte>(value));
}

void CompactWriter::zigzag(std::int64_t value) {
    const auto bits = static_cast<std::uint64_t>(value);
    varint((bits << 1) ^ static_cast<std::uint64_t>(value >> 63));
}

void CompactWriter::begin_struct() {
    stack_.push_back(last_id_);
    last_id_ = 0;
}

void CompactWriter::end_struct() {
    out_.push_back(std::byte{0});
    last_id_ = stack_.back();
    stack_.pop_back();
}

void CompactWriter::field_header(std::int16_t id, CType type) {
    const int delta = id - last_id_;
    if (delta > 0 && delta <= 15) {
        out_.push_back(static_cast<std::byte>((delta << 4) | static_cast<int>(type)));
    } else {
        out_.push_back(static_cast<std::byte>(type));
        zigzag(id);
    }
    last_id_ = id;
}

void CompactWriter::field_i32(std::int16_t id, std::int32_t value) {
    field_header(id, CType::i32);
    zigzag(value);
}

void CompactWriter::field_i64(std::int16_t id, std::int64_t value) {
    field_header(id, CType::i64);
    zigzag(value);
}

void CompactWriter::field_bool(std::int16_t id, bool value) {
    field_header(id, value ? CType::bool_true : CType::bool_false);
}

void CompactWriter::field_binary(std::int16_t id, std::span<const std::byte> value) {
    field_header(id, CType::binary);
    varint(value.size());
    out_.insert(out_.end(), value.begin(), value.end());
}

void CompactWriter::field_string(std::int16_t id, std::string_view value) {
    field_binary(id, std::as_bytes(std::span(value.data(), value.size())));
}

void CompactWriter::field_struct(std::int16_t id) {
    field_header(id, CType::structure);
    begin_struct();
}

void CompactWriter::field_list(std::int16_t id, CType element, std::size_t size) {
    field_header(id, CType::list);
    if (size < 15) {
        out_.push_back(static_cast<std::byte>((size << 4) | static_cast<std::size_t>(element)));
    } else {
        out_.push_back(static_cast<std::byte>(0xF0u | static_cast<unsigned>(element)));
        varint(size);
    }
}

void CompactWriter::list_i32(std::int32_t value) { zigzag(value); }

void CompactWriter::list_string(std::string_view value) {
    varint(value.size());
    const auto bytes = std::as_bytes(std::span(value.data(), value.size()));
    out_.insert(out_.end(), bytes.begin(), bytes.end());
}

// ----------------------------------------------------------------------------------------------
// Reader
// ----------------------------------------------------------------------------------------------

std::uint8_t CompactReader::byte() {
    if (!ok_ || pos_ >= in_.size()) {
        ok_ = false;
        return 0;
    }
    return static_cast<std::uint8_t>(in_[pos_++]);
}

std::uint64_t CompactReader::varint() {
    std::uint64_t value = 0;
    for (int shift = 0; shift < 64; shift += 7) {
        const std::uint8_t b = byte();
        if (!ok_) {
            return 0;
        }
        value |= static_cast<std::uint64_t>(b & 0x7Fu) << shift;
        if ((b & 0x80u) == 0) {
            return value;
        }
    }
    ok_ = false;  // more than 10 bytes
    return 0;
}

std::int64_t CompactReader::zigzag() {
    const std::uint64_t raw = varint();
    return static_cast<std::int64_t>(raw >> 1) ^ -static_cast<std::int64_t>(raw & 1u);
}

void CompactReader::begin_struct() {
    if (stack_.size() >= static_cast<std::size_t>(kMaxDepth)) {
        ok_ = false;
        return;
    }
    stack_.push_back(last_id_);
    last_id_ = 0;
}

void CompactReader::end_struct() {
    if (stack_.empty()) {
        ok_ = false;
        return;
    }
    last_id_ = stack_.back();
    stack_.pop_back();
}

bool CompactReader::next_field(CType& type, std::int16_t& id) {
    const std::uint8_t header = byte();
    if (!ok_ || header == 0) {
        return false;
    }
    const std::uint8_t raw_type = header & 0x0Fu;
    if (raw_type > static_cast<std::uint8_t>(CType::structure)) {
        ok_ = false;
        return false;
    }
    type = static_cast<CType>(raw_type);
    const unsigned delta = header >> 4;
    if (delta != 0) {
        id = static_cast<std::int16_t>(last_id_ + static_cast<int>(delta));
    } else {
        const std::int64_t wide = zigzag();
        if (wide < std::numeric_limits<std::int16_t>::min() || wide > std::numeric_limits<std::int16_t>::max()) {
            ok_ = false;
            return false;
        }
        id = static_cast<std::int16_t>(wide);
    }
    last_id_ = id;
    bool_value_ = type == CType::bool_true;
    return ok_;
}

std::int32_t CompactReader::read_i32() {
    const std::int64_t value = zigzag();
    if (value < std::numeric_limits<std::int32_t>::min() || value > std::numeric_limits<std::int32_t>::max()) {
        ok_ = false;
        return 0;
    }
    return static_cast<std::int32_t>(value);
}

std::int64_t CompactReader::read_i64() { return zigzag(); }

std::vector<std::byte> CompactReader::read_binary() {
    const std::uint64_t size = varint();
    if (!ok_ || size > in_.size() - pos_) {
        ok_ = false;
        return {};
    }
    const auto first = in_.begin() + static_cast<std::ptrdiff_t>(pos_);
    std::vector<std::byte> out(first, first + static_cast<std::ptrdiff_t>(size));
    pos_ += static_cast<std::size_t>(size);
    return out;
}

std::string CompactReader::read_string() {
    const std::vector<std::byte> bytes = read_binary();
    std::string out(bytes.size(), '\0');
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        out[i] = static_cast<char>(bytes[i]);
    }
    return out;
}

void CompactReader::read_list(CType& element, std::size_t& size) {
    const std::uint8_t header = byte();
    const std::uint8_t raw_type = header & 0x0Fu;
    if (!ok_ || raw_type > static_cast<std::uint8_t>(CType::structure)) {
        ok_ = false;
        size = 0;
        return;
    }
    element = static_cast<CType>(raw_type);
    std::uint64_t count = header >> 4;
    if (count == 15) {
        count = varint();
    }
    // Every element takes at least one byte, except booleans packed... which also take one.
    if (!ok_ || count > in_.size() - pos_) {
        ok_ = false;
        size = 0;
        return;
    }
    size = static_cast<std::size_t>(count);
}

void CompactReader::skip(CType type) { skip_depth(type, 0); }

void CompactReader::skip_depth(CType type, int depth) {
    if (depth > kMaxDepth) {
        ok_ = false;
        return;
    }
    switch (type) {
        case CType::bool_true:
        case CType::bool_false:
            return;  // the value is in the field header
        case CType::byte:
            static_cast<void>(byte());
            return;
        case CType::i16:
        case CType::i32:
        case CType::i64:
            static_cast<void>(varint());
            return;
        case CType::dbl:
            for (int i = 0; i < 8; ++i) {
                static_cast<void>(byte());
            }
            return;
        case CType::binary:
            static_cast<void>(read_binary());
            return;
        case CType::list:
        case CType::set: {
            CType element = CType::stop;
            std::size_t size = 0;
            read_list(element, size);
            for (std::size_t i = 0; i < size && ok_; ++i) {
                if (element == CType::bool_true || element == CType::bool_false) {
                    static_cast<void>(byte());  // list booleans are one byte each
                } else {
                    skip_depth(element, depth + 1);
                }
            }
            return;
        }
        case CType::map: {
            const std::uint64_t size = varint();
            if (size == 0) {
                return;
            }
            const std::uint8_t types = byte();
            if (!ok_ || size > in_.size() - pos_) {
                ok_ = false;
                return;
            }
            const auto key = static_cast<CType>(types >> 4);
            const auto value = static_cast<CType>(types & 0x0Fu);
            const auto skip_element = [&](CType element) {
                if (element == CType::bool_true || element == CType::bool_false) {
                    static_cast<void>(byte());  // container booleans are one byte each
                } else {
                    skip_depth(element, depth + 1);
                }
            };
            for (std::uint64_t i = 0; i < size && ok_; ++i) {
                skip_element(key);
                skip_element(value);
            }
            return;
        }
        case CType::structure: {
            begin_struct();
            CType field = CType::stop;
            std::int16_t id = 0;
            while (ok_ && next_field(field, id)) {
                skip_depth(field, depth + 1);
            }
            end_struct();
            return;
        }
        case CType::stop:
            ok_ = false;
            return;
    }
    ok_ = false;
}

}  // namespace blackbox::storage::parquet::detail
