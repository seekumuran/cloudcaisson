#include "blackbox/wire/ring_buffer.hpp"

#include <gtest/gtest.h>

#include <deque>
#include <memory>
#include <random>
#include <stdexcept>

namespace {

using blackbox::wire::RingBuffer;

TEST(RingBuffer, FifoAcrossWraparound) {
    RingBuffer<int> ring(4);
    for (int i = 0; i < 3; ++i) {
        EXPECT_TRUE(ring.try_push(i));
    }
    EXPECT_EQ(ring.pop(), 0);
    EXPECT_EQ(ring.pop(), 1);
    for (int i = 3; i < 6; ++i) {  // wraps around the end of storage
        EXPECT_TRUE(ring.try_push(i));
    }
    EXPECT_TRUE(ring.full());
    EXPECT_FALSE(ring.try_push(99));
    EXPECT_EQ(ring.at(0), 2);
    EXPECT_EQ(ring.at(3), 5);
    EXPECT_THROW((void)ring.at(4), std::out_of_range);
    for (int expected = 2; expected < 6; ++expected) {
        EXPECT_EQ(ring.front(), expected);
        EXPECT_EQ(ring.pop(), expected);
    }
    EXPECT_TRUE(ring.empty());
    EXPECT_THROW((void)ring.pop(), std::out_of_range);
    EXPECT_THROW((void)ring.front(), std::out_of_range);
}

TEST(RingBuffer, PushGrowsAndPreservesOrderWhenWrapped) {
    RingBuffer<int> ring(4);
    ring.push(0);
    ring.push(1);
    (void)ring.pop();
    (void)ring.pop();
    for (int i = 0; i < 10; ++i) {
        ring.push(i);  // head is mid-buffer when the first growth happens
    }
    EXPECT_EQ(ring.size(), 10u);
    EXPECT_GE(ring.capacity(), 10u);
    for (int i = 0; i < 10; ++i) {
        EXPECT_EQ(ring.pop(), i);
    }
}

TEST(RingBuffer, MatchesDequeUnderRandomOperations) {
    std::mt19937_64 rng(17);
    RingBuffer<int> ring(3);
    std::deque<int> model;
    for (int step = 0; step < 20'000; ++step) {
        const int op = std::uniform_int_distribution<int>(0, 2)(rng);
        if (op == 0 && !model.empty()) {
            ASSERT_EQ(ring.pop(), model.front());
            model.pop_front();
        } else if (op == 1) {
            if (ring.try_push(step)) {
                model.push_back(step);
            } else {
                ASSERT_EQ(model.size(), ring.capacity());
            }
        } else {
            ring.push(step);
            model.push_back(step);
        }
        ASSERT_EQ(ring.size(), model.size());
    }
}

TEST(RingBuffer, MoveOnlyElementsAndRelease) {
    RingBuffer<std::unique_ptr<int>> ring(2);
    auto shared = std::make_shared<int>(7);
    RingBuffer<std::shared_ptr<int>> holders(2);
    holders.push(shared);
    EXPECT_EQ(shared.use_count(), 2);
    (void)holders.pop();
    EXPECT_EQ(shared.use_count(), 1) << "popped slots must not keep resources alive";

    ring.push(std::make_unique<int>(1));
    ring.push(std::make_unique<int>(2));
    ring.push(std::make_unique<int>(3));
    EXPECT_EQ(*ring.pop(), 1);
    ring.clear();
    EXPECT_TRUE(ring.empty());
}

}  // namespace
