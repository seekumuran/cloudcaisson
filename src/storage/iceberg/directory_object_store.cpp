// DirectoryObjectStore. Objects are files; publication writes a temp file, flushes it to stable
// storage, then moves it into place atomically, either replacing the target (write) or refusing
// to (put_if_absent):
//   * Win32: MoveFileEx, with MOVEFILE_REPLACE_EXISTING for write, and MOVEFILE_WRITE_THROUGH.
//   * POSIX: rename() for write (atomic replace); link() for put_if_absent (atomic, fails with
//     EEXIST, and works on every POSIX file system, unlike renameat2/renamex_np), after which
//     the temp name is unlinked. The parent directory is fsynced so the new name is durable too.

#include "blackbox/storage/iceberg/object_store.hpp"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#endif

#include <algorithm>
#include <fstream>
#include <iterator>
#include <utility>

namespace blackbox::storage::iceberg {

namespace {

#if defined(_WIN32)
std::error_code last_error() { return {static_cast<int>(::GetLastError()), std::system_category()}; }

class Handle {
public:
    explicit Handle(HANDLE handle) noexcept : handle_(handle) {}
    ~Handle() {
        if (handle_ != INVALID_HANDLE_VALUE) {
            ::CloseHandle(handle_);
        }
    }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    [[nodiscard]] HANDLE get() const noexcept { return handle_; }
    [[nodiscard]] bool valid() const noexcept { return handle_ != INVALID_HANDLE_VALUE; }

private:
    HANDLE handle_;
};

std::uint64_t process_id() noexcept { return ::GetCurrentProcessId(); }

/// Writes `data` to the new file `temp`, flushes it, and moves it to `path`.
std::error_code publish_file(const std::filesystem::path& temp, const std::filesystem::path& path,
                             std::span<const std::byte> data, bool replace) {
    std::error_code ec;
    {
        Handle file(::CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
        if (!file.valid()) {
            return last_error();
        }
        std::size_t written = 0;
        while (written < data.size()) {
            const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(data.size() - written, 1u << 30));
            DWORD done = 0;
            if (::WriteFile(file.get(), data.data() + written, chunk, &done, nullptr) == 0) {
                ec = last_error();
                break;
            }
            written += done;
        }
        if (!ec && ::FlushFileBuffers(file.get()) == 0) {
            ec = last_error();
        }
    }
    if (!ec) {
        const DWORD flags = MOVEFILE_WRITE_THROUGH | (replace ? MOVEFILE_REPLACE_EXISTING : 0);
        if (::MoveFileExW(temp.c_str(), path.c_str(), flags) == 0) {
            const DWORD error = ::GetLastError();
            ec = (error == ERROR_ALREADY_EXISTS || error == ERROR_FILE_EXISTS)
                     ? make_error_code(StorageErrc::already_exists)
                     : std::error_code(static_cast<int>(error), std::system_category());
        }
    }
    if (ec) {
        ::DeleteFileW(temp.c_str());
    }
    return ec;
}
#else
std::error_code errno_error(int error) { return {error, std::generic_category()}; }

std::uint64_t process_id() noexcept { return static_cast<std::uint64_t>(::getpid()); }

/// fsync, or F_FULLFSYNC on macOS (where fsync does not flush the drive's write cache).
int full_sync(int fd) noexcept {
#if defined(__APPLE__) && defined(F_FULLFSYNC)
    if (::fcntl(fd, F_FULLFSYNC) == 0) {
        return 0;
    }
#endif
    int rc = -1;
    do {
        rc = ::fsync(fd);
    } while (rc != 0 && errno == EINTR);
    return rc;
}

/// Makes a rename or link inside `directory` durable.
std::error_code sync_directory(const std::filesystem::path& directory) {
    const int fd = ::open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) {
        return errno_error(errno);
    }
    const int rc = full_sync(fd);
    const int error = errno;
    ::close(fd);
    // Some file systems refuse fsync on a directory; the rename is then as durable as it gets.
    return rc == 0 || error == EINVAL || error == ENOTSUP ? std::error_code{} : errno_error(error);
}

/// Writes `data` to the new file `temp`, flushes it, and moves it to `path`.
std::error_code publish_file(const std::filesystem::path& temp, const std::filesystem::path& path,
                             std::span<const std::byte> data, bool replace) {
    int fd = -1;
    do {
        fd = ::open(temp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0) {
        return errno_error(errno);
    }
    std::error_code ec;
    std::size_t written = 0;
    while (written < data.size()) {
        const ssize_t done =
            ::write(fd, data.data() + written, std::min<std::size_t>(data.size() - written, std::size_t{1} << 30));
        if (done < 0) {
            if (errno == EINTR) {
                continue;
            }
            ec = errno_error(errno);
            break;
        }
        written += static_cast<std::size_t>(done);
    }
    if (!ec && full_sync(fd) != 0) {
        ec = errno_error(errno);
    }
    ::close(fd);
    if (!ec) {
        if (replace) {
            if (::rename(temp.c_str(), path.c_str()) != 0) {
                ec = errno_error(errno);
            }
        } else if (::link(temp.c_str(), path.c_str()) != 0) {
            ec = errno == EEXIST ? make_error_code(StorageErrc::already_exists) : errno_error(errno);
        } else {
            ::unlink(temp.c_str());  // the object now lives under its final name
        }
    }
    if (ec) {
        ::unlink(temp.c_str());
        return ec;
    }
    return sync_directory(path.parent_path());
}
#endif

}  // namespace

DirectoryObjectStore::DirectoryObjectStore(std::string root_location, std::filesystem::path root_directory)
    : root_location_(std::move(root_location)), root_directory_(std::move(root_directory)) {
    if (!root_location_.empty() && root_location_.back() == '/') {
        root_location_.pop_back();
    }
}

std::error_code DirectoryObjectStore::path_of(const std::string& location, std::filesystem::path& out) const {
    if (!location.starts_with(root_location_) || location.size() <= root_location_.size() + 1 ||
        location[root_location_.size()] != '/') {
        return StorageErrc::invalid_argument;
    }
    out = root_directory_;
    std::size_t at = root_location_.size() + 1;
    while (at <= location.size()) {
        const std::size_t slash = std::min(location.find('/', at), location.size());
        const std::string part = location.substr(at, slash - at);
        if (part.empty() || part == "." || part == "..") {
            return StorageErrc::invalid_argument;  // keep every location inside the root
        }
        out /= std::filesystem::path(std::u8string(part.begin(), part.end()));
        at = slash + 1;
    }
    return {};
}

std::error_code DirectoryObjectStore::read(const std::string& location, std::vector<std::byte>& out) {
    std::filesystem::path path;
    if (std::error_code ec = path_of(location, path)) {
        return ec;
    }
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return StorageErrc::not_found;
    }
    const std::vector<char> raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (in.bad()) {
        return StorageErrc::short_read;
    }
    out.resize(raw.size());
    std::transform(raw.begin(), raw.end(), out.begin(), [](char c) { return static_cast<std::byte>(c); });
    return {};
}

