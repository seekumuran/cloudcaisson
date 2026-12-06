#include "blackbox/contracts/network_address.hpp"

#include <gtest/gtest.h>

#include <string>

namespace {

using blackbox::contracts::AddressFamily;
using blackbox::contracts::check_dns_label;
using blackbox::contracts::check_hostname;
using blackbox::contracts::parse_ip_prefix;

std::string canonical(const char* text) {
    const auto parsed = parse_ip_prefix(text);
    EXPECT_TRUE(parsed) << text << ": " << parsed.error;
    return parsed ? parsed.value->to_string() : std::string();
}

TEST(IpPrefix, ParsesIpv4) {
    const auto parsed = parse_ip_prefix("10.0.0.5/24");
    ASSERT_TRUE(parsed) << parsed.error;
    EXPECT_EQ(parsed.value->family, AddressFamily::ipv4);
    EXPECT_EQ(parsed.value->bytes[0], 10);
    EXPECT_EQ(parsed.value->bytes[3], 5);
    EXPECT_EQ(parsed.value->prefix_length, 24);
    EXPECT_EQ(canonical("10.0.0.5"), "10.0.0.5/32");
    EXPECT_EQ(canonical("0.0.0.0/0"), "0.0.0.0/0");
    EXPECT_EQ(canonical("255.255.255.255/32"), "255.255.255.255/32");
}

TEST(IpPrefix, ParsesIpv6Canonically) {
    EXPECT_EQ(canonical("fd00::5/64"), "fd00::5/64");
    EXPECT_EQ(canonical("2001:0DB8:0000:0000:0000:0000:0000:0001"), "2001:db8::1/128");
    EXPECT_EQ(canonical("::"), "::/128");
    EXPECT_EQ(canonical("::1"), "::1/128");
    EXPECT_EQ(canonical("1::"), "1::/128");
    EXPECT_EQ(canonical("::ffff:192.0.2.1"), "::ffff:c000:201/128");
    EXPECT_EQ(canonical("1:0:0:1:0:0:0:1"), "1:0:0:1::1/128");      // longest zero run wins
    EXPECT_EQ(canonical("1:0:0:1:1:0:0:1"), "1::1:1:0:0:1/128");     // first run wins ties
    EXPECT_EQ(canonical("2001:db8:0:1:1:1:1:1"), "2001:db8:0:1:1:1:1:1/128");  // single zero not compressed
}

TEST(IpPrefix, RejectsMalformedAddresses) {
    struct Case {
        const char* input;
        const char* message_fragment;
    };
    const Case cases[] = {
        {"", "empty"},
        {"10.0.0.256", "greater than 255"},
        {"10.0.0", "exactly 4 octets"},
        {"1.2.3.4.5", "more than 4 octets"},
        {"010.0.0.1", "leading zero"},
        {"10.0.0.1/33", "exceeds 32"},
        {"10.0.0.1/", "invalid prefix length"},
        {"10.0.0.1/08", "invalid prefix length"},
        {"10.0.0.x", "unexpected 'x'"},
        {"1::2::3", "only once"},
        {"fe80::1%eth0", "zone identifiers"},
        {"12345::", "more than 4 hexadecimal digits"},
        {"1:2:3:4:5:6:7", "must have 8 groups"},
        {"1:2:3:4:5:6:7::8", "too many groups"},
        {"gggg::", "unexpected 'g'"},
        {"::1/129", "exceeds 128"},
        {":1::2", "empty group"},
        {"::ffff:1.2.3.999", "embedded IPv4"},
    };
    for (const Case& c : cases) {
        const auto parsed = parse_ip_prefix(c.input);
        EXPECT_FALSE(parsed) << c.input;
        EXPECT_NE(parsed.error.find(c.message_fragment), std::string::npos)
            << "input '" << c.input << "' gave: " << parsed.error;
    }
}

TEST(DnsNames, ValidatesLabels) {
    EXPECT_FALSE(check_dns_label("web-1"));
    EXPECT_FALSE(check_dns_label("a"));
    EXPECT_FALSE(check_dns_label(std::string(63, 'a')));
    EXPECT_TRUE(check_dns_label(""));
    EXPECT_TRUE(check_dns_label(std::string(64, 'a')));
    EXPECT_NE(check_dns_label("Web")->find("lowercase"), std::string::npos);
    EXPECT_NE(check_dns_label("web_1")->find("invalid character '_'"), std::string::npos);
    EXPECT_NE(check_dns_label("-web")->find("start and end"), std::string::npos);
}

TEST(DnsNames, ValidatesHostnames) {
    EXPECT_FALSE(check_hostname("gateway.ml.internal"));
    EXPECT_FALSE(check_hostname("localhost"));
    EXPECT_NE(check_hostname("gateway..internal")->find("label ''"), std::string::npos);
    EXPECT_NE(check_hostname("gateway.internal.")->find("must not end with '.'"), std::string::npos);
    EXPECT_NE(check_hostname("10.0.0.1")->find("not an IP address"), std::string::npos);
    EXPECT_NE(check_hostname("::1")->find("not an IP address"), std::string::npos);
    EXPECT_NE(check_hostname("Gateway.internal")->find("lowercase"), std::string::npos);
    EXPECT_TRUE(check_hostname(std::string(254, 'a')));
}

}  // namespace
