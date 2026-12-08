#include "blackbox/storage/page_store.hpp"

#include <cstring>
#include <thread>
#include <utility>

namespace blackbox::storage {

std::error_code MemoryPageStore::allocate_page(PageId& out) {
    const std::lock_guard lock(mutex_);
    PageId id = next_id_;
    if (!free_ids_.empty()) {
        id = *free_ids_.begin();
        free_ids_.erase(free_ids_.begin());
    } else {
        ++next_id_;
    }
    pages_[id] = std::make_unique<PageBuffer>();
    out = id;
    return {};
}

std::error_code MemoryPageStore::deallocate_page(PageId page) {
    const std::lock_guard lock(mutex_);
    if (pages_.erase(page) == 0) {
        return StorageErrc::page_not_allocated;
    }
    free_ids_.insert(page);
    return {};
}

std::error_code MemoryPageStore::read_page(PageId page, PageSpan out) {
    if (options_.yield_on_io) {
        std::this_thread::yield();
    }
    const std::lock_guard lock(mutex_);
    if (failing_reads_.contains(page)) {
        return StorageErrc::injected_io_error;
    }
    const auto it = pages_.find(page);
    if (it == pages_.end()) {
        return StorageErrc::page_not_allocated;
    }
    std::memcpy(out.data(), it->second->data(), kPageSize);
    reads_.fetch_add(1, std::memory_order_relaxed);
    return {};
}

std::error_code MemoryPageStore::write_page(PageId page, ConstPageSpan data) {
    if (options_.yield_on_io) {
        std::this_thread::yield();
    }
    if (fail_writes_.load(std::memory_order_relaxed)) {
        return StorageErrc::injected_io_error;
    }
    const std::lock_guard lock(mutex_);
    const auto it = pages_.find(page);
    if (it == pages_.end()) {
        return StorageErrc::page_not_allocated;
    }
    std::memcpy(it->second->data(), data.data(), kPageSize);
    writes_.fetch_add(1, std::memory_order_relaxed);
    return {};
}

std::error_code MemoryPageStore::sync() {
    syncs_.fetch_add(1, std::memory_order_relaxed);
    return {};
}

void MemoryPageStore::set_read_failure(PageId page, bool fail) {
    const std::lock_guard lock(mutex_);
    if (fail) {
        failing_reads_.insert(page);
    } else {
        failing_reads_.erase(page);
    }
}

std::error_code MemoryPageStore::peek(PageId page, PageSpan out) const {
    const std::lock_guard lock(mutex_);
    const auto it = pages_.find(page);
    if (it == pages_.end()) {
        return StorageErrc::page_not_allocated;
    }
    std::memcpy(out.data(), it->second->data(), kPageSize);
    return {};
}

std::unique_ptr<MemoryPageStore> MemoryPageStore::clone() const {
    const std::lock_guard lock(mutex_);
    auto copy = std::make_unique<MemoryPageStore>(options_);
    for (const auto& [id, page] : pages_) {
        auto buffer = std::make_unique<PageBuffer>();
        std::memcpy(buffer->data(), page->data(), kPageSize);
        copy->pages_.emplace(id, std::move(buffer));
    }
    copy->free_ids_ = free_ids_;
    copy->next_id_ = next_id_;
    return copy;
}

bool MemoryPageStore::contains(PageId page) const {
    const std::lock_guard lock(mutex_);
    return pages_.contains(page);
}

}  // namespace blackbox::storage
