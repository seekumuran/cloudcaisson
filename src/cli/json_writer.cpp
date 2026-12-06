#include "json_writer.hpp"

#include <array>
#include <charconv>
#include <string>
#include <system_error>

namespace blackbox::cli {

JsonWriter& JsonWriter::begin_object() {
    open('{', true);
    return *this;
}

JsonWriter& JsonWriter::end_object() {
    close('}');
    return *this;
}

JsonWriter& JsonWriter::begin_array() {
    open('[', false);
    return *this;
}

JsonWriter& JsonWriter::end_array() {
    close(']');
    return *this;
}

JsonWriter& JsonWriter::key(std::string_view name) {
    prepare_value();
    write_escaped(name);
    out_ << ": ";
    after_key_ = true;
    return *this;
}

JsonWriter& JsonWriter::string(std::string_view value) {
    prepare_value();
    write_escaped(value);
    return *this;
}

JsonWriter& JsonWriter::number(std::uint64_t value) {
    prepare_value();
    out_ << value;
    return *this;
}

JsonWriter& JsonWriter::real(double value) {
    prepare_value();
    std::array<char, 64> buffer{};
    const auto [ptr, ec] = std::to_chars(buffer.data(), buffer.data() + buffer.size(), value);
    if (ec != std::errc{}) {
        out_ << "null";
    } else {
        out_ << std::string_view(buffer.data(), static_cast<std::size_t>(ptr - buffer.data()));
    }
    return *this;
}

JsonWriter& JsonWriter::boolean(bool value) {
    prepare_value();
    out_ << (value ? "true" : "false");
    return *this;
}

JsonWriter& JsonWriter::null() {
    prepare_value();
    out_ << "null";
    return *this;
}

void JsonWriter::finish() {
    out_ << '\n';
}

void JsonWriter::prepare_value() {
    if (after_key_) {
        after_key_ = false;
        return;
    }
    if (frames_.empty()) {
        return;
    }
    if (frames_.back().count++ > 0) {
        out_ << ',';
    }
    out_ << '\n';
    indent();
}

void JsonWriter::open(char bracket, bool object) {
    prepare_value();
    out_ << bracket;
    frames_.push_back(Frame{object, 0});
}

void JsonWriter::close(char bracket) {
    const Frame frame = frames_.back();
    frames_.pop_back();
    if (frame.count > 0) {
        out_ << '\n';
        indent();
    }
    out_ << bracket;
}

void JsonWriter::indent() {
    for (std::size_t i = 0; i < frames_.size(); ++i) {
        out_ << "  ";
    }
}

void JsonWriter::write_escaped(std::string_view text) {
    static constexpr std::string_view kHex = "0123456789abcdef";
    out_ << '"';
    for (const char c : text) {
        const auto byte = static_cast<unsigned char>(c);
        switch (c) {
            case '"':
                out_ << "\\\"";
                break;
            case '\\':
                out_ << "\\\\";
                break;
            case '\b':
                out_ << "\\b";
                break;
            case '\f':
                out_ << "\\f";
                break;
            case '\n':
                out_ << "\\n";
                break;
            case '\r':
                out_ << "\\r";
                break;
            case '\t':
                out_ << "\\t";
                break;
            default:
                if (byte < 0x20u) {
                    out_ << "\\u00" << kHex[byte >> 4u] << kHex[byte & 0xFu];
                } else {
                    out_ << c;
                }
        }
    }
    out_ << '"';
}

}  // namespace blackbox::cli
