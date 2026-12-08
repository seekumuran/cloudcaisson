#include "blackbox/chaos/fail_point.hpp"
#include "blackbox/chaos/rng.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <exception>
#include <stdexcept>
#include <vector>

namespace blackbox::chaos {
namespace {

TEST(FailPoint, InactiveByDefault) {
    ASSERT_EQ(active_fail_points(), nullptr);
    EXPECT_FALSE(fail_point("raft.wal.before_sync"));
}

TEST(FailPoint, ErrorAndCrashActions) {
    FailPointSet set;
    set.arm("p.error", {FailAction::error, 0, 1, 1'000'000});
    set.arm("p.crash", {FailAction::crash, 0, 1, 1'000'000});
    const FailPointScope scope(&set);
    EXPECT_EQ(fail_point("p.error"), make_error_code(ChaosErrc::injected_fault));
    EXPECT_FALSE(fail_point("p.error"));  // times = 1: fired once
    try {
        static_cast<void>(fail_point("p.crash"));
        FAIL() << "expected a SimulatedCrash";
    } catch (const SimulatedCrash& crash) {
        EXPECT_EQ(crash.point, "p.crash");
    }
    EXPECT_FALSE(fail_point("p.unarmed"));
    EXPECT_EQ(set.hits("p.error"), 2u);
    EXPECT_EQ(set.hits("p.unarmed"), 1u);
    ASSERT_EQ(set.firings().size(), 2u);
    EXPECT_EQ(set.firings()[1].point, "p.crash");
    EXPECT_EQ(set.firings()[1].hit, 1u);
}

TEST(FailPoint, CrashIsNotAStdException) {
    // Handlers in the code under test that absorb std::exception must not swallow a crash.
    FailPointSet set;
    set.arm("p", {FailAction::crash, 0, 1, 1'000'000});
    const FailPointScope scope(&set);
    bool crashed = false;
    try {
        try {
            static_cast<void>(fail_point("p"));
        } catch (const std::exception&) {
            ADD_FAILURE() << "a std::exception handler caught the simulated crash";
        }
    } catch (const SimulatedCrash&) {
        crashed = true;
    }
    EXPECT_TRUE(crashed);
}

TEST(FailPoint, SkipAndTimes) {
    FailPointSet set;
    set.arm("p", {FailAction::error, 3, 2, 1'000'000});
    const FailPointScope scope(&set);
    std::vector<bool> fired;
    for (int i = 0; i < 8; ++i) {
        fired.push_back(static_cast<bool>(fail_point("p")));
    }
    EXPECT_EQ(fired, (std::vector<bool>{false, false, false, true, true, false, false, false}));
}

TEST(FailPoint, UnlimitedTimes) {
    FailPointSet set;
    set.arm("p", {FailAction::error, 1, 0, 1'000'000});
    const FailPointScope scope(&set);
    int fired = 0;
    for (int i = 0; i < 10; ++i) {
        fired += fail_point("p") ? 1 : 0;
    }
    EXPECT_EQ(fired, 9);
}

TEST(FailPoint, ProbabilityIsDeterministicInTheSeed) {
    const auto pattern = [](std::uint64_t seed) {
        FailPointSet set(seed);
        set.arm("p", {FailAction::error, 0, 0, 250'000});
        const FailPointScope scope(&set);
        std::vector<bool> out;
        for (int i = 0; i < 400; ++i) {
            out.push_back(static_cast<bool>(fail_point("p")));
        }
        return out;
    };
    const std::vector<bool> a = pattern(42);
    EXPECT_EQ(a, pattern(42));
    EXPECT_NE(a, pattern(43));
    const auto n = std::count(a.begin(), a.end(), true);
    EXPECT_GT(n, 60);  // ~100 expected
    EXPECT_LT(n, 140);
}

TEST(FailPoint, ScopesNestAndAreThreadLocal) {
    FailPointSet outer;
    FailPointSet inner;
    outer.arm("p", {FailAction::error, 0, 0, 1'000'000});
    {
        const FailPointScope a(&outer);
        EXPECT_TRUE(fail_point("p"));
        {
            const FailPointScope b(&inner);
            EXPECT_FALSE(fail_point("p"));
            const FailPointScope off(nullptr);
            EXPECT_EQ(active_fail_points(), nullptr);
        }
        EXPECT_EQ(active_fail_points(), &outer);
    }
    EXPECT_EQ(active_fail_points(), nullptr);
}

TEST(FailPoint, DisarmAndClear) {
    FailPointSet set;
    set.arm("a", {FailAction::error, 0, 0, 1'000'000});
    set.arm("b", {FailAction::error, 0, 0, 1'000'000});
    const FailPointScope scope(&set);
    set.disarm("a");
    EXPECT_FALSE(set.armed("a"));
    EXPECT_FALSE(fail_point("a"));
    EXPECT_TRUE(fail_point("b"));
    set.clear();
    EXPECT_FALSE(fail_point("b"));
}

TEST(FailPoint, ParseAction) {
    FailAction a{};
    EXPECT_TRUE(parse_fail_action("crash", a));
    EXPECT_EQ(a, FailAction::crash);
    EXPECT_TRUE(parse_fail_action("error", a));
    EXPECT_EQ(a, FailAction::error);
    EXPECT_TRUE(parse_fail_action("off", a));
    EXPECT_FALSE(parse_fail_action("Crash", a));
}

TEST(ChaosRng, SplitMix64KnownVector) {
    // Reference outputs of SplitMix64 seeded with 0 (Vigna's splitmix64.c).
    Rng rng(0);
    EXPECT_EQ(rng.next(), 0xE220A8397B1DCDAFu);
    EXPECT_EQ(rng.next(), 0x6E789E6AA1B965F4u);
    EXPECT_EQ(rng.next(), 0x06C45D188009454Fu);
}

TEST(ChaosRng, ChanceDrawsNothingAtZero) {
    Rng a(5);
    Rng b(5);
    EXPECT_FALSE(a.chance(0));
    EXPECT_EQ(a.next(), b.next());  // the stream was not advanced
    EXPECT_TRUE(a.chance(1'000'000));
}

}  // namespace
}  // namespace blackbox::chaos
