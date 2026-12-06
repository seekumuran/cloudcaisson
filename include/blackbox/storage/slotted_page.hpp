#pragma once

// SlottedPage: the variable-length tuple layout of an 8 KiB page.
//
// The slot directory grows up from the header and tuple data grows down from the end of the
// page. A tuple keeps its SlotId for life: compaction and relocating updates move the bytes
// and rewrite the slot entry, so record ids (PageId, SlotId) stay valid.
//
//   0                32               free_start          free_end                  8192
//   +----------------+--------------------+------------------+----------------------+
//   | page header    | slot 0 | slot 1 …  |   free space     | … tuple 1 | tuple 0  |
//   +----------------+--------------------+------------------+----------------------+
//
// All integers are little-endian.
//
// Page header (kSlottedHeaderSize = 32 bytes):
//   [0, 8)    page_lsn      LSN of the last log record applied to this page
//   [8, 16)   page_id       the page's own id, to catch misdirected writes
//   [16, 20)  checksum      CRC-32C of the page with these 4 bytes skipped (see seal())
//   [20]      page_type     1 = slotted
//   [21]      layout        1
//   [22, 24)  slot_count    slot directory entries, live or free
//   [24, 26)  free_start    first byte after the slot directory = 32 + 4 * slot_count
//   [26, 28)  free_end      first byte of tuple data; a multiple of 8
//   [28, 30)  fragmented    bytes in [free_end, 8192) not used by live tuples
//   [30, 32)  live_tuples   live slots
//
// Slot entry (kSlotSize = 4 bytes, slot i at 32 + 4 i):
//   [0, 2)  offset   tuple start; 0 = free slot
//   [2, 4)  length   tuple header + payload, unpadded; 0 for a free slot
//
// Tuple (starts on an 8-byte boundary, occupies align8(length) bytes):
//   [0, 2)  payload_length   length - 8
//   [2, 4)  slot             back-pointer to the owning slot
//   [4, 6)  flags            caller-defined
//   [6, 8)  reserved         0
//   [8, …)  payload, then zero padding up to the next 8-byte boundary
//
// Invariants (checked by validate()): the last slot is never free (erase trims trailing free
// slots), tuples do not overlap, and fragmented == (8192 - free_end) - Σ align8(length).
// Bytes that no live tuple or slot uses are kept zero.

#include "blackbox/storage/page.hpp"
#include "blackbox/storage/storage_error.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <system_error>

namespace blackbox::storage {

using SlotId = std::uint16_t;
using Lsn = std::uint64_t;

inline constexpr std::uint8_t kSlottedPageType = 1;
inline constexpr std::uint8_t kSlottedLayoutVersion = 1;

inline constexpr std::size_t kSlottedHeaderSize = 32;
inline constexpr std::size_t kSlotSize = 4;
inline constexpr std::size_t kTupleHeaderSize = 8;
inline constexpr std::size_t kTupleAlignment = 8;

/// Bytes a tuple with `payload` bytes occupies in the data area (header + payload, padded).
[[nodiscard]] constexpr std::size_t tuple_footprint(std::size_t payload) noexcept {
    return (kTupleHeaderSize + payload + kTupleAlignment - 1) & ~(kTupleAlignment - 1);
}

/// The largest payload that fits on an empty page together with its slot.
inline constexpr std::size_t kMaxTuplePayload =
    ((kPageSize - kSlottedHeaderSize - kSlotSize) & ~(kTupleAlignment - 1)) - kTupleHeaderSize;
static_assert(kMaxTuplePayload == 8144);
static_assert(tuple_footprint(kMaxTuplePayload) + kSlotSize + kSlottedHeaderSize <= kPageSize);
static_assert(tuple_footprint(kMaxTuplePayload + 1) + kSlotSize + kSlottedHeaderSize > kPageSize);

struct TupleHeader {
    std::uint16_t payload_length{0};
    SlotId slot{0};
    std::uint16_t flags{0};

    friend bool operator==(const TupleHeader&, const TupleHeader&) = default;
};

/// A non-owning view of one page. Methods other than format() and validate() assume the page
/// is valid: call validate() first on bytes read from disk.
class SlottedPage {
public:
    explicit SlottedPage(PageSpan page) noexcept : page_(page) {}

    /// Initialises an empty slotted page (LSN 0) in `page`, zeroing every byte first.
    static SlottedPage format(PageSpan page, PageId id) noexcept;

