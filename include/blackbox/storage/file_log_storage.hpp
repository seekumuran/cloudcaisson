#pragma once

// FileLogStorage: LogStorage on a regular file, opened for exclusive access. Writes go through
// the OS page cache (so they survive a killed process) and sync() flushes them to stable
// storage. Win32 only for now, like DiskManager (BLACKBOX_STORAGE_HAS_DISK_MANAGER).

#include "blackbox/storage/log_storage.hpp"

#include <filesystem>
#include <memory>

namespace blackbox::storage {

namespace detail {
class BlockFile;
}  // namespace detail

class FileLogStorage final : public LogStorage {
public:
    /// Opens or creates the file. Returns null and sets `ec` on failure.
    [[nodiscard]] static std::unique_ptr<FileLogStorage> open(const std::filesystem::path& path, std::error_code& ec);
    ~FileLogStorage() override;

    std::error_code read_at(std::uint64_t offset, std::span<std::byte> out, std::size_t& read) override;
    std::error_code write_at(std::uint64_t offset, std::span<const std::byte> data) override;
    std::error_code size(std::uint64_t& out) override;
    std::error_code truncate(std::uint64_t size) override;
    std::error_code sync() override;

private:
    explicit FileLogStorage(std::unique_ptr<detail::BlockFile> file);

    std::unique_ptr<detail::BlockFile> file_;
};

}  // namespace blackbox::storage
