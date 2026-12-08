#pragma once

// ObjectStore: the whole-object storage an Iceberg warehouse lives on (local disk, or an
// S3-like store), addressed by location strings.
//
// Iceberg needs exactly one atomic primitive, put_if_absent(): it publishes a new table
// metadata version and fails with already_exists if another writer got there first. Every
// other object (data files, manifests, manifest lists) is written once, under a fresh unique
// name, before the commit that makes it reachable. Writes are durable when they return.
//
// MemoryObjectStore is portable and can fail writes after a budget runs out, so tests can
// crash at an exact point. DirectoryObjectStore (Win32 and POSIX) maps locations under a root
// prefix to files under a directory:
//   * write() goes to a temp file, flushes it (FlushFileBuffers; fsync or F_FULLFSYNC), then
//     moves it over the target (MoveFileEx(REPLACE_EXISTING | WRITE_THROUGH); rename() plus an
//     fsync of the directory);
//   * put_if_absent() does the same but refuses an existing target (MoveFileEx without
//     REPLACE_EXISTING; link()), so it fails if the target exists — atomically, against other
//     processes too.

#include "blackbox/storage/storage_error.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <system_error>
#include <vector>

namespace blackbox::storage::iceberg {

class ObjectStore {
public:
    ObjectStore() = default;
    virtual ~ObjectStore() = default;
    ObjectStore(const ObjectStore&) = delete;
    ObjectStore& operator=(const ObjectStore&) = delete;

    /// not_found if the object does not exist.
    virtual std::error_code read(const std::string& location, std::vector<std::byte>& out) = 0;
    /// Creates or replaces the object.
    virtual std::error_code write(const std::string& location, std::span<const std::byte> data) = 0;
    /// Creates the object only if it does not exist (already_exists otherwise). Atomic.
    virtual std::error_code put_if_absent(const std::string& location, std::span<const std::byte> data) = 0;
    virtual std::error_code remove(const std::string& location) = 0;
    /// Locations of every object whose location starts with `prefix`, sorted.
    virtual std::error_code list(const std::string& prefix, std::vector<std::string>& out) = 0;
    [[nodiscard]] virtual bool exists(const std::string& location) = 0;
};

class MemoryObjectStore final : public ObjectStore {
public:
    std::error_code read(const std::string& location, std::vector<std::byte>& out) override;
    std::error_code write(const std::string& location, std::span<const std::byte> data) override;
    std::error_code put_if_absent(const std::string& location, std::span<const std::byte> data) override;
    std::error_code remove(const std::string& location) override;
    std::error_code list(const std::string& prefix, std::vector<std::string>& out) override;
    [[nodiscard]] bool exists(const std::string& location) override;

    /// Allow `writes` more successful write/put_if_absent calls (-1 = unlimited). Later ones
    /// fail with simulated_crash and store nothing.
    void set_write_budget(std::int64_t writes) noexcept { budget_.store(writes); }
    [[nodiscard]] std::size_t object_count() const;
    [[nodiscard]] std::uint64_t writes() const noexcept { return writes_.load(); }

private:
    bool take_write();

    mutable std::mutex mutex_;
    std::map<std::string, std::vector<std::byte>> objects_;
    std::atomic<std::int64_t> budget_{-1};
    std::atomic<std::uint64_t> writes_{0};
};

class DirectoryObjectStore final : public ObjectStore {
public:
    /// Locations must start with `root_location` (for example "C:/lake" or "s3://bucket/lake");
    /// the rest of the location, split on '/', is the path under `root_directory`.
    DirectoryObjectStore(std::string root_location, std::filesystem::path root_directory);

    std::error_code read(const std::string& location, std::vector<std::byte>& out) override;
    std::error_code write(const std::string& location, std::span<const std::byte> data) override;
    std::error_code put_if_absent(const std::string& location, std::span<const std::byte> data) override;
    std::error_code remove(const std::string& location) override;
    std::error_code list(const std::string& prefix, std::vector<std::string>& out) override;
    [[nodiscard]] bool exists(const std::string& location) override;

private:
    std::error_code path_of(const std::string& location, std::filesystem::path& out) const;
    std::error_code publish(const std::string& location, std::span<const std::byte> data, bool replace);

    std::string root_location_;
    std::filesystem::path root_directory_;
    std::atomic<std::uint64_t> temp_counter_{0};
};

}  // namespace blackbox::storage::iceberg
