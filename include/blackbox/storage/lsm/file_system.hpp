#pragma once

// The flat directory an LsmTree keeps its files in. Files are LogStorage objects (positional
// byte I/O), reused from the WAL layer.
//
// MemoryFileSystem is portable and outlives engine instances, so tests can kill and reopen
// an engine on the same bytes. Like an OS page cache under kill -9, every completed write
// survives. It can also fail writes after a budget runs out, to crash at an exact point.
// DirectoryFileSystem (Win32, like FileLogStorage) maps names to files in a directory.

#include "blackbox/storage/log_storage.hpp"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <system_error>
#include <vector>

namespace blackbox::storage::lsm {

class FileSystem {
public:
    FileSystem() = default;
    virtual ~FileSystem() = default;
    FileSystem(const FileSystem&) = delete;
    FileSystem& operator=(const FileSystem&) = delete;

    /// Opens `name`, creating it if `create`; not_found otherwise. A file is opened by at most
    /// one handle at a time.
    virtual std::error_code open(const std::string& name, bool create, std::shared_ptr<LogStorage>& out) = 0;
    virtual std::error_code remove(const std::string& name) = 0;
    /// Atomically replaces `to` with `from`.
    virtual std::error_code rename(const std::string& from, const std::string& to) = 0;
    virtual std::error_code list(std::vector<std::string>& names) = 0;
    [[nodiscard]] virtual bool exists(const std::string& name) = 0;
};

class MemoryFileSystem final : public FileSystem {
public:
    std::error_code open(const std::string& name, bool create, std::shared_ptr<LogStorage>& out) override;
    std::error_code remove(const std::string& name) override;
    std::error_code rename(const std::string& from, const std::string& to) override;
    std::error_code list(std::vector<std::string>& names) override;
    [[nodiscard]] bool exists(const std::string& name) override;

    /// Allow `writes` more successful write_at calls across all files (-1 = unlimited).
    void set_write_budget(std::int64_t writes) noexcept { budget_.store(writes); }
    [[nodiscard]] std::uint64_t bytes_written() const noexcept { return bytes_written_.load(); }
    [[nodiscard]] std::uint64_t total_size();
    /// A deep copy of every file at one instant: no write, rename or remove is in flight while
    /// it is taken. That is exactly what a process killed at that instant leaves behind.
    [[nodiscard]] std::unique_ptr<MemoryFileSystem> snapshot();

private:
    class Handle;
    struct Entry {
        std::shared_ptr<MemoryLogStorage> data;
    };
    bool take_write(std::size_t bytes);

    std::shared_mutex io_mutex_;  // shared: every mutation; exclusive: snapshot()
    std::mutex mutex_;
    std::map<std::string, Entry> files_;
    std::atomic<std::int64_t> budget_{-1};
    std::atomic<std::uint64_t> bytes_written_{0};
};

class DirectoryFileSystem final : public FileSystem {
public:
    /// Creates the directory if needed.
    explicit DirectoryFileSystem(std::filesystem::path directory);

    std::error_code open(const std::string& name, bool create, std::shared_ptr<LogStorage>& out) override;
    std::error_code remove(const std::string& name) override;
    std::error_code rename(const std::string& from, const std::string& to) override;
    std::error_code list(std::vector<std::string>& names) override;
    [[nodiscard]] bool exists(const std::string& name) override;

private:
    std::filesystem::path directory_;
};

}  // namespace blackbox::storage::lsm
