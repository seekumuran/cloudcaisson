#pragma once

// DiskManager: block I/O on a single database file of fixed 8 KiB pages, with on-disk
// free-page bitmaps.
//
// File layout (all integers little-endian):
//
//   page 0                      header
//   page 1                      bitmap for group 0
//   pages 2 .. G+1              data pages of group 0          (G = pages_per_group)
//   page G+2                    bitmap for group 1
//   …                           group g's bitmap is page 1 + g (G + 1)
//
// Header (page 0):
//   [0, 8)    magic "BBXDISK\0"
//   [8, 12)   format version (1)
//   [12, 16)  page size (8192)
//   [16, 24)  page_count: pages in the file, metadata pages included
//   [24, 28)  pages_per_group G (1 .. kMaxPagesPerGroup)
//   [28, 8188) zero
//   [8188, 8192) CRC-32C of bytes [0, 8188)
//
// Bitmap page:
//   [0, 8184)  one bit per data page of the group; bit i of byte b is data page 8 b + i.
//              Set = allocated. Bits for pages at or beyond page_count are zero.
//   [8184, 8188) group index
//   [8188, 8192) CRC-32C of bytes [0, 8188)
//
// Durability: page writes go straight to the file. Allocation state is kept in memory and
// written by sync(), which writes dirty bitmap pages, flushes the file, and then (if the file
// grew) writes the header and flushes again. A crash therefore leaves the last synced
// allocation state. Allocations since the last sync are forgotten; frees since the last sync
// are not applied, so those pages read as still allocated (they leak until freed again).
// If a crash lands between the bitmap and header writes, open() clears bitmap bits beyond
// the header's page_count.
//
// I/O: with direct I/O the file is opened unbuffered and write-through
// (FILE_FLAG_NO_BUFFERING | FILE_FLAG_WRITE_THROUGH). Caller buffers need no particular
// alignment: misaligned buffers are bounced through an aligned PageBuffer.
//
// Thread safety: every member function except close() may be called concurrently. Page reads
// and writes run in parallel; allocation and sync serialise on an internal mutex. While a fault
// injector is installed, writes also serialise so that faults apply in sequence order. Writing
// a page while another thread frees it, or calling close() while other calls are running, is a
// caller error.

#include "blackbox/storage/fault_injection.hpp"
#include "blackbox/storage/page.hpp"
#include "blackbox/storage/page_store.hpp"
#include "blackbox/storage/storage_error.hpp"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <system_error>
#include <vector>

namespace blackbox::storage {

namespace detail {
class BlockFile;
}  // namespace detail

enum class DirectIo : std::uint8_t {
    preferred,  ///< Use unbuffered I/O when the volume supports it, buffered otherwise.
    required,   ///< Fail open() with direct_io_unavailable if unbuffered I/O is impossible.
    disabled,   ///< Always go through the OS page cache.
};

/// Data pages tracked by one bitmap page: (8192 - 8) bytes × 8 bits.
inline constexpr std::uint32_t kMaxPagesPerGroup = static_cast<std::uint32_t>((kPageSize - 8) * 8);

/// Upper bound on page_count (2^40 pages = 8 PiB).
inline constexpr std::uint64_t kMaxPageCount = std::uint64_t{1} << 40;

struct DiskManagerOptions {
    bool create_if_missing{true};
    bool error_if_exists{false};
    DirectIo direct_io{DirectIo::preferred};
    /// Data pages added each time the file has to grow (at least 1).
    std::uint32_t growth_pages{64};
    /// Bitmap geometry for a new file (1 .. kMaxPagesPerGroup). Existing files keep the value
    /// stored in their header. Smaller groups are mainly useful for tests.
    std::uint32_t pages_per_group{kMaxPagesPerGroup};
    /// Installed after open() has formatted or validated the file, so it never sees those
    /// writes. May be null.
    std::shared_ptr<FaultInjector> fault_injector;
};

struct DiskStats {
    std::uint64_t page_reads{0};
    std::uint64_t page_writes{0};      ///< write_page() calls that reached the file.
    std::uint64_t metadata_writes{0};  ///< Header and bitmap page writes.
    std::uint64_t syncs{0};
    std::uint64_t file_extensions{0};
    std::uint64_t bounced_ios{0};      ///< I/Os copied through an aligned buffer.
    std::uint64_t torn_writes{0};      ///< Injected.
    std::uint64_t failed_writes{0};    ///< Injected.
};

class DiskManager final : public PageStore {
public:
    /// Opens or creates a database file. Returns null and sets `ec` on failure.
    [[nodiscard]] static std::unique_ptr<DiskManager> open(const std::filesystem::path& path,
                                                           const DiskManagerOptions& options,
                                                           std::error_code& ec);

