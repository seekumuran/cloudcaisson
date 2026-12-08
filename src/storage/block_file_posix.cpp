// POSIX backend for BlockFile (Linux, macOS and other Unix-likes).
//
// - Exclusive access: flock(LOCK_EX | LOCK_NB). flock locks belong to the open file description,
//   so a second open() of the same file conflicts even inside one process, matching the Win32
//   backend's share-mode 0 (fcntl/POSIX record locks would not).
// - Positional I/O: pread/pwrite loops (EINTR retried, short transfers continued).
// - Direct I/O: O_DIRECT on Linux, with the alignment taken from statx(STATX_DIOALIGN) when the
//   kernel reports it and from a real aligned probe read otherwise; F_NOCACHE on macOS, which has
//   no alignment constraint. Direct-mode buffers are always kPageAlignment-aligned and every
//   transfer is a whole number of kPageSize pages, so the probe tests exactly what DiskManager
//   will do.
// - Durability: fdatasync on Linux (flushes the file size and every other piece of metadata
//   needed to read the data back), F_FULLFSYNC on macOS (fsync there does not flush the drive's
//   write cache), falling back to fsync on file systems that reject F_FULLFSYNC.

#include "block_file.hpp"

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <limits>

namespace blackbox::storage::detail {

namespace {

std::error_code from_errno(int error) noexcept {
    switch (error) {
        case ENOENT:
            return StorageErrc::not_found;
        case EEXIST:
            return StorageErrc::already_exists;
        case EWOULDBLOCK:
            return StorageErrc::file_locked;
        default:
            return {error, std::generic_category()};
    }
}

int as_fd(std::intptr_t handle) noexcept { return static_cast<int>(handle); }

void close_fd(int fd) noexcept {
    // close() is not retried on EINTR: on Linux and macOS the descriptor is released either way,
    // and retrying could close a descriptor another thread has just been handed.
    ::close(fd);
}

/// Opens with `flags`, retrying EINTR. Returns -1 with errno set on failure.
int open_retry(const std::filesystem::path& path, int flags) noexcept {
    for (;;) {
        const int fd = ::open(path.c_str(), flags | O_CLOEXEC, 0644);
        if (fd >= 0 || errno != EINTR) {
            return fd;
        }
    }
}

/// Opens (creating if allowed) and reports whether this call created the file. O_CREAT alone
/// cannot tell, so: open an existing file first, and only on ENOENT create it with O_EXCL. A
/// concurrent creator between the two steps makes O_EXCL fail with EEXIST; the loop then opens
/// the file that now exists.
int open_or_create(const std::filesystem::path& path, bool create_if_missing, bool error_if_exists, int extra_flags,
                   bool& created) noexcept {
    created = false;
    const int base = O_RDWR | extra_flags;
    if (create_if_missing && error_if_exists) {
        const int fd = open_retry(path, base | O_CREAT | O_EXCL);
        created = fd >= 0;
        return fd;
    }
    for (;;) {
        const int fd = open_retry(path, base);
        if (fd >= 0 || errno != ENOENT || !create_if_missing) {
            return fd;
        }
        const int new_fd = open_retry(path, base | O_CREAT | O_EXCL);
        if (new_fd >= 0) {
            created = true;
            return new_fd;
        }
        if (errno != EEXIST) {
            return -1;
        }
    }
}

#if defined(__linux__) && defined(O_DIRECT)
constexpr bool kHasODirect = true;
constexpr int kDirectOpenFlag = O_DIRECT;
#else
constexpr bool kHasODirect = false;
constexpr int kDirectOpenFlag = 0;
#endif

#if defined(__linux__) && defined(O_DIRECT)
/// Linux: can this O_DIRECT descriptor move whole kPageSize pages from kPageAlignment buffers?
bool supports_page_direct_io(int fd) noexcept {
#if defined(STATX_DIOALIGN)
    struct statx info {};
    if (::statx(fd, "", AT_EMPTY_PATH, STATX_DIOALIGN, &info) == 0 && (info.stx_mask & STATX_DIOALIGN) != 0) {
        // 0 means "direct I/O is not supported on this file".
        return info.stx_dio_offset_align != 0 && info.stx_dio_mem_align != 0 &&
               kPageSize % info.stx_dio_offset_align == 0 && kPageAlignment % info.stx_dio_mem_align == 0;
    }
#endif
    // Older kernels: perform the exact transfer DiskManager will issue. EINVAL is the kernel's
    // answer for an unsupported alignment (or a file system without O_DIRECT); a read at end of
    // file of an empty file is still validated for alignment before the EOF check.
    void* buffer = std::aligned_alloc(kPageAlignment, kPageSize);
    if (buffer == nullptr) {
        return false;
    }
    ssize_t got = -1;
    do {
        got = ::pread(fd, buffer, kPageSize, 0);
    } while (got < 0 && errno == EINTR);
    const bool ok = got >= 0;
    std::free(buffer);
    return ok;
}
#endif

}  // namespace

BlockFile::OpenResult BlockFile::open(const std::filesystem::path& path, bool create_if_missing,
                                      bool error_if_exists, DirectIo direct_io, std::error_code& ec) {
    ec.clear();
    if (!create_if_missing && error_if_exists) {
        // Must exist (no create) and must not exist (error_if_exists): report which one failed.
        struct stat st {};
        ec = ::stat(path.c_str(), &st) == 0 ? make_error_code(StorageErrc::already_exists)
                                           : make_error_code(StorageErrc::not_found);
        return {};
    }

    const bool want_direct = direct_io != DirectIo::disabled;
    bool direct = want_direct && kHasODirect;
    bool created = false;
    int fd = open_or_create(path, create_if_missing, error_if_exists, direct ? kDirectOpenFlag : 0, created);
    if (fd < 0 && direct && errno == EINVAL) {
        // The file system refuses O_DIRECT at open time (tmpfs on older kernels, some FUSE).
        if (direct_io == DirectIo::required) {
            ec = StorageErrc::direct_io_unavailable;
            return {};
        }
        direct = false;
        fd = open_or_create(path, create_if_missing, error_if_exists, 0, created);
    }
    if (fd < 0) {
        ec = from_errno(errno);
        return {};
    }

    // Exclusive ownership, across processes and within this one.
    int lock_result = -1;
    do {
        lock_result = ::flock(fd, LOCK_EX | LOCK_NB);
    } while (lock_result != 0 && errno == EINTR);
    if (lock_result != 0) {
        const int error = errno;
        close_fd(fd);
        // Never unlink a file another owner holds; `created` is false then anyway, except in the
        // window where someone opened the file we had just created, and it is theirs now too.
        ec = error == EWOULDBLOCK ? make_error_code(StorageErrc::file_locked) : from_errno(error);
        return {};
    }

    const auto fail_direct = [&]() -> OpenResult {
        close_fd(fd);
        if (created) {
            ::unlink(path.c_str());
        }
        ec = StorageErrc::direct_io_unavailable;
        return {};
    };

#if defined(__linux__) && defined(O_DIRECT)
    if (direct && !supports_page_direct_io(fd)) {
        if (direct_io == DirectIo::required) {
            return fail_direct();
        }
        // Drop O_DIRECT on the same open file description: the lock stays held throughout.
        const int flags = ::fcntl(fd, F_GETFL);
        if (flags < 0 || ::fcntl(fd, F_SETFL, flags & ~O_DIRECT) != 0) {
            const int error = errno;
            close_fd(fd);
            ec = from_errno(error);
            return {};
        }
        direct = false;
    }
#elif defined(__APPLE__) && defined(F_NOCACHE)
    if (want_direct) {
        // macOS has no O_DIRECT; F_NOCACHE turns off the unified buffer cache for this
        // descriptor and has no alignment requirement.
        direct = ::fcntl(fd, F_NOCACHE, 1) == 0;
        if (!direct && direct_io == DirectIo::required) {
            return fail_direct();
        }
    }
#else
    if (want_direct && direct_io == DirectIo::required) {
        return fail_direct();
    }
#endif

    OpenResult result;
    result.file.reset(new BlockFile(static_cast<std::intptr_t>(fd), direct));
    result.created = created;
    return result;
}

// Closing the descriptor also releases the flock.
BlockFile::~BlockFile() { close_fd(as_fd(handle_)); }

std::error_code BlockFile::read_at(std::uint64_t offset, std::span<std::byte> buffer) const {
    std::size_t done = 0;
    while (done < buffer.size()) {
        const std::size_t chunk =
            std::min<std::size_t>(buffer.size() - done, static_cast<std::size_t>(std::numeric_limits<ssize_t>::max()));
        const ssize_t got = ::pread(as_fd(handle_), buffer.data() + done, chunk, static_cast<off_t>(offset + done));
        if (got < 0) {
            if (errno == EINTR) {
                continue;
            }
            return from_errno(errno);
        }
        if (got == 0) {
            return StorageErrc::short_read;
        }
        done += static_cast<std::size_t>(got);
    }
    return {};
}

std::error_code BlockFile::write_at(std::uint64_t offset, std::span<const std::byte> buffer) const {
    std::size_t done = 0;
    while (done < buffer.size()) {
        const std::size_t chunk =
            std::min<std::size_t>(buffer.size() - done, static_cast<std::size_t>(std::numeric_limits<ssize_t>::max()));
        const ssize_t put = ::pwrite(as_fd(handle_), buffer.data() + done, chunk, static_cast<off_t>(offset + done));
        if (put < 0) {
            if (errno == EINTR) {
                continue;
            }
            return from_errno(errno);
        }
        if (put == 0) {
            return std::make_error_code(std::errc::io_error);
        }
        done += static_cast<std::size_t>(put);
    }
    return {};
}

std::error_code BlockFile::size(std::uint64_t& out) const {
    struct stat st {};
    if (::fstat(as_fd(handle_), &st) != 0) {
        return from_errno(errno);
    }
    out = static_cast<std::uint64_t>(st.st_size);
    return {};
}

std::error_code BlockFile::resize(std::uint64_t bytes) const {
    if (bytes > static_cast<std::uint64_t>(std::numeric_limits<off_t>::max())) {
        return StorageErrc::file_too_large;
    }
    int result = -1;
    do {
        result = ::ftruncate(as_fd(handle_), static_cast<off_t>(bytes));
    } while (result != 0 && errno == EINTR);
    return result == 0 ? std::error_code{} : from_errno(errno);
}

std::error_code BlockFile::sync() const {
    const int fd = as_fd(handle_);
#if defined(__APPLE__) && defined(F_FULLFSYNC)
    if (::fcntl(fd, F_FULLFSYNC) == 0) {
        return {};
    }
    // Not every file system implements F_FULLFSYNC (e.g. some network/FUSE volumes).
    if (errno != ENOTSUP && errno != EINVAL && errno != ENOTTY) {
        return from_errno(errno);
    }
    int result = -1;
    do {
        result = ::fsync(fd);
    } while (result != 0 && errno == EINTR);
#elif defined(__linux__)
    int result = -1;
    do {
        result = ::fdatasync(fd);
    } while (result != 0 && errno == EINTR);
#else
    int result = -1;
    do {
        result = ::fsync(fd);
    } while (result != 0 && errno == EINTR);
#endif
    return result == 0 ? std::error_code{} : from_errno(errno);
}

}  // namespace blackbox::storage::detail
