#include "blackbox/wire/buffer_slice.hpp"

#include "wire_test_support.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <limits>
#include <stdexcept>
#include <utility>

namespace {

using namespace blackbox::wire;
using blackbox::wire::testing::bytes_of;

TEST(BufferSlice, DefaultIsEmpty) {
    const BufferSlice slice;
    EXPECT_TRUE(slice.empty());
    EXPECT_EQ(slice.size(), 0u);
    EXPECT_TRUE(slice.bytes().empty());
    EXPECT_EQ(slice.use_count(), 0);
    EXPECT_FALSE(slice.shares_storage_with(slice));
    EXPECT_TRUE(slice.subslice(0).empty());
    EXPECT_THROW((void)slice.subslice(1), std::out_of_range);
}

TEST(BufferSlice, AdoptTakesOwnershipWithoutCopying) {
    std::vector<std::byte> storage = bytes_of("hello, wire");
    const std::byte* original = storage.data();
    const BufferSlice slice = BufferSlice::adopt(std::move(storage));
    EXPECT_EQ(slice.data(), original);
    EXPECT_EQ(slice.size(), 11u);
}

TEST(BufferSlice, CopyOfCopies) {
    const std::vector<std::byte> source = bytes_of("abc");
    const BufferSlice slice = BufferSlice::copy_of(source);
    EXPECT_NE(slice.data(), source.data());
    EXPECT_TRUE(std::ranges::equal(slice.bytes(), source));
}

TEST(BufferSlice, SubslicesShareStorage) {
    const BufferSlice whole = BufferSlice::adopt(bytes_of("0123456789"));
    const BufferSlice middle = whole.subslice(2, 5);
    const BufferSlice nested = middle.subslice(1, 3);
    const BufferSlice tail = whole.subslice(7);
    EXPECT_TRUE(middle.shares_storage_with(whole));
    EXPECT_TRUE(nested.shares_storage_with(whole));
    EXPECT_EQ(middle.data(), whole.data() + 2);
    EXPECT_EQ(nested.data(), whole.data() + 3);
    EXPECT_TRUE(std::ranges::equal(nested.bytes(), bytes_of("345")));
    EXPECT_TRUE(std::ranges::equal(tail.bytes(), bytes_of("789")));
    EXPECT_EQ(whole.use_count(), 4);
    EXPECT_FALSE(whole.shares_storage_with(BufferSlice::copy_of(whole.bytes())));
}

TEST(BufferSlice, BoundsAreChecked) {
    const BufferSlice slice = BufferSlice::adopt(bytes_of("0123456789")).subslice(2, 5);
    EXPECT_NO_THROW((void)slice.subslice(5, 0));
    EXPECT_NO_THROW((void)slice.subslice(0, 5));
    EXPECT_THROW((void)slice.subslice(6, 0), std::out_of_range);
    EXPECT_THROW((void)slice.subslice(1, 5), std::out_of_range);
    EXPECT_THROW((void)slice.subslice(1, std::numeric_limits<std::size_t>::max()), std::out_of_range);
    EXPECT_THROW((void)slice.subslice(std::numeric_limits<std::size_t>::max(), 2), std::out_of_range);
    EXPECT_THROW((void)slice.subslice(6), std::out_of_range);
}

TEST(BufferSlice, SliceKeepsStorageAliveAfterParentIsGone) {
    BufferSlice survivor;
    {
        const BufferSlice parent = BufferSlice::adopt(bytes_of("transient storage"));
        survivor = parent.subslice(10);
        EXPECT_EQ(parent.use_count(), 2);
    }
    EXPECT_EQ(survivor.use_count(), 1);
    EXPECT_TRUE(std::ranges::equal(survivor.bytes(), bytes_of("storage")));  // ASan verifies no use-after-free
}

}  // namespace
