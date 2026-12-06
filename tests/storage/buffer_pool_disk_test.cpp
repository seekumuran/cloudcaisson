// BufferPoolManager over the real DiskManager (direct I/O): persistence through the pool,
// SlottedPage contents, and multi-threaded traffic on a pool smaller than the file.

#include "blackbox/storage/buffer_pool.hpp"
#include "blackbox/storage/disk_manager.hpp"
#include "blackbox/storage/slotted_page.hpp"

#include "buffer_pool_test_support.hpp"
#include "storage_test_support.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <cstring>
#include <random>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace blackbox::storage {
namespace {

using testing::consistent;
using testing::stamp;
using testing::TempFile;

std::unique_ptr<DiskManager> open_disk(const std::filesystem::path& path) {
    std::error_code ec;
    auto disk = DiskManager::open(path, {}, ec);
    EXPECT_FALSE(ec) << ec.message();
    return disk;
}

TEST(BufferPoolDisk, SlottedPagesPersistThroughThePool) {
    TempFile file;
    std::vector<PageId> pages;
    {
        auto disk = open_disk(file.path());
        BufferPoolManager pool(*disk, 3);
        for (int p = 0; p < 10; ++p) {
            PageId id = kInvalidPageId;
            WritePageGuard guard;
            ASSERT_FALSE(pool.new_page(id, guard));
            SlottedPage page = SlottedPage::format(guard.mutable_data(), id);
            for (int t = 0; t <= p; ++t) {
                const std::string text = "page " + std::to_string(p) + " tuple " + std::to_string(t);
                SlotId slot = 0;
                ASSERT_FALSE(page.insert(std::as_bytes(std::span(text)), slot));
            }
            page.set_lsn(static_cast<Lsn>(1000 + p));
            page.seal();
            pages.push_back(id);
        }
        ASSERT_FALSE(pool.flush_all());
        ASSERT_FALSE(disk->close());
    }
    auto disk = open_disk(file.path());
    BufferPoolManager pool(*disk, 2);
    for (std::size_t p = 0; p < pages.size(); ++p) {
        ReadPageGuard guard;
        ASSERT_FALSE(pool.fetch_read(pages[p], guard));
        // SlottedPage needs a mutable span; copy to inspect a read-latched page.
        PageBuffer copy;
        std::memcpy(copy.data(), guard.data().data(), kPageSize);
        const SlottedPage page(copy.bytes());
        ASSERT_FALSE(page.validate());
        EXPECT_TRUE(page.checksum_ok());
        EXPECT_EQ(page.page_id(), pages[p]);
        EXPECT_EQ(page.lsn(), 1000 + p);
        EXPECT_EQ(page.live_tuples(), p + 1);
        std::span<const std::byte> payload;
        ASSERT_FALSE(page.read(static_cast<SlotId>(p), payload));
        const std::string expected = "page " + std::to_string(p) + " tuple " + std::to_string(p);
        EXPECT_EQ(std::string(reinterpret_cast<const char*>(payload.data()), payload.size()), expected);
    }
}

TEST(BufferPoolDisk, ConcurrentTrafficOverDirectIo) {
    TempFile file;
    auto disk = open_disk(file.path());
    std::vector<PageId> pages;
    std::vector<std::atomic<std::uint64_t>> writes(24);
    {
        BufferPoolManager pool(*disk, 5);
        for (std::size_t i = 0; i < writes.size(); ++i) {
            PageId id = kInvalidPageId;
            WritePageGuard guard;
            ASSERT_FALSE(pool.new_page(id, guard));
            stamp(guard.mutable_data(), id, 0);
            pages.push_back(id);
        }
        std::vector<std::thread> threads;
        for (int t = 0; t < 4; ++t) {
            threads.emplace_back([&, t] {
                std::mt19937_64 rng(static_cast<std::uint64_t>(t) + 9);
                for (int op = 0; op < 300; ++op) {
                    const std::size_t index = rng() % pages.size();
                    WritePageGuard guard;
                    std::error_code ec;
                    while ((ec = pool.fetch_write(pages[index], guard)) == StorageErrc::no_free_frames) {
                        std::this_thread::yield();
                    }
                    ASSERT_FALSE(ec) << ec.message();
                    std::uint64_t version = 0;
                    ASSERT_TRUE(consistent(guard.data(), pages[index], version));
                    stamp(guard.mutable_data(), pages[index], version + 1);
                    writes[index].fetch_add(1);
                }
            });
        }
        for (auto& thread : threads) {
            thread.join();
        }
    }  // pool destructor flushes
    ASSERT_FALSE(disk->close());

    disk = open_disk(file.path());
    PageBuffer buffer;
    for (std::size_t i = 0; i < pages.size(); ++i) {
        ASSERT_FALSE(disk->read_page(pages[i], buffer.bytes()));
        std::uint64_t version = 0;
        ASSERT_TRUE(consistent(std::as_const(buffer).bytes(), pages[i], version));
        EXPECT_EQ(version, writes[i].load());
    }
}

}  // namespace
}  // namespace blackbox::storage
