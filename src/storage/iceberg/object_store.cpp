#include "blackbox/storage/iceberg/object_store.hpp"

namespace blackbox::storage::iceberg {

bool MemoryObjectStore::take_write() {
    std::int64_t budget = budget_.load();
    while (budget >= 0) {
        if (budget == 0) {
            return false;
        }
        if (budget_.compare_exchange_weak(budget, budget - 1)) {
            break;
        }
    }
    writes_.fetch_add(1);
    return true;
}

std::error_code MemoryObjectStore::read(const std::string& location, std::vector<std::byte>& out) {
    const std::lock_guard lock(mutex_);
    const auto it = objects_.find(location);
    if (it == objects_.end()) {
        return StorageErrc::not_found;
    }
    out = it->second;
    return {};
}

std::error_code MemoryObjectStore::write(const std::string& location, std::span<const std::byte> data) {
    if (!take_write()) {
        return StorageErrc::simulated_crash;
    }
    const std::lock_guard lock(mutex_);
    objects_[location].assign(data.begin(), data.end());
    return {};
}

std::error_code MemoryObjectStore::put_if_absent(const std::string& location, std::span<const std::byte> data) {
    if (!take_write()) {
        return StorageErrc::simulated_crash;
    }
    const std::lock_guard lock(mutex_);
    const auto [it, inserted] = objects_.try_emplace(location);
    if (!inserted) {
        return StorageErrc::already_exists;
    }
    it->second.assign(data.begin(), data.end());
    return {};
}

std::error_code MemoryObjectStore::remove(const std::string& location) {
    const std::lock_guard lock(mutex_);
    return objects_.erase(location) == 1 ? std::error_code{} : make_error_code(StorageErrc::not_found);
}

std::error_code MemoryObjectStore::list(const std::string& prefix, std::vector<std::string>& out) {
    out.clear();
    const std::lock_guard lock(mutex_);
    for (auto it = objects_.lower_bound(prefix); it != objects_.end() && it->first.starts_with(prefix); ++it) {
        out.push_back(it->first);
    }
    return {};
}

bool MemoryObjectStore::exists(const std::string& location) {
    const std::lock_guard lock(mutex_);
    return objects_.contains(location);
}

std::size_t MemoryObjectStore::object_count() const {
    const std::lock_guard lock(mutex_);
    return objects_.size();
}

}  // namespace blackbox::storage::iceberg
