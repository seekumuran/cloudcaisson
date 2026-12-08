#include "blackbox/storage/lsm/file_system.hpp"

#include "blackbox/storage/storage_error.hpp"

#include <utility>

namespace blackbox::storage::lsm {

/// Forwards to the shared bytes, charging the file system's write budget.
class MemoryFileSystem::Handle final : public LogStorage {
public:
    Handle(MemoryFileSystem& fs, std::shared_ptr<MemoryLogStorage> data) : fs_(fs), data_(std::move(data)) {}

    std::error_code read_at(std::uint64_t offset, std::span<std::byte> out, std::size_t& read) override {
        return data_->read_at(offset, out, read);
    }
    std::error_code write_at(std::uint64_t offset, std::span<const std::byte> data) override {
        const std::shared_lock io(fs_.io_mutex_);
        if (!fs_.take_write(data.size())) {
            return StorageErrc::injected_io_error;
        }
        return data_->write_at(offset, data);
    }
    std::error_code size(std::uint64_t& out) override { return data_->size(out); }
    std::error_code truncate(std::uint64_t size) override {
        const std::shared_lock io(fs_.io_mutex_);
        return data_->truncate(size);
    }
    std::error_code sync() override { return data_->sync(); }

private:
    MemoryFileSystem& fs_;
    std::shared_ptr<MemoryLogStorage> data_;
};

bool MemoryFileSystem::take_write(std::size_t bytes) {
    std::int64_t budget = budget_.load();
    while (budget >= 0) {
        if (budget == 0) {
            return false;
        }
        if (budget_.compare_exchange_weak(budget, budget - 1)) {
            break;
        }
    }
    bytes_written_.fetch_add(bytes);
    return true;
}

std::error_code MemoryFileSystem::open(const std::string& name, bool create, std::shared_ptr<LogStorage>& out) {
    const std::shared_lock io(io_mutex_);
    const std::lock_guard lock(mutex_);
    auto it = files_.find(name);
    if (it == files_.end()) {
        if (!create) {
            return StorageErrc::not_found;
        }
        it = files_.emplace(name, Entry{std::make_shared<MemoryLogStorage>()}).first;
    }
    out = std::make_shared<Handle>(*this, it->second.data);
    return {};
}

std::error_code MemoryFileSystem::remove(const std::string& name) {
    const std::shared_lock io(io_mutex_);
    const std::lock_guard lock(mutex_);
    return files_.erase(name) == 1 ? std::error_code{} : make_error_code(StorageErrc::not_found);
}

std::error_code MemoryFileSystem::rename(const std::string& from, const std::string& to) {
    const std::shared_lock io(io_mutex_);
    const std::lock_guard lock(mutex_);
    const auto it = files_.find(from);
    if (it == files_.end()) {
        return StorageErrc::not_found;
    }
    Entry entry = std::move(it->second);
    files_.erase(it);
    files_[to] = std::move(entry);
    return {};
}

std::error_code MemoryFileSystem::list(std::vector<std::string>& names) {
    const std::lock_guard lock(mutex_);
    names.clear();
    for (const auto& [name, entry] : files_) {
        names.push_back(name);
    }
    return {};
}

bool MemoryFileSystem::exists(const std::string& name) {
    const std::lock_guard lock(mutex_);
    return files_.contains(name);
}

std::unique_ptr<MemoryFileSystem> MemoryFileSystem::snapshot() {
    const std::unique_lock io(io_mutex_);
    const std::lock_guard lock(mutex_);
    auto image = std::make_unique<MemoryFileSystem>();
    for (const auto& [name, entry] : files_) {
        auto copy = std::make_shared<MemoryLogStorage>();
        const auto bytes = entry.data->contents();
        static_cast<void>(copy->write_at(0, bytes));
        image->files_.emplace(name, Entry{std::move(copy)});
    }
    return image;
}

std::uint64_t MemoryFileSystem::total_size() {
    const std::lock_guard lock(mutex_);
    std::uint64_t total = 0;
    for (const auto& [name, entry] : files_) {
        std::uint64_t size = 0;
        static_cast<void>(entry.data->size(size));
        total += size;
    }
    return total;
}

}  // namespace blackbox::storage::lsm
