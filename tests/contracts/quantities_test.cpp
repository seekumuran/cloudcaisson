#include "blackbox/contracts/quantities.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <string>

namespace {

using blackbox::contracts::format_duration;
using blackbox::contracts::parse_byte_size;
using blackbox::contracts::parse_duration;
using blackbox::contracts::parse_millicores;
using namespace std::chrono_literals;

TEST(ByteSize, ParsesDecimalAndBinaryUnits) {
    EXPECT_EQ(parse_byte_size("512").value, 512u);
    EXPECT_EQ(parse_byte_size("512B").value, 512u);
    EXPECT_EQ(parse_byte_size("1KB").value, 1'000u);
    EXPECT_EQ(parse_byte_size("1KiB").value, 1'024u);
    EXPECT_EQ(parse_byte_size("16GB").value, 16'000'000'000u);
    EXPECT_EQ(parse_byte_size("16GiB").value, std::uint64_t{16} << 30u);
    EXPECT_EQ(parse_byte_size("2PiB").value, std::uint64_t{2} << 50u);
    EXPECT_EQ(parse_byte_size("18446744073709551615").value, UINT64_MAX);
}

TEST(ByteSize, ParsesExactFractions) {
    EXPECT_EQ(parse_byte_size("1.5GiB").value, std::uint64_t{3} << 29u);
    EXPECT_EQ(parse_byte_size("0.5KB").value, 500u);
    EXPECT_EQ(parse_byte_size("1.5TiB").value, 1'649'267'441'664u);
    EXPECT_EQ(parse_byte_size("1.000000000B").value, 1u);
}

TEST(ByteSize, RejectsMalformedInput) {
    struct Case {
        const char* input;
        const char* message_fragment;
    };
    const Case cases[] = {
        {"", "empty"},
        {"-1MiB", "negative"},
        {"GiB", "must start with a number"},
        {"1.5B", "whole number of bytes"},
        {"16 GiB", "whitespace"},
        {"16Gb", "did you mean 'GB'"},
        {"16EiB", "unknown byte unit 'EiB'"},
        {"1.", "expected digits after '.'"},
        {"1.0000000001GiB", "too many decimal places"},
        {"17179869184GiB", "too large"},
        {"18446744073709551616", "too large"},
    };
    for (const Case& c : cases) {
        const auto result = parse_byte_size(c.input);
        EXPECT_FALSE(result) << c.input;
        EXPECT_NE(result.error.find(c.message_fragment), std::string::npos)
            << "input '" << c.input << "' gave: " << result.error;
    }
}

TEST(Duration, ParsesCompoundDurations) {
    EXPECT_EQ(parse_duration("250ms").value, 250ms);
    EXPECT_EQ(parse_duration("10s").value, 10s);
    EXPECT_EQ(parse_duration("1h30m").value, 90min);
    EXPECT_EQ(parse_duration("2m5s").value, 125s);
    EXPECT_EQ(parse_duration("1d").value, 24h);
    EXPECT_EQ(parse_duration("1d2h3m4s5ms").value, 24h + 2h + 3min + 4s + 5ms);
    EXPECT_EQ(parse_duration("0s").value, 0ms);
}

TEST(Duration, RejectsMalformedInput) {
    struct Case {
        const char* input;
        const char* message_fragment;
    };
    const Case cases[] = {
        {"", "empty"},
        {"-1s", "negative"},
        {"1.5s", "fractional durations are not supported"},
        {"30", "missing unit"},
        {"30sec", "unknown duration unit 'sec'"},
        {"5s1m", "largest to smallest"},
        {"1m1m", "largest to smallest"},
        {"s", "expected a number"},
        {"10s ", "expected a number at ' '"},
        {"99999999999999999999ms", "too large"},
        {"9999999999999999d", "too large"},
    };
    for (const Case& c : cases) {
        const auto result = parse_duration(c.input);
        EXPECT_FALSE(result) << c.input;
        EXPECT_NE(result.error.find(c.message_fragment), std::string::npos)
            << "input '" << c.input << "' gave: " << result.error;
    }
}

TEST(Duration, FormatRoundTrips) {
    EXPECT_EQ(format_duration(0ms), "0s");
    EXPECT_EQ(format_duration(90min), "1h30m");
    EXPECT_EQ(format_duration(1500ms), "1s500ms");
    EXPECT_EQ(format_duration(-2s), "-2s");
    for (const std::chrono::milliseconds value : {1ms, 999ms, 61'000ms, 90'000'000ms, 3'601'001ms}) {
        const auto text = format_duration(value);
        EXPECT_EQ(parse_duration(text).value, value) << text;
    }
}

TEST(Millicores, ParsesCoresAndMillicores) {
    EXPECT_EQ(parse_millicores("500m").value, 500u);
    EXPECT_EQ(parse_millicores("2").value, 2000u);
    EXPECT_EQ(parse_millicores("0.25").value, 250u);
    EXPECT_EQ(parse_millicores("1.5").value, 1500u);
    EXPECT_EQ(parse_millicores("0.001").value, 1u);
}

TEST(Millicores, RejectsMalformedInput) {
    EXPECT_NE(parse_millicores("0.0001").error.find("more precise than one millicore"), std::string::npos);
    EXPECT_NE(parse_millicores("abc").error.find("invalid CPU quantity"), std::string::npos);
    EXPECT_NE(parse_millicores("1.m").error.find("invalid CPU quantity"), std::string::npos);
    EXPECT_NE(parse_millicores("2 cores").error.find("invalid CPU quantity"), std::string::npos);
    EXPECT_NE(parse_millicores("99999999999m").error.find("too large"), std::string::npos);
    EXPECT_NE(parse_millicores("").error.find("empty"), std::string::npos);
}

}  // namespace
