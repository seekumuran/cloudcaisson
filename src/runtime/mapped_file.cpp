// MappedFile backends: Win32 file mappings, or POSIX mmap.
//
// Both backends drop the file (and mapping-object) handle as soon as the view exists: the view
// itself keeps the underlying section alive, so the object only has to remember the address and
// length it must unmap.

#include "blackbox/runtime/mapped_file.hpp"

#include <algorithm>
#include <limits>
#include <string>
#include <system_error>
#include <utility>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace blackbox::runtime {

namespace {

#if defined(_WIN32)

[[noreturn]] void throw_last_error(const char* what, const std::filesystem::path& path) {
    const DWORD error = GetLastError();
    throw std::system_error(static_cast<int>(error), std::system_category(),
                            std::string(what) + " '" + path.string() + "'");
}

/// Closes a HANDLE on scope exit.
class HandleGuard {
public:
    explicit HandleGuard(HANDLE handle) noexcept : handle_(handle) {}
    HandleGuard(const HandleGuard&) = delete;
    HandleGuard& operator=(const HandleGuard&) = delete;
    ~HandleGuard() {
        if (handle_ != nullptr && handle_ != INVALID_HANDLE_VALUE) {
            CloseHandle(handle_);
        }
    }

private:
    HANDLE handle_;
};

#else

[[noreturn]] void throw_errno(const char* what, const std::filesystem::path& path) {
    const int error = errno;
    throw std::system_error(error, std::generic_category(), std::string(what) + " '" + path.string() + "'");
}

/// Closes a file descriptor on scope exit.
class FdGuard {
public:
    explicit FdGuard(int fd) noexcept : fd_(fd) {}
    FdGuard(const FdGuard&) = delete;
    FdGuard& operator=(const FdGuard&) = delete;
    ~FdGuard() {
        if (fd_ >= 0) {
            ::close(fd_);
        }
    }

private:
    int fd_;
};

#endif

}  // namespace

MappedFile MappedFile::open(const std::filesystem::path& path) {
    MappedFile file;
    file.path_ = path;

#if defined(_WIN32)
    HANDLE handle = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        throw_last_error("cannot open", path);
    }
    const HandleGuard file_guard(handle);

    LARGE_INTEGER size{};
    if (!GetFileSizeEx(handle, &size)) {
        throw_last_error("cannot size", path);
    }
    if (static_cast<std::uint64_t>(size.QuadPart) > std::numeric_limits<std::size_t>::max()) {
        throw std::system_error(std::make_error_code(std::errc::file_too_large),
                                "cannot map '" + path.string() + "' into this address space");
    }
    file.size_ = static_cast<std::size_t>(size.QuadPart);
    file.open_ = true;
    if (file.size_ == 0) {
        return file;  // CreateFileMapping rejects empty files; an empty span needs no view.
    }

    HANDLE mapping = CreateFileMappingW(handle, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (mapping == nullptr) {
        file.open_ = false;
        throw_last_error("cannot create mapping for", path);
    }
    const HandleGuard mapping_guard(mapping);

    const void* view = MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0);
    if (view == nullptr) {
        file.open_ = false;
        throw_last_error("cannot map view of", path);
    }
    file.data_ = static_cast<const std::byte*>(view);
#else
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        throw_errno("cannot open", path);
    }
    const FdGuard fd_guard(fd);

    struct stat st{};
    if (::fstat(fd, &st) != 0) {
        throw_errno("cannot size", path);
    }
    if (static_cast<std::uint64_t>(st.st_size) > std::numeric_limits<std::size_t>::max()) {
        throw std::system_error(std::make_error_code(std::errc::file_too_large),
                                "cannot map '" + path.string() + "' into this address space");
    }
    file.size_ = static_cast<std::size_t>(st.st_size);
    file.open_ = true;
    if (file.size_ == 0) {
        return file;  // mmap rejects length 0.
    }

    void* view = ::mmap(nullptr, file.size_, PROT_READ, MAP_PRIVATE, fd, 0);
    if (view == MAP_FAILED) {
        file.open_ = false;
        throw_errno("cannot map", path);
    }
    file.data_ = static_cast<const std::byte*>(view);
#endif
    return file;
}

MappedFile::MappedFile(MappedFile&& other) noexcept
    : data_(std::exchange(other.data_, nullptr)),
      size_(std::exchange(other.size_, 0)),
      open_(std::exchange(other.open_, false)),
      path_(std::move(other.path_)) {}

MappedFile& MappedFile::operator=(MappedFile&& other) noexcept {
    if (this != &other) {
        close();
        data_ = std::exchange(other.data_, nullptr);
        size_ = std::exchange(other.size_, 0);
        open_ = std::exchange(other.open_, false);
        path_ = std::move(other.path_);
    }
    return *this;
}

MappedFile::~MappedFile() { close(); }

void MappedFile::close() noexcept {
    if (data_ != nullptr) {
#if defined(_WIN32)
        UnmapViewOfFile(data_);
#else
        ::munmap(const_cast<std::byte*>(data_), size_);
#endif
    }
    data_ = nullptr;
    size_ = 0;
    open_ = false;
}

void MappedFile::advise(Advice advice, std::size_t offset, std::size_t length) const noexcept {
    if (data_ == nullptr || offset >= size_) {
        return;
    }
    length = std::min(length, size_ - offset);
    if (length == 0) {
        return;
    }
#if defined(_WIN32)
    // Windows has no read-ahead policy knob for mapped views; only an explicit prefetch exists.
    if (advice == Advice::will_need) {
        WIN32_MEMORY_RANGE_ENTRY range{};
        range.VirtualAddress = const_cast<std::byte*>(data_ + offset);
        range.NumberOfBytes = length;
        PrefetchVirtualMemory(GetCurrentProcess(), 1, &range, 0);
    } else if (advice == Advice::dont_need) {
        // Documented behaviour: VirtualUnlock on pages that are not locked removes them from the
        // working set (and fails with ERROR_NOT_LOCKED, which is the expected outcome here).
        VirtualUnlock(const_cast<std::byte*>(data_ + offset), length);
    }
#else
    // madvise needs a page-aligned start: widen the range down to the containing page.
    const auto page = static_cast<std::size_t>(::sysconf(_SC_PAGESIZE));
    const std::size_t aligned = offset - offset % page;
    int flag = MADV_NORMAL;
    switch (advice) {
        case Advice::normal: flag = MADV_NORMAL; break;
        case Advice::sequential: flag = MADV_SEQUENTIAL; break;
        case Advice::random: flag = MADV_RANDOM; break;
        case Advice::will_need: flag = MADV_WILLNEED; break;
        case Advice::dont_need: flag = MADV_DONTNEED; break;
    }
    ::madvise(const_cast<std::byte*>(data_ + aligned), length + (offset - aligned), flag);
#endif
}

}  // namespace blackbox::runtime
