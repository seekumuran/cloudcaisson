#include "blackbox/wire/crc32c.hpp"

#include "wire_test_support.hpp"

#include <gtest/gtest.h>

#include <numeric>
#include <random>
#include <vector>

namespace {

using namespace blackbox::wire;
using blackbox::wire::testing::bytes_of;
using blackbox::wire::testing::random_bytes;

std::vector<std::byte> filled(std::size_t count, std::uint8_t value) {
    return std::vector<std::byte>(count, static_cast<std::byte>(value));
}

TEST(Crc32c, StandardCheckValue) {
    EXPECT_EQ(crc32c(bytes_of("123456789")), 0xE306'9283u);
    EXPECT_EQ(crc32c_extend_portable(0, bytes_of("123456789")), 0xE306'9283u);
    EXPECT_EQ(crc32c({}), 0u);
}

TEST(Crc32c, Rfc3720Vectors) {
    std::vector<std::byte> ascending(32);
    std::vector<std::byte> descending(32);
    for (std::size_t i = 0; i < 32; ++i) {
        ascending[i] = static_cast<std::byte>(i);
        descending[i] = static_cast<std::byte>(31 - i);
    }
    for (const auto implementation : {+[](std::span<const std::byte> d) { return crc32c(d); },
                                      +[](std::span<const std::byte> d) { return crc32c_extend_portable(0, d); }}) {
        EXPECT_EQ(implementation(filled(32, 0x00)), 0x8A91'36AAu);
        EXPECT_EQ(implementation(filled(32, 0xFF)), 0x62A8'AB43u);
        EXPECT_EQ(implementation(ascending), 0x46DD'794Eu);
        EXPECT_EQ(implementation(descending), 0x113F'DB5Cu);
    }
}

TEST(Crc32c, HardwareAndPortableAgreeOnUnalignedData) {
    ::testing::Test::RecordProperty("hardware_accelerated", crc32c_hardware_accelerated() ? "yes" : "no");
    std::mt19937_64 rng(0xC4C);
    const std::vector<std::byte> data = random_bytes(rng, 4096 + 16);
    for (std::size_t offset = 0; offset < 16; ++offset) {
        for (std::size_t length : {0u, 1u, 7u, 8u, 9u, 63u, 64u, 65u, 1000u, 4096u}) {
            const auto view = std::span<const std::byte>(data).subspan(offset, length);
            ASSERT_EQ(crc32c(view), crc32c_extend_portable(0, view)) << "offset " << offset << " length " << length;
        }
    }
}

TEST(Crc32c, ExtendComposesAcrossSplits) {
    std::mt19937_64 rng(7);
    const std::vector<std::byte> data = random_bytes(rng, 777);
    const std::uint32_t whole = crc32c(data);
    for (std::size_t split = 0; split <= data.size(); split += 37) {
        const auto view = std::span<const std::byte>(data);
        EXPECT_EQ(crc32c_extend(crc32c(view.first(split)), view.subspan(split)), whole) << split;
        EXPECT_EQ(crc32c_extend_portable(crc32c_extend_portable(0, view.first(split)), view.subspan(split)), whole);
    }
}

TEST(Crc32c, DetectsEverySingleBitError) {
    std::mt19937_64 rng(11);
    std::vector<std::byte> data = random_bytes(rng, 64);
    const std::uint32_t original = crc32c(data);
    for (std::size_t i = 0; i < data.size(); ++i) {
        for (unsigned bit = 0; bit < 8; ++bit) {
            data[i] ^= static_cast<std::byte>(1u << bit);
            ASSERT_NE(crc32c(data), original) << "byte " << i << " bit " << bit;
            data[i] ^= static_cast<std::byte>(1u << bit);
        }
    }
}

}  // namespace
