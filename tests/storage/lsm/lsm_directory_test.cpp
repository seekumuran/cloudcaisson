// LsmTree on real files (DirectoryFileSystem over FileLogStorage; Win32 for now).

#include "blackbox/storage/lsm/lsm_tree.hpp"

#include "blackbox/storage/storage_error.hpp"

#include <gtest/gtest.h>

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <random>
#include <string>

namespace blackbox::storage::lsm {
namespace {

std::vector<std::byte> b(const std::string& text) {
    std::vector<std::byte> out(text.size());
    if (!text.empty()) {  // memcpy with the null data() of an empty vector is UB
        std::memcpy(out.data(), text.data(), text.size());
    }
    return out;
}

TEST(LsmDirectory, PersistsAcrossRestartsOnRealFiles) {
    const auto dir = std::filesystem::temp_directory_path() / ("bb-lsm-" + std::to_string(std::random_device{}()));
    std::filesystem::remove_all(dir);
    LsmOptions options;
    options.memtable_bytes = 32 * 1024;
    options.block_size = 1024;
    options.l0_compaction_trigger = 3;
    options.level1_bytes = 96 * 1024;
    options.level_multiplier = 4;
    options.target_file_bytes = 24 * 1024;
    options.max_levels = 4;
    const auto key = [](int i) {
        char buffer[16];
        std::snprintf(buffer, sizeof(buffer), "k%06d", i);
        return std::string(buffer);
    };
    {
        DirectoryFileSystem fs(dir);
        std::unique_ptr<LsmTree> db;
        ASSERT_FALSE(LsmTree::open(fs, options, db));
        for (int pass = 0; pass < 3; ++pass) {
            for (int i = 0; i < 4000; ++i) {
                ASSERT_FALSE(db->put(b(key(i)), b("pass" + std::to_string(pass) + std::string(30, 'z'))));
            }
        }
        for (int i = 0; i < 4000; i += 4) {
            ASSERT_FALSE(db->erase(b(key(i))));
        }
        ASSERT_FALSE(db->wait_for_compactions());
        EXPECT_GT(db->stats().compactions, 0u);
    }
    EXPECT_TRUE(std::filesystem::exists(dir / "MANIFEST"));
    {
        DirectoryFileSystem fs(dir);
        std::unique_ptr<LsmTree> db;
        ASSERT_FALSE(LsmTree::open(fs, options, db));
        // Reopening replays the last (unflushed) memtable's log into a new level-0 table.
        std::size_t live = 0;
        for (const std::size_t n : db->stats().files_per_level) {
            live += n;
        }
        std::size_t sst_on_disk = 0;
        for (const auto& entry : std::filesystem::directory_iterator(dir)) {
            const std::string name = entry.path().filename().string();
            if (name.ends_with(".sst")) {
                ++sst_on_disk;
            }
            EXPECT_NE(name, "MANIFEST.tmp");
        }
        EXPECT_EQ(sst_on_disk, live) << "every table on disk is live (none leaked)";
        EXPECT_GT(db->stats().recovered_records, 0u);
        int count = 0;
        ASSERT_FALSE(db->scan(b(""), b("\xff"), [&](Bytes, Bytes value) {
            EXPECT_EQ(std::memcmp(value.data(), "pass2", 5), 0);
            ++count;
            return true;
        }));
        EXPECT_EQ(count, 3000);
        std::vector<std::byte> value;
        EXPECT_EQ(db->get(b(key(8)), value), StorageErrc::key_not_found);
        ASSERT_FALSE(db->get(b(key(9)), value));
    }
    std::filesystem::remove_all(dir);
}

}  // namespace
}  // namespace blackbox::storage::lsm
