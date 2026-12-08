#pragma once

// Internal: positional block I/O on one file. One backend per platform (block_file_win32.cpp,
// block_file_posix.cpp).
//
// All offsets and sizes passed in are multiples of kPageSize. When direct() is true, buffers
// must also be aligned to kPageAlignment. Reads and writes are positional and may be issued
// from several threads at once.

#include "blackbox/storage/disk_manager.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <system_error>

namespace blackbox::storage::detail {

class BlockFile {
public:
    struct OpenResult {
        std::unique_ptr<BlockFile> file;
        bool created{false};  ///< The file did not exist before this call.
    };

    /// Opens for exclusive read/write access. A file another handle has open fails with
    /// StorageErrc::file_locked.
    [[nodiscard]] static OpenResult open(const std::filesystem::path& path, bool create_if_missing,
                                         bool error_if_exists, DirectIo direct_io, std::error_code& ec);

    ~BlockFile();
    BlockFile(const BlockFile&) = delete;
    BlockFile& operator=(const BlockFile&) = delete;

    std::error_code read_at(std::uint64_t offset, std::span<std::byte> buffer) const;
    std::error_code write_at(std::uint64_t offset, std::span<const std::byte> buffer) const;
    std::error_code size(std::uint64_t& out) const;
    /// Grows or shrinks the file. Grown space reads as zero.
    std::error_code resize(std::uint64_t bytes) const;
    /// Flushes data and metadata to stable storage.
    std::error_code sync() const;

    [[nodiscard]] bool direct() const noexcept { return direct_; }

private:
    BlockFile(std::intptr_t handle, bool direct) noexcept : handle_(handle), direct_(direct) {}

    std::intptr_t handle_;  ///< Win32 HANDLE or POSIX file descriptor.
    bool direct_;
};

}  // namespace blackbox::storage::detail
