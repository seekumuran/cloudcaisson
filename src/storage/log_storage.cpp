#include "blackbox/storage/log_storage.hpp"

#include <algorithm>
#include <cstring>
#include <thread>

namespace blackbox::storage {

std::error_code MemoryLogStorage::read_at(std::uint64_t offset, std::span<std::byte> out, std::size_t& read) {
    const std::lock_guard lock(mutex_);
    read = 0;
    if (offset >= bytes_.size()) {
        return {};
    }
    read = static_cast<std::size_t>(std::min<std::uint64_t>(out.size(), bytes_.size() - offset));
    std::memcpy(out.data(), bytes_.data() + offset, read);
    return {};
}

std::error_code MemoryLogStorage::write_at(std::uint64_t offset, std::span<const std::byte> data) {
    if (fail_writes_.load(std::memory_order_relaxed)) {
        return StorageErrc::injected_io_error;
    }
    const std::lock_guard lock(mutex_);
    if (offset > bytes_.size()) {
        return StorageErrc::invalid_argument;
    }
    const std::size_t end = static_cast<std::size_t>(offset) + data.size();
    if (end > bytes_.size()) {
        bytes_.resize(end);
    }
    if (!data.empty()) {
        std::memcpy(bytes_.data() + offset, data.data(), data.size());
    }
    writes_.fetch_add(1, std::memory_order_relaxed);
    return {};
}

std::error_code MemoryLogStorage::size(std::uint64_t& out) {
    const std::lock_guard lock(mutex_);
    out = bytes_.size();
    return {};
}

std::error_code MemoryLogStorage::truncate(std::uint64_t size) {
    const std::lock_guard lock(mutex_);
    bytes_.resize(static_cast<std::size_t>(size));
    return {};
}

std::error_code MemoryLogStorage::sync() {
    if (const auto delay = sync_delay_us_.load(std::memory_order_relaxed); delay > 0) {
        std::this_thread::sleep_for(std::chrono::microseconds(delay));
    }
    syncs_.fetch_add(1, std::memory_order_relaxed);
    return {};
}

std::vector<std::byte> MemoryLogStorage::contents() const {
    const std::lock_guard lock(mutex_);
    return bytes_;
}

void MemoryLogStorage::set_byte(std::uint64_t offset, std::byte value) {
    const std::lock_guard lock(mutex_);
    bytes_.at(static_cast<std::size_t>(offset)) = value;
}

}  // namespace blackbox::storage
