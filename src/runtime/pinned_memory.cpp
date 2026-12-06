#include "blackbox/runtime/pinned_memory.hpp"

#include <stdexcept>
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
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace blackbox::runtime {

std::size_t PinnedRegion::page_size() noexcept {
#if defined(_WIN32)
    SYSTEM_INFO info{};
    GetSystemInfo(&info);
    return info.dwPageSize;
#else
    return static_cast<std::size_t>(::sysconf(_SC_PAGESIZE));
#endif
}

namespace {

/// Writes one byte per page so every page is committed and resident now, not on first use.
void touch_pages(std::byte* data, std::size_t size, std::size_t page) noexcept {
    for (std::size_t offset = 0; offset < size; offset += page) {
        *static_cast<volatile std::byte*>(data + offset) = std::byte{0};
    }
}

#if defined(_WIN32)
/// VirtualLock is limited by the process's minimum working set; grow it by `bytes` first.
bool lock_pages(std::byte* data, std::size_t bytes) noexcept {
    HANDLE process = GetCurrentProcess();
    SIZE_T minimum = 0;
    SIZE_T maximum = 0;
    if (GetProcessWorkingSetSize(process, &minimum, &maximum)) {
        const SIZE_T slack = 1u << 20;
        SetProcessWorkingSetSize(process, minimum + bytes + slack, maximum + bytes + slack);
    }
    return VirtualLock(data, bytes) != 0;
}
#endif

}  // namespace

PinnedRegion PinnedRegion::reserve(std::size_t bytes, PinPolicy policy, bool prefault) {
    if (!prefault && policy != PinPolicy::none) {
        throw std::invalid_argument("PinnedRegion: locked memory must be pre-faulted");
    }
    PinnedRegion region;
    const std::size_t page = page_size();
    if (bytes == 0) {
        return region;
    }
    if (bytes > SIZE_MAX - page) {
        throw std::system_error(std::make_error_code(std::errc::not_enough_memory), "pinned region too large");
    }
    const std::size_t size = (bytes + page - 1) / page * page;

#if defined(_WIN32)
    void* p = VirtualAlloc(nullptr, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (p == nullptr) {
        throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), "VirtualAlloc pinned region");
    }
    region.data_ = static_cast<std::byte*>(p);
    region.size_ = size;
    if (prefault) {
        touch_pages(region.data_, size, page);
    }
    if (policy != PinPolicy::none) {
        region.locked_ = lock_pages(region.data_, size);
        if (!region.locked_ && policy == PinPolicy::require) {
            const auto error = static_cast<int>(GetLastError());
            region.release();
            throw std::system_error(error, std::system_category(), "VirtualLock pinned region");
        }
    }
#else
    void* p = ::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) {
        throw std::system_error(errno, std::generic_category(), "mmap pinned region");
    }
    region.data_ = static_cast<std::byte*>(p);
    region.size_ = size;
    if (prefault) {
        touch_pages(region.data_, size, page);
    }
    if (policy != PinPolicy::none) {
        region.locked_ = ::mlock(region.data_, size) == 0;
        if (!region.locked_ && policy == PinPolicy::require) {
            const int error = errno;
            region.release();
            throw std::system_error(error, std::generic_category(), "mlock pinned region");
        }
    }
#endif
    return region;
}

PinnedRegion::PinnedRegion(PinnedRegion&& other) noexcept
    : data_(std::exchange(other.data_, nullptr)),
      size_(std::exchange(other.size_, 0)),
      locked_(std::exchange(other.locked_, false)) {}

PinnedRegion& PinnedRegion::operator=(PinnedRegion&& other) noexcept {
    if (this != &other) {
        release();
        data_ = std::exchange(other.data_, nullptr);
        size_ = std::exchange(other.size_, 0);
        locked_ = std::exchange(other.locked_, false);
    }
    return *this;
}

PinnedRegion::~PinnedRegion() { release(); }

void PinnedRegion::release() noexcept {
    if (data_ != nullptr) {
#if defined(_WIN32)
        if (locked_) {
            VirtualUnlock(data_, size_);
        }
        VirtualFree(data_, 0, MEM_RELEASE);
#else
        if (locked_) {
            ::munlock(data_, size_);
        }
        ::munmap(data_, size_);
#endif
    }
    data_ = nullptr;
    size_ = 0;
    locked_ = false;
}

}  // namespace blackbox::runtime
