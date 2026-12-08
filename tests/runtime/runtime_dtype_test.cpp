// The dtype vocabulary: spellings round-trip, widths match the safetensors format.

#include "blackbox/runtime/dtype.hpp"

#include <cstddef>
#include <gtest/gtest.h>

namespace {

using namespace blackbox::runtime;

TEST(RuntimeDType, EveryDTypeRoundTripsThroughItsName) {
    for (std::size_t i = 0; i < kDTypeCount; ++i) {
        const auto dtype = static_cast<DType>(i);
        const std::string_view name = dtype_name(dtype);
        ASSERT_FALSE(name.empty()) << i;
        const std::optional<DType> parsed = parse_dtype(name);
        ASSERT_TRUE(parsed.has_value()) << name;
        EXPECT_EQ(*parsed, dtype) << name;
    }
}

TEST(RuntimeDType, SpellingsAreExactAndCaseSensitive) {
    EXPECT_EQ(parse_dtype("BF16"), DType::BF16);
    EXPECT_EQ(parse_dtype("F8_E4M3"), DType::F8_E4M3);
    EXPECT_EQ(parse_dtype("bf16"), std::nullopt);
    EXPECT_EQ(parse_dtype("F32 "), std::nullopt);
    EXPECT_EQ(parse_dtype(""), std::nullopt);
    EXPECT_EQ(parse_dtype("F128"), std::nullopt);
}

TEST(RuntimeDType, WidthsMatchTheFormat) {
    EXPECT_EQ(dtype_bits(DType::F4), 4u);
    EXPECT_EQ(dtype_bits(DType::F6_E2M3), 6u);
    EXPECT_EQ(dtype_bits(DType::F6_E3M2), 6u);
    EXPECT_EQ(dtype_bits(DType::BOOL), 8u);
    EXPECT_EQ(dtype_bits(DType::F8_E8M0), 8u);
    EXPECT_EQ(dtype_bits(DType::BF16), 16u);
    EXPECT_EQ(dtype_bits(DType::F32), 32u);
    EXPECT_EQ(dtype_bits(DType::C64), 64u);
    EXPECT_EQ(dtype_size(DType::F4), std::nullopt);
    EXPECT_EQ(dtype_size(DType::F6_E2M3), std::nullopt);
    EXPECT_EQ(dtype_size(DType::F16), 2u);
    EXPECT_EQ(dtype_size(DType::U64), 8u);
    static_assert(dtype_of_v<float> == DType::F32);
    static_assert(dtype_of_v<std::int64_t> == DType::I64);
}

}  // namespace
