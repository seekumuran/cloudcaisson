#pragma once

// Fixed-size database pages and an aligned, owning page buffer.
//
// Every page in a CloudCaisson database file is exactly kPageSize (8 KiB) bytes. Page N lives at
// byte offset N * kPageSize. Pages are addressed by PageId, the physical page number.

#include <cstddef>
#include <cstdint>
#include <span>

namespace blackbox::storage {

inline constexpr std::size_t kPageSize = 8192;

/// Buffer alignment that satisfies unbuffered (direct) I/O on every sector size up to 4 KiB.
inline constexpr std::size_t kPageAlignment = 4096;

/// Torn-write granularity: the size of the smallest unit a device writes atomically.
inline constexpr std::size_t kSectorSize = 512;
inline constexpr std::size_t kSectorsPerPage = kPageSize / kSectorSize;
static_assert(kSectorsPerPage == 16, "a torn-write sector mask is a std::uint16_t");

using PageId = std::uint64_t;
inline constexpr PageId kInvalidPageId = ~PageId{0};

using PageSpan = std::span<std::byte, kPageSize>;
using ConstPageSpan = std::span<const std::byte, kPageSize>;

/// One page of memory, aligned to kPageAlignment and zero-initialised. Move-only. A
/// moved-from PageBuffer owns nothing; only assignment and destruction are valid on it.
class PageBuffer {
public:
    /// Throws std::bad_alloc on allocation failure.
    PageBuffer();
    ~PageBuffer();
    PageBuffer(PageBuffer&& other) noexcept;
    PageBuffer& operator=(PageBuffer&& other) noexcept;
    PageBuffer(const PageBuffer&) = delete;
    PageBuffer& operator=(const PageBuffer&) = delete;

    [[nodiscard]] std::byte* data() noexcept { return data_; }
    [[nodiscard]] const std::byte* data() const noexcept { return data_; }
    [[nodiscard]] PageSpan bytes() noexcept { return PageSpan(data_, kPageSize); }
    [[nodiscard]] ConstPageSpan bytes() const noexcept { return ConstPageSpan(data_, kPageSize); }

    void fill(std::byte value) noexcept;

private:
    std::byte* data_;
};

}  // namespace blackbox::storage
