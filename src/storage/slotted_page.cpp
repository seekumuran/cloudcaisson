#include "blackbox/storage/slotted_page.hpp"

#include "checksum.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <functional>
#include <utility>

namespace blackbox::storage {

namespace {

// Header field offsets.
constexpr std::size_t kLsn = 0;
constexpr std::size_t kPageId = 8;
constexpr std::size_t kChecksum = 16;
constexpr std::size_t kPageType = 20;
constexpr std::size_t kLayout = 21;
constexpr std::size_t kSlotCount = 22;
constexpr std::size_t kFreeStart = 24;
constexpr std::size_t kFreeEnd = 26;
constexpr std::size_t kFragmented = 28;
constexpr std::size_t kLiveTuples = 30;
static_assert(kLiveTuples + 2 == kSlottedHeaderSize);

// Tuple header field offsets.
constexpr std::size_t kTuplePayloadLength = 0;
constexpr std::size_t kTupleSlot = 2;
constexpr std::size_t kTupleFlags = 4;
constexpr std::size_t kTupleReserved = 6;

/// Most slots a page can have: every slot entry with a zero-length tuple.
constexpr std::size_t kMaxSlots = (kPageSize - kSlottedHeaderSize) / (kSlotSize + kTupleHeaderSize);

constexpr std::size_t slot_position(std::size_t slot) noexcept { return kSlottedHeaderSize + slot * kSlotSize; }

bool overlaps(std::span<const std::byte> a, std::span<const std::byte> b) noexcept {
    if (a.empty() || b.empty()) {
        return false;
    }
    const std::less<const std::byte*> less;
    return less(a.data(), b.data() + b.size()) && less(b.data(), a.data() + a.size());
}

}  // namespace

// ----------------------------------------------------------------------------------------------
// Raw field access
// ----------------------------------------------------------------------------------------------

std::uint16_t SlottedPage::u16(std::size_t offset) const noexcept { return detail::load_le16(page_.subspan(offset, 2)); }

void SlottedPage::put_u16(std::size_t offset, std::uint16_t value) noexcept {
    detail::store_le16(page_.subspan(offset, 2), value);
}

SlottedPage::Slot SlottedPage::slot_entry(SlotId slot) const noexcept {
    const std::size_t at = slot_position(slot);
    return Slot{u16(at), u16(at + 2)};
}

void SlottedPage::set_slot_entry(SlotId slot, Slot entry) noexcept {
    const std::size_t at = slot_position(slot);
    put_u16(at, entry.offset);
    put_u16(at + 2, entry.length);
}

void SlottedPage::set_free_start(std::size_t value) noexcept { put_u16(kFreeStart, static_cast<std::uint16_t>(value)); }
void SlottedPage::set_free_end(std::size_t value) noexcept { put_u16(kFreeEnd, static_cast<std::uint16_t>(value)); }
void SlottedPage::set_fragmented(std::size_t value) noexcept { put_u16(kFragmented, static_cast<std::uint16_t>(value)); }
void SlottedPage::set_slot_count(std::size_t value) noexcept { put_u16(kSlotCount, static_cast<std::uint16_t>(value)); }
void SlottedPage::set_live_tuples(std::size_t value) noexcept { put_u16(kLiveTuples, static_cast<std::uint16_t>(value)); }

Lsn SlottedPage::lsn() const noexcept { return detail::load_le64(page_.subspan(kLsn, 8)); }
void SlottedPage::set_lsn(Lsn lsn) noexcept { detail::store_le64(page_.subspan(kLsn, 8), lsn); }
PageId SlottedPage::page_id() const noexcept { return detail::load_le64(page_.subspan(kPageId, 8)); }
std::uint16_t SlottedPage::slot_count() const noexcept { return u16(kSlotCount); }
std::uint16_t SlottedPage::live_tuples() const noexcept { return u16(kLiveTuples); }
std::size_t SlottedPage::free_start() const noexcept { return u16(kFreeStart); }
std::size_t SlottedPage::free_end() const noexcept { return u16(kFreeEnd); }
std::size_t SlottedPage::fragmented_bytes() const noexcept { return u16(kFragmented); }
std::size_t SlottedPage::contiguous_free() const noexcept { return free_end() - free_start(); }

// ----------------------------------------------------------------------------------------------
// Format and validate
// ----------------------------------------------------------------------------------------------

SlottedPage SlottedPage::format(PageSpan page, PageId id) noexcept {
    std::fill(page.begin(), page.end(), std::byte{0});
    SlottedPage result(page);
    detail::store_le64(page.subspan(kPageId, 8), id);
    page[kPageType] = std::byte{kSlottedPageType};
    page[kLayout] = std::byte{kSlottedLayoutVersion};
    result.set_free_start(kSlottedHeaderSize);
    result.set_free_end(kPageSize);
    return result;
}

std::error_code SlottedPage::validate() const {
    const std::error_code corrupt = StorageErrc::page_corrupt;
    if (page_[kPageType] != std::byte{kSlottedPageType} || page_[kLayout] != std::byte{kSlottedLayoutVersion}) {
        return corrupt;
    }
    const std::size_t count = slot_count();
    const std::size_t start = free_start();
    const std::size_t end = free_end();
    if (count > kMaxSlots || start != slot_position(count) || end % kTupleAlignment != 0 || start > end) {
        return corrupt;
    }

    struct Extent {
        std::size_t begin;
        std::size_t end;
    };
    std::array<Extent, kMaxSlots> extents{};
    std::size_t live = 0;
    std::size_t used = 0;
    for (std::size_t i = 0; i < count; ++i) {
        const Slot entry = slot_entry(static_cast<SlotId>(i));
        if (entry.offset == 0) {
            if (entry.length != 0 || i + 1 == count) {
                return corrupt;
            }
            continue;
        }
        if (entry.offset % kTupleAlignment != 0 || entry.offset < end || entry.length < kTupleHeaderSize ||
            entry.length - kTupleHeaderSize > kMaxTuplePayload) {
            return corrupt;
        }
        const std::size_t footprint = tuple_footprint(entry.length - kTupleHeaderSize);
        if (entry.offset + footprint > kPageSize || u16(entry.offset + kTuplePayloadLength) != entry.length - kTupleHeaderSize ||
            u16(entry.offset + kTupleSlot) != i || u16(entry.offset + kTupleReserved) != 0) {
            return corrupt;
        }
        extents[live++] = Extent{entry.offset, entry.offset + footprint};
        used += footprint;
    }
    std::sort(extents.begin(), extents.begin() + static_cast<std::ptrdiff_t>(live),
              [](const Extent& a, const Extent& b) { return a.begin < b.begin; });
    for (std::size_t i = 1; i < live; ++i) {
        if (extents[i].begin < extents[i - 1].end) {
            return corrupt;
        }
    }
    if (live != live_tuples() || fragmented_bytes() != kPageSize - end - used) {
        return corrupt;
    }
    return {};
}

// ----------------------------------------------------------------------------------------------
// Space accounting
// ----------------------------------------------------------------------------------------------

SlotId SlottedPage::first_free_slot() const noexcept {
    const std::uint16_t count = slot_count();
    for (std::uint16_t i = 0; i < count; ++i) {
        if (slot_entry(i).offset == 0) {
            return i;
        }
    }
    return count;
}

std::size_t SlottedPage::max_insertable_payload() const noexcept {
    const std::size_t slot_cost = first_free_slot() == slot_count() ? kSlotSize : 0;
    const std::size_t total = contiguous_free() + fragmented_bytes();
    if (total < slot_cost + kTupleHeaderSize) {
        return 0;
    }
    const std::size_t room = (total - slot_cost) & ~(kTupleAlignment - 1);
    return std::min(room - kTupleHeaderSize, kMaxTuplePayload);
}

bool SlottedPage::can_insert(std::size_t payload) const noexcept {
    if (payload > kMaxTuplePayload) {
        return false;
    }
    const std::size_t slot_cost = first_free_slot() == slot_count() ? kSlotSize : 0;
    return tuple_footprint(payload) + slot_cost <= contiguous_free() + fragmented_bytes();
}

// ----------------------------------------------------------------------------------------------
// Tuple operations
// ----------------------------------------------------------------------------------------------

bool SlottedPage::is_live(SlotId slot) const noexcept { return slot < slot_count() && slot_entry(slot).offset != 0; }

void SlottedPage::place(SlotId slot, std::span<const std::byte> payload, std::uint16_t flags) noexcept {
    const std::size_t footprint = tuple_footprint(payload.size());
    const std::size_t offset = free_end() - footprint;
    const std::size_t length = kTupleHeaderSize + payload.size();
    put_u16(offset + kTuplePayloadLength, static_cast<std::uint16_t>(payload.size()));
    put_u16(offset + kTupleSlot, slot);
    put_u16(offset + kTupleFlags, flags);
    put_u16(offset + kTupleReserved, 0);
    if (!payload.empty()) {
        std::memmove(page_.data() + offset + kTupleHeaderSize, payload.data(), payload.size());
    }
    std::fill(page_.begin() + static_cast<std::ptrdiff_t>(offset + length),
              page_.begin() + static_cast<std::ptrdiff_t>(offset + footprint), std::byte{0});
    set_slot_entry(slot, Slot{static_cast<std::uint16_t>(offset), static_cast<std::uint16_t>(length)});
    set_free_end(offset);
    set_live_tuples(live_tuples() + 1u);
}

void SlottedPage::release(SlotId slot) noexcept {
    const Slot entry = slot_entry(slot);
    const std::size_t footprint = tuple_footprint(entry.length - kTupleHeaderSize);
    std::fill(page_.begin() + entry.offset, page_.begin() + static_cast<std::ptrdiff_t>(entry.offset + footprint),
              std::byte{0});
    set_slot_entry(slot, Slot{0, 0});
    set_fragmented(fragmented_bytes() + footprint);
    set_live_tuples(live_tuples() - 1u);
}

void SlottedPage::trim_trailing_free_slots() noexcept {
    std::size_t count = slot_count();
    while (count > 0 && slot_entry(static_cast<SlotId>(count - 1)).offset == 0) {
        --count;  // the entry is already {0, 0}
    }
    set_slot_count(count);
    set_free_start(slot_position(count));
}

std::error_code SlottedPage::insert(std::span<const std::byte> payload, SlotId& out, std::uint16_t flags) {
    if (payload.size() > kMaxTuplePayload) {
        return StorageErrc::tuple_too_large;
    }
    const SlotId slot = first_free_slot();
    const bool new_slot = slot == slot_count();
    const std::size_t needed = tuple_footprint(payload.size()) + (new_slot ? kSlotSize : 0);
    if (needed > contiguous_free() + fragmented_bytes()) {
        return StorageErrc::out_of_space;
    }

    std::array<std::byte, kMaxTuplePayload> copy;  // compaction may move an aliased payload
    if (overlaps(payload, page_)) {
        std::memcpy(copy.data(), payload.data(), payload.size());
        payload = std::span<const std::byte>(copy.data(), payload.size());
    }
    if (needed > contiguous_free()) {
        compact();
    }
    if (new_slot) {
        set_slot_count(slot_count() + 1u);
        set_free_start(slot_position(slot_count()));
    }
    place(slot, payload, flags);
    out = slot;
    return {};
}

std::error_code SlottedPage::insert_at(SlotId slot, std::span<const std::byte> payload, std::uint16_t flags) {
    if (payload.size() > kMaxTuplePayload) {
        return StorageErrc::tuple_too_large;
    }
    const std::size_t count = slot_count();
    if (slot < count && slot_entry(slot).offset != 0) {
        return StorageErrc::invalid_slot;
    }
    const std::size_t new_entries = slot >= count ? std::size_t{slot} - count + 1 : 0;
    const std::size_t needed = tuple_footprint(payload.size()) + new_entries * kSlotSize;
    if (needed > contiguous_free() + fragmented_bytes()) {
        return StorageErrc::out_of_space;
    }

    std::array<std::byte, kMaxTuplePayload> copy;
    if (overlaps(payload, page_)) {
        std::memcpy(copy.data(), payload.data(), payload.size());
        payload = std::span<const std::byte>(copy.data(), payload.size());
    }
    if (needed > contiguous_free()) {
        compact();
    }
    if (new_entries != 0) {
        // The new entries come out of zeroed free space, so the ones before `slot` are free.
        set_slot_count(std::size_t{slot} + 1);
        set_free_start(slot_position(std::size_t{slot} + 1));
    }
    place(slot, payload, flags);
    return {};
}

std::error_code SlottedPage::read(SlotId slot, std::span<const std::byte>& out) const {
    if (!is_live(slot)) {
        return StorageErrc::invalid_slot;
    }
    const Slot entry = slot_entry(slot);
    out = std::span<const std::byte>(page_.data() + entry.offset + kTupleHeaderSize, entry.length - kTupleHeaderSize);
    return {};
}

std::error_code SlottedPage::tuple_header(SlotId slot, TupleHeader& out) const {
    if (!is_live(slot)) {
        return StorageErrc::invalid_slot;
    }
    const std::size_t offset = slot_entry(slot).offset;
    out = TupleHeader{u16(offset + kTuplePayloadLength), u16(offset + kTupleSlot), u16(offset + kTupleFlags)};
    return {};
}

std::error_code SlottedPage::set_flags(SlotId slot, std::uint16_t flags) {
    if (!is_live(slot)) {
        return StorageErrc::invalid_slot;
    }
    put_u16(slot_entry(slot).offset + kTupleFlags, flags);
    return {};
}

std::error_code SlottedPage::update(SlotId slot, std::span<const std::byte> payload) {
    if (!is_live(slot)) {
        return StorageErrc::invalid_slot;
    }
    if (payload.size() > kMaxTuplePayload) {
        return StorageErrc::tuple_too_large;
    }
    const Slot old = slot_entry(slot);
    const std::size_t old_footprint = tuple_footprint(old.length - kTupleHeaderSize);
    const std::size_t new_footprint = tuple_footprint(payload.size());
    if (new_footprint > old_footprint && new_footprint > contiguous_free() + fragmented_bytes() + old_footprint) {
        return StorageErrc::out_of_space;
    }

    std::array<std::byte, kMaxTuplePayload> copy;
    if (overlaps(payload, page_)) {
        std::memcpy(copy.data(), payload.data(), payload.size());
        payload = std::span<const std::byte>(copy.data(), payload.size());
    }

    if (new_footprint <= old_footprint) {
        // Shrink or same size: rewrite in place; the tail becomes zeroed fragmentation.
        const std::size_t length = kTupleHeaderSize + payload.size();
        put_u16(old.offset + kTuplePayloadLength, static_cast<std::uint16_t>(payload.size()));
        if (!payload.empty()) {
            std::memcpy(page_.data() + old.offset + kTupleHeaderSize, payload.data(), payload.size());
        }
        std::fill(page_.begin() + static_cast<std::ptrdiff_t>(old.offset + length),
                  page_.begin() + static_cast<std::ptrdiff_t>(old.offset + old_footprint), std::byte{0});
        set_slot_entry(slot, Slot{old.offset, static_cast<std::uint16_t>(length)});
        set_fragmented(fragmented_bytes() + (old_footprint - new_footprint));
        return {};
    }

    const std::uint16_t flags = u16(old.offset + kTupleFlags);
    release(slot);  // the slot entry stays reserved: it is not trimmed and is refilled below
    if (new_footprint > contiguous_free()) {
        compact();
    }
    place(slot, payload, flags);
    return {};
}

std::error_code SlottedPage::erase(SlotId slot) {
    if (!is_live(slot)) {
        return StorageErrc::invalid_slot;
    }
    release(slot);
    trim_trailing_free_slots();
    return {};
}

void SlottedPage::compact() noexcept {
    std::array<SlotId, kMaxSlots> order{};
    std::size_t live = 0;
    // Bounded so that even a page that skipped validate() cannot overrun `order`.
    const std::size_t count = std::min<std::size_t>(slot_count(), kMaxSlots);
    for (std::size_t i = 0; i < count; ++i) {
        if (slot_entry(static_cast<SlotId>(i)).offset != 0) {
            order[live++] = static_cast<SlotId>(i);
        }
    }
    // Highest offset first: each tuple moves toward the end of the page, never onto a tuple
    // that has not been moved yet.
    std::sort(order.begin(), order.begin() + static_cast<std::ptrdiff_t>(live),
              [this](SlotId a, SlotId b) { return slot_entry(a).offset > slot_entry(b).offset; });
    std::size_t end = kPageSize;
    for (std::size_t i = 0; i < live; ++i) {
        const Slot entry = slot_entry(order[i]);
        const std::size_t footprint = tuple_footprint(entry.length - kTupleHeaderSize);
        end -= footprint;
        if (end != entry.offset) {
            std::memmove(page_.data() + end, page_.data() + entry.offset, footprint);
            set_slot_entry(order[i], Slot{static_cast<std::uint16_t>(end), entry.length});
        }
    }
    set_free_end(end);
    set_fragmented(0);
    std::fill(page_.begin() + static_cast<std::ptrdiff_t>(free_start()), page_.begin() + static_cast<std::ptrdiff_t>(end),
              std::byte{0});
}

// ----------------------------------------------------------------------------------------------
// Checksum
// ----------------------------------------------------------------------------------------------

std::uint32_t SlottedPage::compute_checksum() const noexcept {
    const std::uint32_t head = detail::crc32c(page_.first(kChecksum));
    return detail::crc32c_extend(head, page_.subspan(kChecksum + 4));
}

void SlottedPage::seal() noexcept { detail::store_le32(page_.subspan(kChecksum, 4), compute_checksum()); }

std::uint32_t SlottedPage::stored_checksum() const noexcept { return detail::load_le32(page_.subspan(kChecksum, 4)); }

bool SlottedPage::checksum_ok() const noexcept { return stored_checksum() == compute_checksum(); }

}  // namespace blackbox::storage
