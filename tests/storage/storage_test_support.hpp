#pragma once

#include "blackbox/storage/page.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <vector>

namespace blackbox::storage::testing {

/// A unique path under the system temp directory, removed (if present) on destruction.
class TempFile {
public:
    TempFile() {
        static std::atomic<std::uint64_t> counter{0};
        const auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
        std::string name = "bb-storage-";
        if (info != nullptr) {
            name += std::string(info->test_suite_name()) + "-" + info->name() + "-";
        }
        name += std::to_string(counter.fetch_add(1)) + ".db";
        path_ = std::filesystem::temp_directory_path() / name;
        std::error_code ignored;
        std::filesystem::remove(path_, ignored);
    }
    ~TempFile() {
        std::error_code ignored;
        std::filesystem::remove(path_, ignored);
    }
    TempFile(const TempFile&) = delete;
    TempFile& operator=(const TempFile&) = delete;

    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

private:
    std::filesystem::path path_;
};

/// A page whose bytes are a deterministic function of (tag, offset).
inline PageBuffer patterned_page(std::uint64_t tag) {
    PageBuffer page;
    std::uint64_t x = tag * 0x9E37'79B9'7F4A'7C15u + 1;
    for (std::byte& b : page.bytes()) {
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        b = static_cast<std::byte>(x & 0xFFu);
    }
    return page;
}

inline std::vector<std::byte> read_file(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    std::vector<char> chars((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    std::vector<std::byte> out(chars.size());
    for (std::size_t i = 0; i < chars.size(); ++i) {
        out[i] = static_cast<std::byte>(chars[i]);
    }
    return out;
}

/// Overwrites one byte of a closed file in place.
inline void poke_byte(const std::filesystem::path& path, std::uint64_t offset, std::byte value) {
    std::fstream file(path, std::ios::binary | std::ios::in | std::ios::out);
    ASSERT_TRUE(file.good());
    file.seekp(static_cast<std::streamoff>(offset));
    const char c = static_cast<char>(value);
    file.write(&c, 1);
    ASSERT_TRUE(file.good());
}

inline bool same_sector(ConstPageSpan a, ConstPageSpan b, std::size_t sector) {
    for (std::size_t i = sector * kSectorSize; i < (sector + 1) * kSectorSize; ++i) {
        if (a[i] != b[i]) {
            return false;
        }
    }
    return true;
}

}  // namespace blackbox::storage::testing
