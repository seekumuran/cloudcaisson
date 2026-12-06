#pragma once

// BufferPoolManager: a fixed set of in-memory page frames caching a PageStore.
//
// Access goes through RAII guards. A guard pins its page, so it cannot be evicted, and holds
// the frame's reader-writer latch: ReadPageGuard shares it, WritePageGuard holds it
// exclusively. Dropping or destroying a guard releases the latch and then the pin.
//
// Concurrency design
//   * One pool mutex guards the page table, the free list, the LRU-K replacer and pin
//     counts. It is never held while waiting on a frame latch.
//   * Page reads from the store run outside the pool mutex. The loading thread holds the
//     new frame's latch exclusively until the bytes are in place. Concurrent fetchers of
//     the same page find it in the page table, pin it, and block on the latch until the load
//     finishes. If the load fails they all receive the load's error.
//   * Write-back of a dirty victim runs under the pool mutex. This is simple and leaves no
//     window in which a page lives both in a frame and in flight to the store. The cost is
//     that a dirty eviction stalls other misses for one page write. flush_all() or
//     flush_page() ahead of time keeps victims clean.
//   * The dirty bit is atomic. A WritePageGuard that handed out mutable bytes sets it before
//     unlatching. flush_page() writes under the shared latch and clears the bit under that
//     latch, so no update can slip between the write and the clear.
//
// Lock order: frame latch → pool mutex (guards release their latch before unpinning), and
// the pool mutex never waits on a latch. Taking an exclusive latch under the mutex happens
// only for a frame with no pins, whose latch is necessarily free.
//
// A thread must not fetch a page it already holds a WritePageGuard for (self-deadlock), and
// should acquire multiple latches in a consistent order, as with any latch protocol.

#include "blackbox/storage/lru_k_replacer.hpp"
#include "blackbox/storage/page.hpp"
#include "blackbox/storage/page_store.hpp"
#include "blackbox/storage/storage_error.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

namespace blackbox::storage {

class BufferPoolManager;

/// Called before the pool writes a page to the store (eviction or flush). A write-ahead log
/// installs one to force the log up to the page's LSN first (the WAL rule). An error vetoes
/// the write; the page stays cached and dirty.
class PageWriteBarrier {
public:
    PageWriteBarrier() = default;
    virtual ~PageWriteBarrier() = default;
    PageWriteBarrier(const PageWriteBarrier&) = delete;
    PageWriteBarrier& operator=(const PageWriteBarrier&) = delete;

    virtual std::error_code before_page_write(PageId page, ConstPageSpan data) = 0;
};

/// "Not dirty since the last write" for recovery LSNs.
inline constexpr std::uint64_t kNoRecoveryLsn = 0;

namespace detail {
struct Frame;
}  // namespace detail

/// Shared-latched, pinned access to one page.
class ReadPageGuard {
public:
    ReadPageGuard() noexcept = default;
    ~ReadPageGuard() { drop(); }
    ReadPageGuard(ReadPageGuard&& other) noexcept;
    ReadPageGuard& operator=(ReadPageGuard&& other) noexcept;
    ReadPageGuard(const ReadPageGuard&) = delete;
    ReadPageGuard& operator=(const ReadPageGuard&) = delete;

    [[nodiscard]] bool valid() const noexcept { return frame_ != nullptr; }
    [[nodiscard]] PageId page_id() const noexcept { return page_id_; }
    [[nodiscard]] ConstPageSpan data() const noexcept;
    /// Releases the latch and the pin. Idempotent.
    void drop() noexcept;

private:
    friend class BufferPoolManager;
    ReadPageGuard(BufferPoolManager* pool, detail::Frame* frame, PageId page) noexcept
        : pool_(pool), frame_(frame), page_id_(page) {}

    BufferPoolManager* pool_{nullptr};
    detail::Frame* frame_{nullptr};
    PageId page_id_{kInvalidPageId};
};

/// Exclusively latched, pinned access to one page.
class WritePageGuard {
public:
    WritePageGuard() noexcept = default;
    ~WritePageGuard() { drop(); }
    WritePageGuard(WritePageGuard&& other) noexcept;
    WritePageGuard& operator=(WritePageGuard&& other) noexcept;
    WritePageGuard(const WritePageGuard&) = delete;
    WritePageGuard& operator=(const WritePageGuard&) = delete;

