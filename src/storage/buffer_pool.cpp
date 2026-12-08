#include "blackbox/storage/buffer_pool.hpp"

#include <limits>
#include <stdexcept>
#include <utility>

namespace blackbox::storage {

namespace detail {

struct Frame {
    explicit Frame(FrameId frame_id) : id(frame_id) {}

    const FrameId id;
    PageBuffer data;
    std::shared_mutex latch;
    /// Written under the pool mutex (and, while loading, the exclusive latch). Fetchers that
    /// waited on the latch re-check it to learn whether the load they waited for succeeded.
    std::atomic<PageId> page_id{kInvalidPageId};
    std::atomic<bool> dirty{false};
    /// First LSN that dirtied the page since it was last written; kNoRecoveryLsn if none.
    std::atomic<std::uint64_t> rec_lsn{kNoRecoveryLsn};
    std::uint32_t pins{0};       // guarded by BufferPoolManager::mutex_
    std::error_code load_error;  // guarded by latch
};

/// Latches a frame just taken from the free list or the replacer, with the pool mutex held.
/// Only pinned frames are ever latched and this one is unpinned, so nobody holds or waits on
/// the latch and try_lock succeeds (std::shared_mutex::try_lock may fail spuriously, hence the
/// fallback). The non-blocking form matters for lock-order analysis: latch holders take the
/// pool mutex (unpin, fetching the next page of a scan), and a blocking pool mutex -> latch
/// acquisition here is the reverse edge ThreadSanitizer reports as lock-order-inversion.
namespace {
void latch_unpinned(Frame& frame) {
    if (!frame.latch.try_lock()) {
        frame.latch.lock();
    }
}
}  // namespace

}  // namespace detail

using detail::Frame;

// ----------------------------------------------------------------------------------------------
// Guards
// ----------------------------------------------------------------------------------------------

ReadPageGuard::ReadPageGuard(ReadPageGuard&& other) noexcept
    : pool_(std::exchange(other.pool_, nullptr)),
      frame_(std::exchange(other.frame_, nullptr)),
      page_id_(std::exchange(other.page_id_, kInvalidPageId)) {}

ReadPageGuard& ReadPageGuard::operator=(ReadPageGuard&& other) noexcept {
    if (this != &other) {
        drop();
        pool_ = std::exchange(other.pool_, nullptr);
        frame_ = std::exchange(other.frame_, nullptr);
        page_id_ = std::exchange(other.page_id_, kInvalidPageId);
    }
    return *this;
}

ConstPageSpan ReadPageGuard::data() const noexcept { return std::as_const(frame_->data).bytes(); }

void ReadPageGuard::drop() noexcept {
    if (frame_ == nullptr) {
        return;
    }
    frame_->latch.unlock_shared();
    pool_->unpin(*frame_);
    pool_ = nullptr;
    frame_ = nullptr;
    page_id_ = kInvalidPageId;
}

WritePageGuard::WritePageGuard(WritePageGuard&& other) noexcept
    : pool_(std::exchange(other.pool_, nullptr)),
      frame_(std::exchange(other.frame_, nullptr)),
      page_id_(std::exchange(other.page_id_, kInvalidPageId)),
      dirty_(std::exchange(other.dirty_, false)) {}

WritePageGuard& WritePageGuard::operator=(WritePageGuard&& other) noexcept {
    if (this != &other) {
        drop();
        pool_ = std::exchange(other.pool_, nullptr);
        frame_ = std::exchange(other.frame_, nullptr);
        page_id_ = std::exchange(other.page_id_, kInvalidPageId);
        dirty_ = std::exchange(other.dirty_, false);
    }
    return *this;
}

ConstPageSpan WritePageGuard::data() const noexcept { return std::as_const(frame_->data).bytes(); }

void WritePageGuard::note_recovery_lsn(std::uint64_t lsn) noexcept {
    std::uint64_t expected = kNoRecoveryLsn;
    frame_->rec_lsn.compare_exchange_strong(expected, lsn, std::memory_order_acq_rel);
}

PageSpan WritePageGuard::mutable_data() noexcept {
    dirty_ = true;
    return frame_->data.bytes();
}

void WritePageGuard::drop() noexcept {
    if (frame_ == nullptr) {
        return;
    }
    if (dirty_) {
        frame_->dirty.store(true, std::memory_order_release);  // before unlatching: see header
    }
    frame_->latch.unlock();
    pool_->unpin(*frame_);
    pool_ = nullptr;
    frame_ = nullptr;
    page_id_ = kInvalidPageId;
    dirty_ = false;
}

// ----------------------------------------------------------------------------------------------
// Pool
// ----------------------------------------------------------------------------------------------

BufferPoolManager::BufferPoolManager(PageStore& store, std::size_t frame_count, std::size_t lru_k)
    : store_(store), replacer_(frame_count, lru_k == 0 ? 1 : lru_k) {
    if (frame_count == 0 || lru_k == 0) {
        throw std::invalid_argument("BufferPoolManager: frame_count and lru_k must be positive");
    }
    if (frame_count > std::numeric_limits<FrameId>::max()) {
        throw std::invalid_argument("BufferPoolManager: too many frames");
    }
    frames_.reserve(frame_count);
    for (std::size_t i = 0; i < frame_count; ++i) {
        frames_.push_back(std::make_unique<Frame>(static_cast<FrameId>(i)));
        free_list_.push_back(static_cast<FrameId>(i));
    }
}

BufferPoolManager::~BufferPoolManager() { static_cast<void>(flush_all()); }

std::error_code BufferPoolManager::take_frame(FrameId& out) {
    if (!free_list_.empty()) {
        out = free_list_.front();
        free_list_.pop_front();
        return {};
    }
    const std::optional<FrameId> victim = replacer_.evict();
    if (!victim) {
        return StorageErrc::no_free_frames;
    }
    Frame& frame = *frames_[*victim];
    const PageId old_page = frame.page_id.load(std::memory_order_relaxed);
    // No pins means no latch holders, so the bytes are stable without latching.
    if (frame.dirty.load(std::memory_order_acquire)) {
        if (std::error_code ec = write_to_store(old_page, std::as_const(frame.data).bytes())) {
            // Keep the page cached and dirty; it stays a candidate for later.
            replacer_.record_access(*victim);
            replacer_.set_evictable(*victim, true);
            return ec;
        }
        frame.dirty.store(false, std::memory_order_relaxed);
        dirty_writebacks_.fetch_add(1, std::memory_order_relaxed);
    }
    frame.rec_lsn.store(kNoRecoveryLsn, std::memory_order_relaxed);
    page_table_.erase(old_page);
    frame.page_id.store(kInvalidPageId, std::memory_order_relaxed);
    evictions_.fetch_add(1, std::memory_order_relaxed);
    out = *victim;
    return {};
}

std::error_code BufferPoolManager::fetch(PageId id, Mode mode, Frame*& out) {
    std::unique_lock lock(mutex_);
    if (const auto it = page_table_.find(id); it != page_table_.end()) {
        Frame& frame = *frames_[it->second];
        ++frame.pins;
        replacer_.record_access(frame.id);
        replacer_.set_evictable(frame.id, false);
        lock.unlock();
        hits_.fetch_add(1, std::memory_order_relaxed);

        if (mode == Mode::try_read) {
            if (!frame.latch.try_lock_shared()) {
                unpin(frame);
                return StorageErrc::would_block;
            }
        } else if (mode == Mode::read) {
            frame.latch.lock_shared();
        } else {
            frame.latch.lock();
        }
        if (frame.page_id.load(std::memory_order_acquire) != id) {
            // The load we waited for failed.
            const std::error_code ec = frame.load_error;
            if (mode != Mode::write) {
                frame.latch.unlock_shared();
            } else {
                frame.latch.unlock();
            }
            unpin(frame);
            return ec;
        }
        out = &frame;
        return {};
    }

    misses_.fetch_add(1, std::memory_order_relaxed);
    FrameId frame_id = 0;
    if (std::error_code ec = take_frame(frame_id)) {
        return ec;
    }
    Frame& frame = *frames_[frame_id];
    detail::latch_unpinned(frame);
    frame.load_error.clear();
    frame.page_id.store(id, std::memory_order_relaxed);
    frame.dirty.store(false, std::memory_order_relaxed);
    frame.rec_lsn.store(kNoRecoveryLsn, std::memory_order_relaxed);
    frame.pins = 1;
    page_table_.emplace(id, frame_id);
    replacer_.record_access(frame_id);
    lock.unlock();

    if (std::error_code ec = store_.read_page(id, frame.data.bytes())) {
        frame.load_error = ec;
        {
            const std::lock_guard relock(mutex_);
            page_table_.erase(id);
            frame.page_id.store(kInvalidPageId, std::memory_order_relaxed);
            replacer_.remove(frame_id);
        }
        frame.latch.unlock();  // publishes page_id and load_error to waiters
        unpin(frame);          // the last pin returns the frame to the free list
        return ec;
    }
    if (mode != Mode::write) {
        // Downgrade. std::shared_mutex has no atomic downgrade, so a writer may take the latch
        // in the gap. The page is fully loaded, so that is harmless, but re-locking may then
        // block. A try_read caller must never block: it latches against the usual order (a
        // scan holding a leaf while taking its right neighbour), so blocking here can complete
        // a deadlock cycle with a merge that holds the neighbour and waits for the leaf.
        // Found by the stress suite in Release builds.
        frame.latch.unlock();
        if (mode == Mode::try_read) {
            if (!frame.latch.try_lock_shared()) {
                unpin(frame);  // the page stays cached; the caller backs off and retries
                return StorageErrc::would_block;
            }
        } else {
            frame.latch.lock_shared();
        }
    }
    out = &frame;
    return {};
}

void BufferPoolManager::unpin(Frame& frame) noexcept {
    const std::lock_guard lock(mutex_);
    if (--frame.pins != 0) {
        return;
    }
    if (frame.page_id.load(std::memory_order_relaxed) == kInvalidPageId) {
        free_list_.push_back(frame.id);  // orphaned by a failed load
    } else {
        replacer_.set_evictable(frame.id, true);
    }
}

std::error_code BufferPoolManager::fetch_read(PageId id, ReadPageGuard& guard) {
    guard.drop();
    Frame* frame = nullptr;
    if (std::error_code ec = fetch(id, Mode::read, frame)) {
        return ec;
    }
    guard = ReadPageGuard(this, frame, id);
    return {};
}

std::error_code BufferPoolManager::try_fetch_read(PageId id, ReadPageGuard& guard) {
    guard.drop();
    Frame* frame = nullptr;
    if (std::error_code ec = fetch(id, Mode::try_read, frame)) {
        return ec;
    }
    guard = ReadPageGuard(this, frame, id);
    return {};
}

std::error_code BufferPoolManager::fetch_write(PageId id, WritePageGuard& guard) {
    guard.drop();
    Frame* frame = nullptr;
    if (std::error_code ec = fetch(id, Mode::write, frame)) {
        return ec;
    }
    guard = WritePageGuard(this, frame, id);
    return {};
}

std::error_code BufferPoolManager::new_page(PageId& id, WritePageGuard& guard) {
    guard.drop();
    PageId page = kInvalidPageId;
    if (std::error_code ec = store_.allocate_page(page)) {
        return ec;
    }
    std::unique_lock lock(mutex_);
    FrameId frame_id = 0;
    if (std::error_code ec = take_frame(frame_id)) {
        lock.unlock();
        static_cast<void>(store_.deallocate_page(page));
        return ec;
    }
    Frame& frame = *frames_[frame_id];
    detail::latch_unpinned(frame);
    frame.load_error.clear();
    frame.data.fill(std::byte{0});
    frame.page_id.store(page, std::memory_order_relaxed);
    frame.dirty.store(true, std::memory_order_relaxed);  // the store has never seen it
    frame.rec_lsn.store(kNoRecoveryLsn, std::memory_order_relaxed);
    frame.pins = 1;
    page_table_.emplace(page, frame_id);
    replacer_.record_access(frame_id);
    lock.unlock();

    id = page;
    guard = WritePageGuard(this, &frame, page);
    guard.mark_dirty();
    return {};
}

std::error_code BufferPoolManager::delete_page(PageId id) {
    const std::lock_guard lock(mutex_);
    if (const auto it = page_table_.find(id); it != page_table_.end()) {
        Frame& frame = *frames_[it->second];
        if (frame.pins != 0) {
            return StorageErrc::page_pinned;
        }
        page_table_.erase(it);
        replacer_.remove(frame.id);
        frame.page_id.store(kInvalidPageId, std::memory_order_relaxed);
        frame.dirty.store(false, std::memory_order_relaxed);
        frame.rec_lsn.store(kNoRecoveryLsn, std::memory_order_relaxed);
        free_list_.push_back(frame.id);
    }
    return store_.deallocate_page(id);
}

std::error_code BufferPoolManager::flush_frame(Frame& frame, PageId id) {
    const std::shared_lock latch(frame.latch);
    if (frame.page_id.load(std::memory_order_acquire) != id) {
        return {};  // its load failed; nothing to write
    }
    if (!frame.dirty.exchange(false, std::memory_order_acq_rel)) {
        return {};
    }
    if (std::error_code ec = write_to_store(id, std::as_const(frame.data).bytes())) {
        frame.dirty.store(true, std::memory_order_release);
        return ec;
    }
    // Still under the shared latch: no writer can have set a newer recovery LSN meanwhile.
    frame.rec_lsn.store(kNoRecoveryLsn, std::memory_order_release);
    flushes_.fetch_add(1, std::memory_order_relaxed);
    return {};
}

std::error_code BufferPoolManager::flush_page(PageId id) {
    Frame* frame = nullptr;
    {
        const std::lock_guard lock(mutex_);
        const auto it = page_table_.find(id);
        if (it == page_table_.end()) {
            return {};
        }
        frame = frames_[it->second].get();
        ++frame->pins;  // keeps it from being evicted while we wait for the latch
        replacer_.set_evictable(frame->id, false);
    }
    const std::error_code ec = flush_frame(*frame, id);
    unpin(*frame);
    return ec;
}

std::error_code BufferPoolManager::flush_all() {
    std::vector<PageId> pages;
    {
        const std::lock_guard lock(mutex_);
        pages.reserve(page_table_.size());
        for (const auto& [page, frame] : page_table_) {
            pages.push_back(page);
        }
    }
    std::error_code first;
    for (const PageId page : pages) {
        const std::error_code ec = flush_page(page);
        if (ec && !first) {
            first = ec;
        }
    }
    const std::error_code synced = store_.sync();
    return first ? first : synced;
}

std::error_code BufferPoolManager::write_to_store(PageId id, ConstPageSpan data) {
    if (barrier_ != nullptr) {
        if (std::error_code ec = barrier_->before_page_write(id, data)) {
            return ec;
        }
    }
    return store_.write_page(id, data);
}

std::vector<std::pair<PageId, std::uint64_t>> BufferPoolManager::dirty_page_table() const {
    const std::lock_guard lock(mutex_);
    std::vector<std::pair<PageId, std::uint64_t>> table;
    for (const auto& [page, frame_id] : page_table_) {
        const std::uint64_t rec = frames_[frame_id]->rec_lsn.load(std::memory_order_acquire);
        if (rec != kNoRecoveryLsn) {
            table.emplace_back(page, rec);
        }
    }
    return table;
}

std::error_code BufferPoolManager::simulate_crash() {
    const std::lock_guard lock(mutex_);
    for (const auto& frame : frames_) {
        if (frame->pins != 0) {
            return StorageErrc::page_pinned;
        }
    }
    page_table_.clear();
    free_list_.clear();
    for (const auto& frame : frames_) {
        replacer_.remove(frame->id);
        frame->page_id.store(kInvalidPageId, std::memory_order_relaxed);
        frame->dirty.store(false, std::memory_order_relaxed);
        frame->rec_lsn.store(kNoRecoveryLsn, std::memory_order_relaxed);
        frame->data.fill(std::byte{0});
        free_list_.push_back(frame->id);
    }
    return {};
}

std::size_t BufferPoolManager::free_frames() const {
    const std::lock_guard lock(mutex_);
    return free_list_.size();
}

std::optional<std::uint32_t> BufferPoolManager::pin_count(PageId id) const {
    const std::lock_guard lock(mutex_);
    const auto it = page_table_.find(id);
    if (it == page_table_.end()) {
        return std::nullopt;
    }
    return frames_[it->second]->pins;
}

bool BufferPoolManager::is_dirty(PageId id) const {
    const std::lock_guard lock(mutex_);
    const auto it = page_table_.find(id);
    return it != page_table_.end() && frames_[it->second]->dirty.load(std::memory_order_acquire);
}

BufferPoolStats BufferPoolManager::stats() const {
    BufferPoolStats stats;
    stats.hits = hits_.load(std::memory_order_relaxed);
    stats.misses = misses_.load(std::memory_order_relaxed);
    stats.evictions = evictions_.load(std::memory_order_relaxed);
    stats.dirty_writebacks = dirty_writebacks_.load(std::memory_order_relaxed);
    stats.flushes = flushes_.load(std::memory_order_relaxed);
    return stats;
}

}  // namespace blackbox::storage