    /// Structural check of header, directory and tuples. Returns StorageErrc::page_corrupt.
    [[nodiscard]] std::error_code validate() const;

    // --- header ---------------------------------------------------------------------------
    [[nodiscard]] Lsn lsn() const noexcept;
    void set_lsn(Lsn lsn) noexcept;
    [[nodiscard]] PageId page_id() const noexcept;
    [[nodiscard]] std::uint16_t slot_count() const noexcept;
    [[nodiscard]] std::uint16_t live_tuples() const noexcept;
    [[nodiscard]] std::size_t free_start() const noexcept;
    [[nodiscard]] std::size_t free_end() const noexcept;
    /// Free bytes between the slot directory and the tuple data.
    [[nodiscard]] std::size_t contiguous_free() const noexcept;
    /// Dead bytes inside the tuple data area, recoverable by compact().
    [[nodiscard]] std::size_t fragmented_bytes() const noexcept;
    /// The largest payload insert() would currently accept (compacting if it must).
    [[nodiscard]] std::size_t max_insertable_payload() const noexcept;
    [[nodiscard]] bool can_insert(std::size_t payload) const noexcept;

    // --- tuples ---------------------------------------------------------------------------
    /// Stores a tuple in the lowest free slot (or a new one), compacting first if only
    /// fragmented space would make it fit. On failure the page is unchanged. `payload` may
    /// point into this page.
    std::error_code insert(std::span<const std::byte> payload, SlotId& out, std::uint16_t flags = 0);
    /// Stores a tuple in exactly `slot`, growing the slot directory if needed (redo and undo
    /// use this to put a tuple back where the log says it was). Fails with invalid_slot if
    /// the slot is live. On failure the page is unchanged.
    std::error_code insert_at(SlotId slot, std::span<const std::byte> payload, std::uint16_t flags = 0);
    /// The payload bytes, valid until the next modification of the page.
    std::error_code read(SlotId slot, std::span<const std::byte>& out) const;
    std::error_code tuple_header(SlotId slot, TupleHeader& out) const;
    /// Replaces the payload, keeping slot and flags. Shrinks in place; grows in place is
    /// impossible, so a larger payload is relocated (compacting if needed). On failure the
    /// page is unchanged. `payload` may point into this page.
    std::error_code update(SlotId slot, std::span<const std::byte> payload);
    std::error_code set_flags(SlotId slot, std::uint16_t flags);
    /// Frees the tuple. Its SlotId may be reused by a later insert().
    std::error_code erase(SlotId slot);
    [[nodiscard]] bool is_live(SlotId slot) const noexcept;

    /// Packs live tuples against the end of the page in their current order, removing all
    /// fragmentation, and zeroes the free gap. SlotIds do not change.
    void compact() noexcept;

    // --- checksum -------------------------------------------------------------------------
    /// Stores the page checksum. Call immediately before writing the page out.
    void seal() noexcept;
    [[nodiscard]] bool checksum_ok() const noexcept;
    [[nodiscard]] std::uint32_t stored_checksum() const noexcept;
    [[nodiscard]] std::uint32_t compute_checksum() const noexcept;

    [[nodiscard]] PageSpan bytes() const noexcept { return page_; }

private:
    struct Slot {
        std::uint16_t offset;
        std::uint16_t length;
    };

    [[nodiscard]] std::uint16_t u16(std::size_t offset) const noexcept;
    void put_u16(std::size_t offset, std::uint16_t value) noexcept;
    [[nodiscard]] Slot slot_entry(SlotId slot) const noexcept;
    void set_slot_entry(SlotId slot, Slot entry) noexcept;
    void set_free_start(std::size_t value) noexcept;
    void set_free_end(std::size_t value) noexcept;
    void set_fragmented(std::size_t value) noexcept;
    void set_slot_count(std::size_t value) noexcept;
    void set_live_tuples(std::size_t value) noexcept;
    [[nodiscard]] SlotId first_free_slot() const noexcept;
    /// Writes a tuple at free_end - footprint into `slot`; the space must be contiguous.
    void place(SlotId slot, std::span<const std::byte> payload, std::uint16_t flags) noexcept;
    /// Turns a live slot's bytes into zeroed fragmentation, leaving the entry free.
    void release(SlotId slot) noexcept;
    void trim_trailing_free_slots() noexcept;

    PageSpan page_;
};

}  // namespace blackbox::storage