    [[nodiscard]] bool valid() const noexcept { return frame_ != nullptr; }
    [[nodiscard]] PageId page_id() const noexcept { return page_id_; }
    [[nodiscard]] ConstPageSpan data() const noexcept;
    /// Mutable bytes. Marks the page dirty.
    [[nodiscard]] PageSpan mutable_data() noexcept;
    /// Marks the page dirty without touching it.
    void mark_dirty() noexcept { dirty_ = true; }
    /// Records `lsn` as the page's recovery LSN (the first log record that dirtied it since
    /// it was last written) unless it already has one. Call it before appending the log
    /// record for a change, with a value no greater than that record's LSN.
    void note_recovery_lsn(std::uint64_t lsn) noexcept;
    /// Releases the latch and the pin. Idempotent.
    void drop() noexcept;

private:
    friend class BufferPoolManager;
    WritePageGuard(BufferPoolManager* pool, detail::Frame* frame, PageId page) noexcept
        : pool_(pool), frame_(frame), page_id_(page) {}

    BufferPoolManager* pool_{nullptr};
    detail::Frame* frame_{nullptr};
    PageId page_id_{kInvalidPageId};
    bool dirty_{false};
};

struct BufferPoolStats {
    std::uint64_t hits{0};
    std::uint64_t misses{0};
    std::uint64_t evictions{0};
    std::uint64_t dirty_writebacks{0};  ///< Evictions that had to write the victim first.
    std::uint64_t flushes{0};           ///< Page writes by flush_page()/flush_all().
};

class BufferPoolManager {
public:
    /// Throws std::invalid_argument if `frame_count` or `lru_k` is 0.
    BufferPoolManager(PageStore& store, std::size_t frame_count, std::size_t lru_k = 2);
    /// Flushes dirty pages (errors are discarded; call flush_all() first to see them). Every
    /// guard must have been dropped.
    ~BufferPoolManager();
    BufferPoolManager(const BufferPoolManager&) = delete;
    BufferPoolManager& operator=(const BufferPoolManager&) = delete;

    /// Allocates a page in the store and returns it zeroed, dirty and write-latched.
    std::error_code new_page(PageId& id, WritePageGuard& guard);
    std::error_code fetch_read(PageId id, ReadPageGuard& guard);
    /// Like fetch_read, but fails with StorageErrc::would_block instead of waiting when the
    /// cached page is latched exclusively (or still loading). For latch protocols that
    /// acquire against the usual order, like a range scan following leaf siblings.
    std::error_code try_fetch_read(PageId id, ReadPageGuard& guard);
    std::error_code fetch_write(PageId id, WritePageGuard& guard);
    /// Drops the page from the pool and deallocates it in the store. Fails with page_pinned
    /// while any guard (or in-flight load) holds it.
    std::error_code delete_page(PageId id);

    /// Writes the page if it is cached and dirty. Not cached is not an error.
    std::error_code flush_page(PageId id);
    /// Writes every dirty page, then syncs the store. Returns the first error.
    std::error_code flush_all();

    [[nodiscard]] std::size_t frame_count() const noexcept { return frames_.size(); }
    [[nodiscard]] std::size_t free_frames() const;
    /// Pin count of a cached page, nullopt if it is not cached.
    [[nodiscard]] std::optional<std::uint32_t> pin_count(PageId id) const;
    [[nodiscard]] bool is_dirty(PageId id) const;
    [[nodiscard]] BufferPoolStats stats() const;

    /// Installs (or with null removes) the write barrier. Install it before the pool is
    /// shared between threads.
    void set_write_barrier(PageWriteBarrier* barrier) noexcept { barrier_ = barrier; }
    /// (page, recovery LSN) of every cached page that has one: the dirty page table of an
    /// ARIES fuzzy checkpoint.
    [[nodiscard]] std::vector<std::pair<PageId, std::uint64_t>> dirty_page_table() const;
    /// Simulates the process dying: every cached page, dirty or not, is forgotten without
    /// being written. Fails with page_pinned (and changes nothing) while any guard is live.
    std::error_code simulate_crash();

private:
    friend class ReadPageGuard;
    friend class WritePageGuard;

    enum class Mode { read, try_read, write };

    std::error_code fetch(PageId id, Mode mode, detail::Frame*& out);
    /// Takes a free or evicted frame, writing back a dirty victim. Needs mutex_.
    std::error_code take_frame(FrameId& out);
    void unpin(detail::Frame& frame) noexcept;
    std::error_code flush_frame(detail::Frame& frame, PageId id);
    std::error_code write_to_store(PageId id, ConstPageSpan data);

    PageStore& store_;
    PageWriteBarrier* barrier_{nullptr};
    std::vector<std::unique_ptr<detail::Frame>> frames_;

    mutable std::mutex mutex_;
    std::unordered_map<PageId, FrameId> page_table_;
    std::list<FrameId> free_list_;
    LruKReplacer replacer_;

    std::atomic<std::uint64_t> hits_{0};
    std::atomic<std::uint64_t> misses_{0};
    std::atomic<std::uint64_t> evictions_{0};
    std::atomic<std::uint64_t> dirty_writebacks_{0};
    std::atomic<std::uint64_t> flushes_{0};
};

}  // namespace blackbox::storage