    /// Calls close(); errors are discarded. Call close() first to observe them.
    ~DiskManager() override;
    DiskManager(const DiskManager&) = delete;
    DiskManager& operator=(const DiskManager&) = delete;

    /// Syncs and closes the file. Later calls return StorageErrc::closed. After a simulated
    /// crash nothing is written and simulated_crash is returned. Idempotent.
    std::error_code close();

    /// Allocates the lowest-numbered free data page, growing the file if none is free. The
    /// page's contents are unspecified: zero if the file just grew, otherwise whatever the
    /// previous owner left.
    std::error_code allocate_page(PageId& out) override;
    std::error_code deallocate_page(PageId page) override;

    /// The page must be an allocated data page.
    std::error_code read_page(PageId page, PageSpan out) override;
    std::error_code write_page(PageId page, ConstPageSpan data) override;

    /// Persists allocation state and flushes the file to stable storage.
    std::error_code sync() override;

    [[nodiscard]] bool is_allocated(PageId page) const;
    /// True for page 0 and every bitmap page.
    [[nodiscard]] bool is_metadata_page(PageId page) const noexcept;
    /// Pages in the file, metadata included.
    [[nodiscard]] std::uint64_t page_count() const;
    [[nodiscard]] std::uint64_t allocated_pages() const;
    /// Free data pages inside the current file size.
    [[nodiscard]] std::uint64_t free_pages() const;
    [[nodiscard]] std::uint32_t pages_per_group() const noexcept { return pages_per_group_; }
    [[nodiscard]] bool direct_io_active() const noexcept;
    [[nodiscard]] bool crashed() const noexcept { return crashed_.load(std::memory_order_acquire); }
    [[nodiscard]] DiskStats stats() const;
    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

    /// Replaces the fault injector (null removes it). Write and sync sequence numbers restart
    /// at 0 for the new injector.
    void set_fault_injector(std::shared_ptr<FaultInjector> injector);

private:
    struct Group;

    DiskManager(std::filesystem::path path, std::unique_ptr<detail::BlockFile> file,
                const DiskManagerOptions& options);

    std::error_code format(std::uint32_t pages_per_group);
    std::error_code load();

    [[nodiscard]] std::uint64_t group_stride() const noexcept { return std::uint64_t{pages_per_group_} + 1; }
    [[nodiscard]] PageId bitmap_page(std::uint64_t group) const noexcept { return 1 + group * group_stride(); }
    [[nodiscard]] PageId first_data_page(std::uint64_t group) const noexcept { return bitmap_page(group) + 1; }
    [[nodiscard]] std::uint32_t data_pages_in_group(std::uint64_t group) const noexcept;  // needs mutex_
    std::error_code check_data_page(PageId page) const;                                   // needs mutex_
    std::error_code grow();                                                                 // needs mutex_
    std::error_code flush_metadata();                                                       // needs mutex_
    void encode_header(PageSpan out) const;                                                 // needs mutex_
    void encode_bitmap(std::uint64_t group, PageSpan out) const;                            // needs mutex_
    std::error_code check_usable() const noexcept;

    std::error_code read_physical(PageId page, PageSpan out);
    /// Sends one page write through the fault injector and then to the file.
    std::error_code write_physical(PageId page, ConstPageSpan data, WriteKind kind);
    std::error_code write_raw(PageId page, ConstPageSpan data);
    void enter_crashed_state() noexcept;

    std::filesystem::path path_;
    std::unique_ptr<detail::BlockFile> file_;
    std::uint32_t growth_pages_;
    std::uint32_t pages_per_group_{kMaxPagesPerGroup};

    mutable std::mutex mutex_;  // guards everything below up to the atomics
    std::uint64_t page_count_{0};
    std::uint64_t allocated_{0};
    std::vector<std::unique_ptr<Group>> groups_;
    bool header_dirty_{false};
    bool closed_{false};

    std::mutex fault_mutex_;  // serialises injector calls so sequence numbers match call order
    std::shared_ptr<FaultInjector> injector_;
    std::uint64_t write_sequence_{0};
    std::uint64_t sync_sequence_{0};

    std::atomic<bool> crashed_{false};
    std::atomic<std::uint64_t> page_reads_{0};
    std::atomic<std::uint64_t> page_writes_{0};
    std::atomic<std::uint64_t> metadata_writes_{0};
    std::atomic<std::uint64_t> syncs_{0};
    std::atomic<std::uint64_t> file_extensions_{0};
    std::atomic<std::uint64_t> bounced_ios_{0};
    std::atomic<std::uint64_t> torn_writes_{0};
    std::atomic<std::uint64_t> failed_writes_{0};
};

}  // namespace blackbox::storage
