#include "blackbox/contracts/network_address.hpp"

#include "text.hpp"

#include <array>
#include <charconv>
#include <cstddef>
#include <system_error>
#include <vector>

namespace blackbox::contracts {

namespace {

constexpr bool is_digit(char c) noexcept { return c >= '0' && c <= '9'; }
constexpr bool is_hex(char c) noexcept {
    return is_digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

unsigned hex_value(char c) noexcept {
    if (is_digit(c)) {
        return static_cast<unsigned>(c - '0');
    }
    if (c >= 'a' && c <= 'f') {
        return static_cast<unsigned>(c - 'a' + 10);
    }
    return static_cast<unsigned>(c - 'A' + 10);
}

std::string in_quotes(std::string_view text) {
    return "'" + std::string(text) + "'";
}

// Parses a dotted-quad IPv4 address into bytes[0..3]. Returns an error message on failure.
std::optional<std::string> parse_ipv4(std::string_view text, std::array<std::uint8_t, 16>& bytes) {
    std::size_t part = 0;
    std::size_t pos = 0;
    while (true) {
        if (part == 4) {
            return "IPv4 address has more than 4 octets";
        }
        const std::size_t start = pos;
        unsigned value = 0;
        while (pos < text.size() && is_digit(text[pos])) {
            if (pos - start == 3) {
                return "IPv4 octet " + in_quotes(text.substr(start)) + " has too many digits";
            }
            value = value * 10 + static_cast<unsigned>(text[pos] - '0');
            ++pos;
        }
        const std::size_t length = pos - start;
        if (length == 0) {
            if (pos < text.size()) {
                return "unexpected " + detail::describe_char(text, pos) + " in IPv4 address";
            }
            return "IPv4 address has an empty octet";
        }
        if (length > 1 && text[start] == '0') {
            return "IPv4 octet " + in_quotes(text.substr(start, length)) + " has a leading zero";
        }
        if (value > 255) {
            return "IPv4 octet " + std::to_string(value) + " is greater than 255";
        }
        bytes[part] = static_cast<std::uint8_t>(value);
        ++part;
        if (pos == text.size()) {
            break;
        }
        if (text[pos] != '.') {
            return "unexpected " + detail::describe_char(text, pos) + " in IPv4 address";
        }
        ++pos;
    }
    if (part != 4) {
        return "IPv4 address must have exactly 4 octets";
    }
    return std::nullopt;
}

// Parses colon-separated hex groups; the last group may be an embedded IPv4 address.
std::optional<std::string> parse_ipv6_groups(std::string_view text, bool allow_ipv4_tail,
                                             std::vector<std::uint16_t>& groups) {
    if (text.empty()) {
        return std::nullopt;
    }
    std::size_t pos = 0;
    while (true) {
        const std::size_t next = text.find(':', pos);
        const std::string_view group = text.substr(pos, next == std::string_view::npos ? std::string_view::npos : next - pos);
        if (next == std::string_view::npos && allow_ipv4_tail && group.find('.') != std::string_view::npos) {
            std::array<std::uint8_t, 16> v4{};
            if (auto error = parse_ipv4(group, v4)) {
                return "invalid embedded IPv4 address: " + *error;
            }
            groups.push_back(static_cast<std::uint16_t>((v4[0] << 8u) | v4[1]));
            groups.push_back(static_cast<std::uint16_t>((v4[2] << 8u) | v4[3]));
            return std::nullopt;
        }
        if (group.empty()) {
            return std::string("IPv6 address has an empty group (use '::' to compress zeros)");
        }
        if (group.size() > 4) {
            return "IPv6 group " + in_quotes(group) + " has more than 4 hexadecimal digits";
        }
        unsigned value = 0;
        for (std::size_t i = 0; i < group.size(); ++i) {
            if (!is_hex(group[i])) {
                return "unexpected " + detail::describe_char(group, i) + " in IPv6 address";
            }
            value = (value << 4u) | hex_value(group[i]);
        }
        groups.push_back(static_cast<std::uint16_t>(value));
        if (next == std::string_view::npos) {
            return std::nullopt;
        }
        pos = next + 1;
    }
}

std::optional<std::string> parse_ipv6(std::string_view text, std::array<std::uint8_t, 16>& bytes) {
    if (text.find('%') != std::string_view::npos) {
        return std::string("IPv6 zone identifiers ('%...') are not supported");
    }
    std::vector<std::uint16_t> head;
    std::vector<std::uint16_t> tail;
    const std::size_t compression = text.find("::");
    if (compression == std::string_view::npos) {
        if (auto error = parse_ipv6_groups(text, true, head)) {
            return error;
        }
        if (head.size() != 8) {
            return std::string("IPv6 address must have 8 groups, or use '::' to compress zeros");
        }
    } else {
        if (text.find("::", compression + 1) != std::string_view::npos) {
            return std::string("'::' may appear only once in an IPv6 address");
        }
        if (auto error = parse_ipv6_groups(text.substr(0, compression), false, head)) {
            return error;
        }
        if (auto error = parse_ipv6_groups(text.substr(compression + 2), true, tail)) {
            return error;
        }
        if (head.size() + tail.size() > 7) {
            return std::string("IPv6 address has too many groups for '::' compression");
        }
    }
    std::array<std::uint16_t, 8> groups{};
    for (std::size_t i = 0; i < head.size(); ++i) {
        groups[i] = head[i];
    }
    for (std::size_t i = 0; i < tail.size(); ++i) {
        groups[8 - tail.size() + i] = tail[i];
    }
    for (std::size_t i = 0; i < 8; ++i) {
        bytes[2 * i] = static_cast<std::uint8_t>(groups[i] >> 8u);
        bytes[2 * i + 1] = static_cast<std::uint8_t>(groups[i] & 0xFFu);
    }
    return std::nullopt;
}

std::string hex_group(std::uint16_t value) {
    std::array<char, 8> buffer{};
    const auto [ptr, ec] = std::to_chars(buffer.data(), buffer.data() + buffer.size(), value, 16);
    return ec == std::errc{} ? std::string(buffer.data(), ptr) : std::string("0");
}

}  // namespace

std::string IpPrefix::to_string() const {
    std::string out;
    if (family == AddressFamily::ipv4) {
        for (std::size_t i = 0; i < 4; ++i) {
            if (i > 0) {
                out += '.';
            }
            out += std::to_string(bytes[i]);
        }
    } else {
        std::array<std::uint16_t, 8> groups{};
        for (std::size_t i = 0; i < 8; ++i) {
            groups[i] = static_cast<std::uint16_t>((bytes[2 * i] << 8u) | bytes[2 * i + 1]);
        }
        // RFC 5952: compress the longest run (first on ties) of two or more zero groups.
        std::size_t best_start = 8;
        std::size_t best_length = 0;
        for (std::size_t i = 0; i < 8;) {
            if (groups[i] != 0) {
                ++i;
                continue;
            }
            std::size_t j = i;
            while (j < 8 && groups[j] == 0) {
                ++j;
            }
            if (j - i > best_length) {
                best_start = i;
                best_length = j - i;
            }
            i = j;
        }
        if (best_length < 2) {
            best_start = 8;
        }
        for (std::size_t i = 0; i < 8;) {
            if (i == best_start) {
                out += "::";
                i += best_length;
                continue;
            }
            if (!out.empty() && out.back() != ':') {
                out += ':';
            }
            out += hex_group(groups[i]);
            ++i;
        }
    }
    out += '/';
    out += std::to_string(prefix_length);
    return out;
}

Parsed<IpPrefix> parse_ip_prefix(std::string_view text) {
    using Result = Parsed<IpPrefix>;
    if (text.empty()) {
        return Result::failure("IP address is empty");
    }
    const std::size_t slash = text.find('/');
    const std::string_view address = text.substr(0, slash);
    IpPrefix prefix;
    unsigned max_prefix = 32;
    std::optional<std::string> error;
    if (address.find(':') != std::string_view::npos) {
        prefix.family = AddressFamily::ipv6;
        max_prefix = 128;
        error = parse_ipv6(address, prefix.bytes);
    } else {
        error = parse_ipv4(address, prefix.bytes);
    }
    const std::string family = prefix.family == AddressFamily::ipv4 ? "IPv4" : "IPv6";
    if (error) {
        return Result::failure("invalid " + family + " address " + in_quotes(text) + ": " + *error);
    }
    if (slash == std::string_view::npos) {
        prefix.prefix_length = static_cast<std::uint8_t>(max_prefix);
        return Result::success(prefix);
    }
    const std::string_view digits = text.substr(slash + 1);
    bool numeric = !digits.empty() && digits.size() <= 3;
    for (const char c : digits) {
        numeric = numeric && is_digit(c);
    }
    if (!numeric || (digits.size() > 1 && digits.front() == '0')) {
        return Result::failure("invalid prefix length " + in_quotes(digits) + " in " + in_quotes(text) +
                               "; expected a number from 0 to " + std::to_string(max_prefix));
    }
    unsigned length = 0;
    for (const char c : digits) {
        length = length * 10 + static_cast<unsigned>(c - '0');
    }
    if (length > max_prefix) {
        return Result::failure("prefix length /" + std::to_string(length) + " exceeds " + std::to_string(max_prefix) +
                               " for " + family + " address " + in_quotes(text));
    }
    prefix.prefix_length = static_cast<std::uint8_t>(length);
    return Result::success(prefix);
}

std::optional<std::string> check_dns_label(std::string_view text) {
    if (text.empty()) {
        return std::string("must not be empty");
    }
    if (text.size() > 63) {
        return "must be at most 63 characters (got " + std::to_string(text.size()) + ")";
    }
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (c >= 'A' && c <= 'Z') {
            return "must be lowercase (" + detail::describe_char(text, i) + " is uppercase)";
        }
        if (!((c >= 'a' && c <= 'z') || is_digit(c) || c == '-')) {
            return "contains invalid character " + detail::describe_char(text, i) +
                   "; only lowercase letters, digits and '-' are allowed";
        }
    }
    if (text.front() == '-' || text.back() == '-') {
        return std::string("must start and end with a letter or digit");
    }
    return std::nullopt;
}

std::optional<std::string> check_hostname(std::string_view text) {
    if (text.empty()) {
        return std::string("must not be empty");
    }
    if (text.size() > 253) {
        return "must be at most 253 characters (got " + std::to_string(text.size()) + ")";
    }
    if (text.back() == '.') {
        return std::string("must not end with '.'");
    }
    std::array<std::uint8_t, 16> ignored{};
    if (!parse_ipv4(text, ignored) || text.find(':') != std::string_view::npos) {
        return std::string("must be a DNS name, not an IP address (list addresses under 'addresses')");
    }
    std::size_t pos = 0;
    while (true) {
        const std::size_t dot = text.find('.', pos);
        const std::string_view label = text.substr(pos, dot == std::string_view::npos ? std::string_view::npos : dot - pos);
        if (auto error = check_dns_label(label)) {
            return "label " + in_quotes(label) + " " + *error;
        }
        if (dot == std::string_view::npos) {
            return std::nullopt;
        }
        pos = dot + 1;
    }
}

}  // namespace blackbox::contracts
