#pragma once

// PageStore: the page-granular storage interface the buffer pool runs on.
//
// DiskManager is the persistent implementation. MemoryPageStore keeps pages in memory; it is
// portable (unlike DiskManager's block-I/O backends), so the buffer pool and its concurrency
// tests build and run on every platform, including under ThreadSanitizer. It also has
// fault hooks for exercising the buffer pool's I/O error paths.
//
// Implementations must be safe to call from several threads at once.

#include "blackbox/storage/page.hpp"
#include "blackbox/storage/storage_error.hpp"

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <set>
#include <system_error>
#include <unordered_map>

namespace blackbox::storage {

class PageStore {
public:
    PageStore() = default;
    virtual ~PageStore() = default;
    PageStore(const PageStore&) = delete;
    PageStore& operator=(const PageStore&) = delete;

    virtual std::error_code allocate_page(PageId& out) = 0;
    virtual std::error_code deallocate_page(PageId page) = 0;
    virtual std::error_code read_page(PageId page, PageSpan out) = 0;
    virtual std::error_code write_page(PageId page, ConstPageSpan data) = 0;
    /// Makes completed writes durable.
    virtual std::error_code sync() = 0;
};

class MemoryPageStore final : public PageStore {
public:
    struct Options {
        /// Yield the thread inside every read and write, widening race windows in stress tests.
        bool yield_on_io{false};
    };

    MemoryPageStore() : MemoryPageStore(Options{}) {}
    explicit MemoryPageStore(Options options) : options_(options) {}

    /// Returns the lowest free page id, starting at 0. New pages read as zero.
    std::error_code allocate_page(PageId& out) override;
    std::error_code deallocate_page(PageId page) override;
    std::error_code read_page(PageId page, PageSpan out) override;
    std::error_code write_page(PageId page, ConstPageSpan data) override;
    std::error_code sync() override;

    // --- test hooks ---------------------------------------------------------------------
    /// While set, reads of `page` fail with injected_io_error.
    void set_read_failure(PageId page, bool fail);
    /// While set, every write fails with injected_io_error.
    void set_write_failure(bool fail) noexcept { fail_writes_.store(fail, std::memory_order_relaxed); }
    /// Copies a page without counting it as a read.
    std::error_code peek(PageId page, PageSpan out) const;
    [[nodiscard]] bool contains(PageId page) const;
    /// Every page (and the allocator state) copied at one instant: a crash image. Pair it
    /// with a log copy taken *afterwards*, so every page in the image satisfies the WAL rule
    /// against that log.
    [[nodiscard]] std::unique_ptr<MemoryPageStore> clone() const;
    [[nodiscard]] std::uint64_t reads() const noexcept { return reads_.load(std::memory_order_relaxed); }
    [[nodiscard]] std::uint64_t writes() const noexcept { return writes_.load(std::memory_order_relaxed); }
    [[nodiscard]] std::uint64_t syncs() const noexcept { return syncs_.load(std::memory_order_relaxed); }

private:
    Options options_;
    mutable std::mutex mutex_;
    std::unordered_map<PageId, std::unique_ptr<PageBuffer>> pages_;
    std::set<PageId> free_ids_;
    std::set<PageId> failing_reads_;
    PageId next_id_{0};
    std::atomic<bool> fail_writes_{false};
    std::atomic<std::uint64_t> reads_{0};
    std::atomic<std::uint64_t> writes_{0};
    std::atomic<std::uint64_t> syncs_{0};
};

}  // namespace blackbox::storage
