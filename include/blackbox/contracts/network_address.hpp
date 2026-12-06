#pragma once

#include "blackbox/contracts/parsed.hpp"

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace blackbox::contracts {

enum class AddressFamily : std::uint8_t { ipv4, ipv6 };

/// An interface address with prefix length, e.g. 10.0.0.5/24 or fd00::5/64.
struct IpPrefix {
    AddressFamily family{AddressFamily::ipv4};
    std::array<std::uint8_t, 16> bytes{};  ///< Network byte order; IPv4 uses the first 4 bytes.
    std::uint8_t prefix_length{32};

    /// Canonical text: dotted quad for IPv4, RFC 5952 for IPv6, always with "/prefix".
    [[nodiscard]] std::string to_string() const;

    friend bool operator==(const IpPrefix&, const IpPrefix&) noexcept = default;
};

/// Parses "<address>[/<prefix>]". Without a prefix the address is a host route (/32 or /128).
/// IPv4 octets with leading zeros and IPv6 zone identifiers are rejected.
[[nodiscard]] Parsed<IpPrefix> parse_ip_prefix(std::string_view text);

/// RFC 1123 label: 1-63 lowercase letters, digits or '-', not starting or ending with '-'.
/// Returns an error message, or nullopt when valid.
[[nodiscard]] std::optional<std::string> check_dns_label(std::string_view text);

/// Lowercase RFC 1123 host name (dot-separated labels, at most 253 characters, no trailing dot).
/// Returns an error message, or nullopt when valid.
[[nodiscard]] std::optional<std::string> check_hostname(std::string_view text);

}  // namespace blackbox::contracts
