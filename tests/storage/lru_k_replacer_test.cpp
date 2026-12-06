#include "blackbox/storage/lru_k_replacer.hpp"

#include <gtest/gtest.h>

#include <limits>
#include <optional>
#include <random>
#include <stdexcept>
#include <vector>

namespace blackbox::storage {
namespace {

std::vector<FrameId> drain(LruKReplacer& replacer) {
    std::vector<FrameId> order;
    while (const auto victim = replacer.evict()) {
        order.push_back(*victim);
    }
    return order;
}

TEST(LruKReplacer, InfiniteDistanceFramesGoFirstInLruOrder) {
    LruKReplacer replacer(7, 2);
    for (FrameId f = 1; f <= 6; ++f) {
        replacer.record_access(f);
    }
    for (FrameId f = 1; f <= 5; ++f) {
        replacer.set_evictable(f, true);
    }
    replacer.set_evictable(6, false);
    EXPECT_EQ(replacer.size(), 5u);

    replacer.record_access(1);  // frame 1 now has K = 2 accesses: finite distance
    EXPECT_EQ(replacer.evict(), std::optional<FrameId>{2});
    EXPECT_EQ(replacer.evict(), std::optional<FrameId>{3});
    EXPECT_EQ(replacer.evict(), std::optional<FrameId>{4});
    EXPECT_EQ(replacer.size(), 2u);

    replacer.record_access(3);  // history was cleared by eviction: one access again
    replacer.set_evictable(3, true);
    EXPECT_EQ(replacer.evict(), std::optional<FrameId>{5});
    EXPECT_EQ(replacer.evict(), std::optional<FrameId>{3});  // +inf beats finite frame 1
    EXPECT_EQ(replacer.evict(), std::optional<FrameId>{1});
    EXPECT_EQ(replacer.evict(), std::nullopt);
    EXPECT_EQ(replacer.size(), 0u);
}

TEST(LruKReplacer, LargestBackwardKDistanceAmongFullHistories) {
    LruKReplacer replacer(3, 2);
    // Ticks: f0@1 f1@2 f2@3 f0@4 f1@5 f2@6 f0@7 → 2nd-most-recent: f0=4, f1=2, f2=3.
    for (const FrameId f : {0u, 1u, 2u, 0u, 1u, 2u, 0u}) {
        replacer.record_access(f);
    }
    for (FrameId f = 0; f < 3; ++f) {
        replacer.set_evictable(f, true);
    }
    EXPECT_EQ(drain(replacer), (std::vector<FrameId>{1, 2, 0}));
}

TEST(LruKReplacer, KOfOneIsPlainLru) {
    LruKReplacer replacer(4, 1);
    for (const FrameId f : {3u, 0u, 2u, 1u, 3u, 0u}) {
        replacer.record_access(f);
    }
    for (FrameId f = 0; f < 4; ++f) {
        replacer.set_evictable(f, true);
    }
    EXPECT_EQ(drain(replacer), (std::vector<FrameId>{2, 1, 3, 0}));
}

TEST(LruKReplacer, ScanDoesNotFlushHotFrames) {
    LruKReplacer replacer(8, 2);
    for (int round = 0; round < 3; ++round) {
        replacer.record_access(0);
        replacer.record_access(1);
    }
    replacer.set_evictable(0, true);
    replacer.set_evictable(1, true);
    for (FrameId f = 2; f < 8; ++f) {  // a scan touches each page once, after the hot ones
        replacer.record_access(f);
        replacer.set_evictable(f, true);
    }
    const auto order = drain(replacer);
    ASSERT_EQ(order.size(), 8u);
    EXPECT_EQ(order[6], 0u);
    EXPECT_EQ(order[7], 1u);
}

TEST(LruKReplacer, EvictabilityRemoveAndErrors) {
    LruKReplacer replacer(3, 2);
    replacer.record_access(0);
    replacer.record_access(0);
    EXPECT_EQ(replacer.history_size(0), 2u);
    EXPECT_FALSE(replacer.is_evictable(0));
    EXPECT_EQ(replacer.evict(), std::nullopt);  // nothing evictable yet

    replacer.set_evictable(0, true);
    replacer.set_evictable(0, true);  // idempotent
    EXPECT_EQ(replacer.size(), 1u);
    replacer.remove(0);
    EXPECT_EQ(replacer.size(), 0u);
    EXPECT_EQ(replacer.history_size(0), 0u);
    EXPECT_FALSE(replacer.is_evictable(0));

    // A never-accessed frame can be evictable; it sorts first.
    replacer.record_access(1);
    replacer.set_evictable(1, true);
    replacer.set_evictable(2, true);
    EXPECT_EQ(replacer.evict(), std::optional<FrameId>{2});

    EXPECT_THROW(replacer.record_access(3), std::out_of_range);
    EXPECT_THROW(replacer.set_evictable(3, true), std::out_of_range);
    EXPECT_THROW(LruKReplacer(1, 0), std::invalid_argument);
}

/// Direct implementation of the definition, O(n · history) per eviction.
class ReferenceLruK {
public:
    ReferenceLruK(std::size_t frames, std::size_t k) : k_(k), history_(frames), evictable_(frames, false) {}

    void access(FrameId f) { history_[f].push_back(++clock_); }
    void set_evictable(FrameId f, bool e) { evictable_[f] = e; }
    void remove(FrameId f) {
        history_[f].clear();
        evictable_[f] = false;
    }
    std::optional<FrameId> evict() {
        std::optional<FrameId> best;
        bool best_infinite = false;
        std::uint64_t best_key = 0;
        for (FrameId f = 0; f < history_.size(); ++f) {
            if (!evictable_[f]) {
                continue;
            }
            const auto& h = history_[f];
            const bool infinite = h.size() < k_;
            const std::uint64_t key = infinite ? (h.empty() ? 0 : h.back()) : h[h.size() - k_];
            const bool better = !best || (infinite && !best_infinite) ||
                                (infinite == best_infinite && key < best_key);
            if (better) {
                best = f;
                best_infinite = infinite;
                best_key = key;
            }
        }
        if (best) {
            remove(*best);
        }
        return best;
    }

private:
    std::size_t k_;
    std::uint64_t clock_{0};
    std::vector<std::vector<std::uint64_t>> history_;
    std::vector<bool> evictable_;
};

TEST(LruKReplacer, MatchesReferenceModelOnRandomWorkloads) {
    for (const std::size_t k : {1u, 2u, 3u, 5u}) {
        constexpr std::size_t kFrames = 16;
        LruKReplacer replacer(kFrames, k);
        ReferenceLruK model(kFrames, k);
        std::mt19937_64 rng(k * 7919);
        for (int op = 0; op < 20'000; ++op) {
            const auto frame = static_cast<FrameId>(rng() % kFrames);
            switch (rng() % 8) {
                case 0:
                case 1:
                case 2:
                    replacer.record_access(frame);
                    model.access(frame);
                    break;
                case 3:
                case 4: {
                    const bool e = rng() % 2 == 0;
                    replacer.set_evictable(frame, e);
                    model.set_evictable(frame, e);
                    break;
                }
                case 5:
                    replacer.remove(frame);
                    model.remove(frame);
                    break;
                default:
                    ASSERT_EQ(replacer.evict(), model.evict()) << "k=" << k << " op=" << op;
                    break;
            }
        }
    }
}

}  // namespace
}  // namespace blackbox::storage
