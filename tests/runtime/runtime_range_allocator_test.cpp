// RangeAllocator: best fit, coalescing, alignment, accounting, and a randomized comparison with a
// reference model proving it fails only when no free gap is large enough.

#include "blackbox/runtime/range_allocator.hpp"

#include <gtest/gtest.h>

#include <cstddef>
#include <iterator>
#include <map>
#include <random>
#include <stdexcept>
#include <vector>

namespace {

using blackbox::runtime::RangeAllocator;

TEST(RuntimeRangeAllocator, RoundsToAlignmentAndAccountsBytes) {
    RangeAllocator a(1000, 64, 9);
    EXPECT_EQ(a.capacity(), 960u);  // Rounded down: the budget is never exceeded.
    const auto x = a.allocate(1);
    ASSERT_TRUE(x.has_value());
    EXPECT_EQ(x->offset, 0u);
    EXPECT_EQ(x->size, 64u);
    const auto zero = a.allocate(0);
    ASSERT_TRUE(zero.has_value());
    EXPECT_EQ(zero->size, 64u);
    const auto y = a.allocate(65);
    ASSERT_TRUE(y.has_value());
    EXPECT_EQ(y->offset, 128u);
    EXPECT_EQ(y->size, 128u);
    EXPECT_EQ(a.used(), 256u);
    EXPECT_EQ(a.live_allocations(), 3u);
    EXPECT_FALSE(a.allocate(961).has_value());
    EXPECT_FALSE(a.allocate(UINT64_MAX).has_value());
    EXPECT_TRUE(a.check_invariants());
    a.free(*y);
    a.free(*y);  // Double free is a no-op.
    EXPECT_EQ(a.used(), 128u);
    EXPECT_EQ(a.peak_used(), 256u);
    EXPECT_TRUE(a.check_invariants());
}

TEST(RuntimeRangeAllocator, BestFitPicksTheSmallestSufficientHole) {
    RangeAllocator a(64 * 10, 64, 64);
    std::vector<RangeAllocator::Block> b;
    for (int i = 0; i < 10; ++i) {
        b.push_back(*a.allocate(64));
    }
    // Holes: [64,192) size 128 at blocks 1-2, [320,384) size 64 at block 5, [448,640) size 192.
    a.free(b[1]);
    a.free(b[2]);
    a.free(b[5]);
    a.free(b[7]);
    a.free(b[8]);
    a.free(b[9]);
    const auto small = a.allocate(64);
    EXPECT_EQ(small->offset, 320u);
    const auto mid = a.allocate(128);
    EXPECT_EQ(mid->offset, 64u);
    const auto big = a.allocate(192);
    EXPECT_EQ(big->offset, 448u);
    EXPECT_TRUE(a.check_invariants());
}

TEST(RuntimeRangeAllocator, FreeCoalescesBothNeighbours) {
    RangeAllocator a(64 * 3, 64, 7);
    const auto x = *a.allocate(64);
    const auto y = *a.allocate(64);
    const auto z = *a.allocate(64);
    EXPECT_EQ(a.largest_free(), 0u);
    a.free(x);
    a.free(z);
    EXPECT_EQ(a.block_count(), 3u);
    a.free(y);  // Merges with both sides.
    EXPECT_EQ(a.block_count(), 1u);
    EXPECT_EQ(a.largest_free(), 192u);
    EXPECT_TRUE(a.check_invariants());
    EXPECT_EQ(a.allocate(192)->offset, 0u);
}

TEST(RuntimeRangeAllocator, RejectsBadConfiguration) {
    EXPECT_THROW(RangeAllocator(100, 0, 1), std::invalid_argument);
    EXPECT_THROW(RangeAllocator(100, 48, 1), std::invalid_argument);
    EXPECT_THROW(RangeAllocator(100, 16, 0), std::invalid_argument);
    RangeAllocator empty(10, 16, 1);
    EXPECT_EQ(empty.capacity(), 0u);
    EXPECT_FALSE(empty.allocate(1).has_value());
    EXPECT_TRUE(empty.check_invariants());
}

TEST(RuntimeRangeAllocator, MatchesAReferenceModelUnderRandomTraffic) {
    constexpr std::uint64_t kAlign = 16;
    constexpr std::uint64_t kCapacity = 16 * 1024;
    constexpr std::uint32_t kMaxLive = 64;
    RangeAllocator a(kCapacity, kAlign, 2 * kMaxLive + 1);  // The documented sufficient pool.
    std::map<std::uint64_t, RangeAllocator::Block> live;   // offset -> block
    std::mt19937_64 rng(36);
    for (int step = 0; step < 20'000; ++step) {
        if (live.size() < kMaxLive && (live.empty() || rng() % 3 != 0)) {
            const std::uint64_t want = 1 + rng() % 1500;
            const std::uint64_t need = (want + kAlign - 1) / kAlign * kAlign;
            // Reference: is there a gap of at least `need`?
            bool fits = false;
            std::uint64_t cursor = 0;
            for (const auto& [offset, block] : live) {
                fits = fits || offset - cursor >= need;
                cursor = offset + block.size;
            }
            fits = fits || kCapacity - cursor >= need;
            const auto got = a.allocate(want);
            ASSERT_EQ(got.has_value(), fits) << "step " << step;
            if (got) {
                EXPECT_EQ(got->size, need);
                EXPECT_EQ(got->offset % kAlign, 0u);
                // No overlap with any live block.
                const auto next = live.lower_bound(got->offset);
                if (next != live.end()) {
                    EXPECT_LE(got->offset + got->size, next->first);
                }
                if (next != live.begin()) {
                    const auto& prev = std::prev(next)->second;
                    EXPECT_LE(prev.offset + prev.size, got->offset);
                }
                live[got->offset] = *got;
            }
        } else {
            auto it = live.begin();
            std::advance(it, static_cast<std::ptrdiff_t>(rng() % live.size()));
            a.free(it->second);
            live.erase(it);
        }
        std::uint64_t used = 0;
        for (const auto& [offset, block] : live) {
            used += block.size;
        }
        ASSERT_EQ(a.used(), used);
        ASSERT_LE(a.used(), a.capacity());
        if (step % 97 == 0) {
            ASSERT_TRUE(a.check_invariants()) << "step " << step;
        }
    }
    for (const auto& [offset, block] : live) {
        a.free(block);
    }
    EXPECT_EQ(a.used(), 0u);
    EXPECT_EQ(a.block_count(), 1u);
    EXPECT_TRUE(a.check_invariants());
}

}  // namespace
