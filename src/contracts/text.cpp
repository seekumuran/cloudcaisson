#include "text.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <limits>
#include <system_error>

namespace blackbox::contracts::detail {

namespace {

constexpr unsigned char kContinuationMask = 0xC0u;
constexpr unsigned char kContinuationTag = 0x80u;

constexpr bool is_continuation(char c) noexcept {
    return (static_cast<unsigned char>(c) & kContinuationMask) == kContinuationTag;
}

constexpr char ascii_lower(char c) noexcept {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

char32_t decode_utf8(std::string_view text, std::size_t offset) noexcept {
    const auto lead = static_cast<unsigned char>(text[offset]);
    std::size_t length = 1;
    char32_t code_point = lead;
    if ((lead & 0xE0u) == 0xC0u) {
        length = 2;
        code_point = static_cast<char32_t>(lead & 0x1Fu);
    } else if ((lead & 0xF0u) == 0xE0u) {
        length = 3;
        code_point = static_cast<char32_t>(lead & 0x0Fu);
    } else if ((lead & 0xF8u) == 0xF0u) {
        length = 4;
        code_point = static_cast<char32_t>(lead & 0x07u);
    } else {
        return code_point;
    }
    if (text.size() - offset < length) {
        return lead;
    }
    for (std::size_t i = 1; i < length; ++i) {
        const auto byte = static_cast<unsigned char>(text[offset + i]);
        code_point = (code_point << 6u) | static_cast<char32_t>(byte & 0x3Fu);
    }
    return code_point;
}

std::string format_code_point(char32_t code_point) {
    constexpr std::string_view kHex = "0123456789ABCDEF";
    std::string digits;
    auto value = static_cast<std::uint32_t>(code_point);
    while (value != 0 || digits.size() < 4) {
        digits.insert(digits.begin(), kHex[value & 0xFu]);
        value >>= 4u;
    }
    return "U+" + digits;
}

}  // namespace

bool has_bom(std::string_view text) noexcept {
    return text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xEFu &&
           static_cast<unsigned char>(text[1]) == 0xBBu && static_cast<unsigned char>(text[2]) == 0xBFu;
}

LineIndex::LineIndex(std::string_view text) : text_(text) {
    std::size_t start = 0;
    std::size_t i = 0;
    while (i < text.size()) {
        const char c = text[i];
        if (c == '\n' || c == '\r') {
            starts_.push_back(start);
            ends_.push_back(i);
            if (c == '\r' && i + 1 < text.size() && text[i + 1] == '\n') {
                ++i;
            }
            ++i;
            start = i;
        } else {
            ++i;
        }
    }
    starts_.push_back(start);
    ends_.push_back(text.size());
}

std::size_t LineIndex::line_begin(std::size_t line) const noexcept {
    if (line == 0 && has_bom(text_)) {
        return 3;
    }
    return starts_[line];
}

std::string_view LineIndex::line_text(std::size_t line) const noexcept {
    const std::size_t begin = line_begin(line);
    return text_.substr(begin, ends_[line] - begin);
}

std::size_t LineIndex::line_of(std::size_t offset) const noexcept {
    const auto it = std::upper_bound(starts_.begin(), starts_.end(), offset);
    return static_cast<std::size_t>(it - starts_.begin()) - 1;
}

SourceLocation LineIndex::locate(std::size_t offset) const noexcept {
    offset = std::min(offset, text_.size());
    const std::size_t line = line_of(offset);
    const std::size_t begin = line_begin(line);
    std::uint32_t column = 1;
    for (std::size_t i = begin; i < offset; ++i) {
        if (!is_continuation(text_[i])) {
            ++column;
        }
    }
    return SourceLocation{static_cast<std::uint32_t>(line + 1), column, offset};
}

std::optional<std::size_t> find_invalid_utf8(std::string_view text) noexcept {
    std::size_t i = 0;
    while (i < text.size()) {
        const auto lead = static_cast<unsigned char>(text[i]);
        if (lead < 0x80u) {
            ++i;
            continue;
        }
        std::size_t length = 0;
        char32_t code_point = 0;
        char32_t minimum = 0;
        if ((lead & 0xE0u) == 0xC0u) {
            length = 2;
            code_point = static_cast<char32_t>(lead & 0x1Fu);
            minimum = 0x80;
        } else if ((lead & 0xF0u) == 0xE0u) {
            length = 3;
            code_point = static_cast<char32_t>(lead & 0x0Fu);
            minimum = 0x800;
        } else if ((lead & 0xF8u) == 0xF0u) {
            length = 4;
            code_point = static_cast<char32_t>(lead & 0x07u);
            minimum = 0x10000;
        } else {
            return i;
        }
        if (text.size() - i < length) {
            return i;
        }
        for (std::size_t k = 1; k < length; ++k) {
            const auto byte = static_cast<unsigned char>(text[i + k]);
            if ((byte & kContinuationMask) != kContinuationTag) {
                return i;
            }
            code_point = (code_point << 6u) | static_cast<char32_t>(byte & 0x3Fu);
        }
        if (code_point < minimum || code_point > 0x10FFFF || (code_point >= 0xD800 && code_point <= 0xDFFF)) {
            return i;
        }
        i += length;
    }
    return std::nullopt;
}

void append_utf8(std::string& out, char32_t code_point) {
    const auto cp = static_cast<std::uint32_t>(code_point);
    if (cp < 0x80u) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800u) {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6u)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp < 0x10000u) {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12u)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6u) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else {
        out.push_back(static_cast<char>(0xF0u | (cp >> 18u)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12u) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6u) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

std::string describe_char(std::string_view text, std::size_t offset) {
    if (offset >= text.size()) {
        return "end of input";
    }
    const auto c = static_cast<unsigned char>(text[offset]);
    if (c == '\n' || c == '\r') {
        return "line break";
    }
    if (c == '\t') {
        return "tab";
    }
    if (c >= 0x20u && c < 0x7Fu) {
        return std::string("'") + static_cast<char>(c) + "'";
    }
    return format_code_point(decode_utf8(text, offset));
}

std::optional<std::int64_t> parse_int64(std::string_view text) noexcept {
    bool negative = false;
    if (!text.empty() && (text.front() == '+' || text.front() == '-')) {
        negative = text.front() == '-';
        text.remove_prefix(1);
    }
    if (text.empty()) {
        return std::nullopt;
    }
    std::uint64_t magnitude = 0;
    const char* const last = text.data() + text.size();
    const auto [ptr, ec] = std::from_chars(text.data(), last, magnitude);
    if (ec != std::errc{} || ptr != last) {
        return std::nullopt;
    }
    constexpr auto kMax = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
    if (negative) {
        if (magnitude > kMax + 1) {
            return std::nullopt;
        }
        if (magnitude == kMax + 1) {
            return std::numeric_limits<std::int64_t>::min();
        }
        return -static_cast<std::int64_t>(magnitude);
    }
    if (magnitude > kMax) {
        return std::nullopt;
    }
    return static_cast<std::int64_t>(magnitude);
}

std::optional<double> parse_double(std::string_view text) noexcept {
    if (!text.empty() && text.front() == '+') {
        text.remove_prefix(1);
    }
    if (text.empty()) {
        return std::nullopt;
    }
    double value = 0.0;
    const char* const last = text.data() + text.size();
    const auto [ptr, ec] = std::from_chars(text.data(), last, value);
    if (ec != std::errc{} || ptr != last) {
        return std::nullopt;
    }
    return value;
}

std::string format_double(double value) {
    std::array<char, 64> buffer{};
    const auto [ptr, ec] = std::to_chars(buffer.data(), buffer.data() + buffer.size(), value);
    if (ec != std::errc{}) {
        return "<unrepresentable>";
    }
    return std::string(buffer.data(), ptr);
}

std::size_t edit_distance(std::string_view a, std::string_view b) {
    std::vector<std::size_t> previous(b.size() + 1);
    std::vector<std::size_t> current(b.size() + 1);
    for (std::size_t j = 0; j <= b.size(); ++j) {
        previous[j] = j;
    }
    for (std::size_t i = 1; i <= a.size(); ++i) {
        current[0] = i;
        for (std::size_t j = 1; j <= b.size(); ++j) {
            const std::size_t cost = ascii_lower(a[i - 1]) == ascii_lower(b[j - 1]) ? 0 : 1;
            current[j] = std::min({previous[j] + 1, current[j - 1] + 1, previous[j - 1] + cost});
        }
        std::swap(previous, current);
    }
    return previous[b.size()];
}

std::optional<std::string_view> closest_match(std::string_view word, std::span<const std::string_view> candidates) {
    const std::size_t threshold = std::max<std::size_t>(2, word.size() / 3);
    std::optional<std::string_view> best;
    std::size_t best_distance = std::numeric_limits<std::size_t>::max();
    for (const std::string_view candidate : candidates) {
        const std::size_t distance = edit_distance(word, candidate);
        if (distance < best_distance) {
            best_distance = distance;
            best = candidate;
        }
    }
    if (best && best_distance <= threshold && best_distance < best->size()) {
        return best;
    }
    return std::nullopt;
}

}  // namespace blackbox::contracts::detail
