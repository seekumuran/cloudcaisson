#include "blackbox/storage/page.hpp"
#include "blackbox/storage/storage_error.hpp"

#include <gtest/gtest.h>

#include <cstdint>
#include <utility>
#include <vector>

namespace blackbox::storage {
namespace {

TEST(PageBuffer, IsAlignedAndZeroed) {
    const PageBuffer page;
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(page.data()) % kPageAlignment, 0u);
    for (const std::byte b : page.bytes()) {
        ASSERT_EQ(b, std::byte{0});
    }
}

TEST(PageBuffer, FillAndMove) {
    PageBuffer a;
    a.fill(std::byte{0xAB});
    const std::byte* storage = a.data();
    PageBuffer b(std::move(a));
    EXPECT_EQ(b.data(), storage);
    EXPECT_EQ(b.bytes()[kPageSize - 1], std::byte{0xAB});

    PageBuffer c;
    c = std::move(b);
    EXPECT_EQ(c.data(), storage);

    std::vector<PageBuffer> pages;
    for (int i = 0; i < 8; ++i) {
        pages.emplace_back();
    }
    for (const PageBuffer& page : pages) {
        EXPECT_EQ(reinterpret_cast<std::uintptr_t>(page.data()) % kPageAlignment, 0u);
    }
}

TEST(StorageError, CategoryAndMessages) {
    const std::error_code ec = StorageErrc::simulated_crash;
    EXPECT_EQ(ec.category(), storage_category());
    EXPECT_STREQ(ec.category().name(), "blackbox.storage");
    EXPECT_EQ(ec.message(), "simulated crash");
    for (int v = static_cast<int>(StorageErrc::invalid_argument); v <= static_cast<int>(StorageErrc::transaction_closed); ++v) {
        EXPECT_NE(make_error_code(static_cast<StorageErrc>(v)).message(), "unknown storage error") << v;
    }
}

}  // namespace
}  // namespace blackbox::storage