std::error_code DirectoryObjectStore::publish(const std::string& location, std::span<const std::byte> data,
                                              bool replace) {
    std::filesystem::path path;
    if (std::error_code ec = path_of(location, path)) {
        return ec;
    }
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    if (ec) {
        return ec;
    }
    std::filesystem::path temp = path;
    temp += ".tmp-" + std::to_string(process_id()) + "-" + std::to_string(temp_counter_.fetch_add(1));
    return publish_file(temp, path, data, replace);
}

std::error_code DirectoryObjectStore::write(const std::string& location, std::span<const std::byte> data) {
    return publish(location, data, /*replace=*/true);
}

std::error_code DirectoryObjectStore::put_if_absent(const std::string& location, std::span<const std::byte> data) {
    return publish(location, data, /*replace=*/false);
}

std::error_code DirectoryObjectStore::remove(const std::string& location) {
    std::filesystem::path path;
    if (std::error_code ec = path_of(location, path)) {
        return ec;
    }
    std::error_code ec;
    if (!std::filesystem::remove(path, ec)) {
        return ec ? ec : make_error_code(StorageErrc::not_found);
    }
    return {};
}

std::error_code DirectoryObjectStore::list(const std::string& prefix, std::vector<std::string>& out) {
    out.clear();
    std::error_code ec;
    std::filesystem::recursive_directory_iterator it(root_directory_, ec);
    if (ec) {
        return ec == std::errc::no_such_file_or_directory ? std::error_code{} : ec;
    }
    for (const auto& entry : it) {
        if (!entry.is_regular_file()) {
            continue;
        }
        const std::u8string utf8 = std::filesystem::relative(entry.path(), root_directory_).generic_u8string();
        const std::string relative(utf8.begin(), utf8.end());
        if (relative.find(".tmp-") != std::string::npos) {
            continue;  // an unpublished write
        }
        std::string location = root_location_ + "/" + relative;
        if (location.starts_with(prefix)) {
            out.push_back(std::move(location));
        }
    }
    std::sort(out.begin(), out.end());
    return {};
}

bool DirectoryObjectStore::exists(const std::string& location) {
    std::filesystem::path path;
    if (path_of(location, path)) {
        return false;
    }
    std::error_code ec;
    return std::filesystem::is_regular_file(path, ec);
}

}  // namespace blackbox::storage::iceberg
