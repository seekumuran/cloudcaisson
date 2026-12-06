#include "blackbox/version.hpp"

#include <gtest/gtest.h>

#include <string>

namespace {

TEST(Version, StringMatchesComponents) {
    const std::string expected = std::to_string(blackbox::kVersion.major) + "." +
                                 std::to_string(blackbox::kVersion.minor) + "." +
                                 std::to_string(blackbox::kVersion.patch);
    EXPECT_EQ(blackbox::kVersionString, expected);
}

TEST(Version, OrderingIsLexicographic) {
    constexpr blackbox::Version a{1, 2, 3};
    static_assert(a < blackbox::Version{1, 2, 4});
    static_assert(a < blackbox::Version{1, 3, 0});
    static_assert(a < blackbox::Version{2, 0, 0});
    static_assert(a == blackbox::Version{1, 2, 3});
    EXPECT_GT((blackbox::Version{0, 10, 0}), (blackbox::Version{0, 9, 99}));
}

TEST(Version, ReportsSanitizers) {
    EXPECT_FALSE(blackbox::build_sanitizers().empty());
}

}  // namespace
