#pragma once

// bb-runtime MappedFile: a read-only, whole-file memory mapping.
//
// Backends: CreateFileMappingW + MapViewOfFile (PAGE_READONLY / FILE_MAP_READ) on Windows,
// open + mmap(PROT_READ, MAP_PRIVATE) elsewhere. The view is page-aligned and stays at a fixed
// address for the object's lifetime, including across moves, so spans handed out over it remain
// valid until the MappedFile that owns them is destroyed. Pages are faulted in by the OS on
// first touch: opening a 70 GB checkpoint costs address space, not memory or I/O.
//
// The file is opened for shared reading; on Windows writers and deleters are excluded while the
// mapping is open (the file cannot be truncated from under the view). A zero-byte file maps to
// an empty span with no OS mapping, since neither backend can map length zero.

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>

namespace blackbox::runtime {

class MappedFile {
public:
    /// Access-pattern hint forwarded to the OS (madvise / PrefetchVirtualMemory).
    enum class Advice : std::uint8_t {
        normal,
        sequential,  ///< Read-ahead aggressively (streaming a whole checkpoint).
        random,      ///< Disable read-ahead (scattered tensor lookups).
        will_need,   ///< Start paging the range in now.
        dont_need,   ///< Drop the range's pages from this process's working set (they stay
                     ///< in the OS page cache and fault back in from the file if touched).
    };

    MappedFile() noexcept = default;

    /// Maps the whole file read-only. Throws std::system_error (the OS error code) when the file
    /// cannot be opened, sized or mapped.
    [[nodiscard]] static MappedFile open(const std::filesystem::path& path);

    MappedFile(MappedFile&& other) noexcept;
    MappedFile& operator=(MappedFile&& other) noexcept;
    MappedFile(const MappedFile&) = delete;
    MappedFile& operator=(const MappedFile&) = delete;
    ~MappedFile();

    [[nodiscard]] std::span<const std::byte> bytes() const noexcept { return {data_, size_}; }
    [[nodiscard]] const std::byte* data() const noexcept { return data_; }
    [[nodiscard]] std::size_t size() const noexcept { return size_; }
    [[nodiscard]] bool is_open() const noexcept { return open_; }
    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

    /// Hints how [offset, offset + length) will be read. Out-of-range parts are clipped; a
    /// failed hint is ignored (it is advice, not a contract).
    void advise(Advice advice, std::size_t offset, std::size_t length) const noexcept;
    void advise(Advice advice) const noexcept { advise(advice, 0, size_); }

    /// Unmaps and closes. Idempotent.
    void close() noexcept;

private:
    const std::byte* data_ = nullptr;
    std::size_t size_ = 0;
    bool open_ = false;
    std::filesystem::path path_;
};

}  // namespace blackbox::runtime
