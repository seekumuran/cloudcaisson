#include "blackbox/storage/slotted_page.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <functional>
#include <iterator>
#include <map>
#include <random>
#include <string_view>
#include <utility>
#include <vector>

namespace blackbox::storage {
namespace {

std::vector<std::byte> bytes_of(std::string_view text) {
    std::vector<std::byte> out;
    for (const char c : text) {
        out.push_back(static_cast<std::byte>(c));
    }
    return out;
}

std::vector<std::byte> filled(std::size_t size, std::uint8_t seed) {
    std::vector<std::byte> out(size);
    for (std::size_t i = 0; i < size; ++i) {
        out[i] = static_cast<std::byte>((seed + i * 31) & 0xFFu);
    }
    return out;
}

std::uint16_t le16(ConstPageSpan page, std::size_t at) {
    return static_cast<std::uint16_t>(static_cast<unsigned>(page[at]) | (static_cast<unsigned>(page[at + 1]) << 8));
}

std::vector<std::byte> payload_of(const SlottedPage& page, SlotId slot) {
    std::span<const std::byte> view;
    EXPECT_FALSE(page.read(slot, view));
    return {view.begin(), view.end()};
}

bool zero_range(ConstPageSpan page, std::size_t begin, std::size_t end) {
    return std::all_of(page.begin() + static_cast<std::ptrdiff_t>(begin), page.begin() + static_cast<std::ptrdiff_t>(end),
                       [](std::byte b) { return b == std::byte{0}; });
}

std::vector<std::byte> snapshot(const PageBuffer& buffer) { return {buffer.bytes().begin(), buffer.bytes().end()}; }

// ----------------------------------------------------------------------------------------------
// Byte layout
// ----------------------------------------------------------------------------------------------

TEST(SlottedPageLayout, Constants) {
    static_assert(kSlottedHeaderSize == 32 && kSlottedHeaderSize % kTupleAlignment == 0);
    static_assert(kSlotSize == 4 && kTupleHeaderSize == 8 && kTupleAlignment == 8);
    static_assert(tuple_footprint(0) == 8);
    static_assert(tuple_footprint(1) == 16);
    static_assert(tuple_footprint(8) == 16);
    static_assert(tuple_footprint(9) == 24);
    static_assert(kMaxTuplePayload == 8144);
    for (std::size_t p = 0; p <= kMaxTuplePayload; ++p) {
        ASSERT_EQ(tuple_footprint(p) % kTupleAlignment, 0u);
        ASSERT_GE(tuple_footprint(p), kTupleHeaderSize + p);
        ASSERT_LT(tuple_footprint(p), kTupleHeaderSize + p + kTupleAlignment);
    }
}

TEST(SlottedPageLayout, FormatWritesExactHeaderBytes) {
    PageBuffer buffer;
    buffer.fill(std::byte{0xEE});  // format must overwrite everything
    const SlottedPage page = SlottedPage::format(buffer.bytes(), 0x1122'3344'5566'7788u);

    std::array<std::byte, kPageSize> expected{};
    const std::array<std::uint8_t, 32> header = {
        0, 0, 0, 0, 0, 0, 0, 0,                          // [0,8)   page_lsn
        0x88, 0x77, 0x66, 0x55, 0x44, 0x33, 0x22, 0x11,  // [8,16)  page_id
        0, 0, 0, 0,                                      // [16,20) checksum (unsealed)
        1, 1,                                            // [20] type, [21] layout
        0, 0,                                            // [22,24) slot_count
        0x20, 0x00,                                      // [24,26) free_start = 32
        0x00, 0x20,                                      // [26,28) free_end = 8192
        0, 0,                                            // [28,30) fragmented
        0, 0};                                           // [30,32) live_tuples
    for (std::size_t i = 0; i < header.size(); ++i) {
        expected[i] = std::byte{header[i]};
    }
    EXPECT_EQ(std::memcmp(buffer.data(), expected.data(), kPageSize), 0);

    EXPECT_FALSE(page.validate());
    EXPECT_EQ(page.page_id(), 0x1122'3344'5566'7788u);
    EXPECT_EQ(page.lsn(), 0u);
    EXPECT_EQ(page.contiguous_free(), kPageSize - kSlottedHeaderSize);
    EXPECT_EQ(page.max_insertable_payload(), kMaxTuplePayload);
}

TEST(SlottedPageLayout, LsnIsLittleEndianAtOffsetZero) {
    PageBuffer buffer;
    SlottedPage page = SlottedPage::format(buffer.bytes(), 1);
    page.set_lsn(0x0102'0304'0506'0708u);
    const std::array<std::uint8_t, 8> expected = {0x08, 0x07, 0x06, 0x05, 0x04, 0x03, 0x02, 0x01};
    for (std::size_t i = 0; i < 8; ++i) {
        EXPECT_EQ(buffer.bytes()[i], std::byte{expected[i]}) << i;
    }
    EXPECT_EQ(page.lsn(), 0x0102'0304'0506'0708u);
    EXPECT_FALSE(page.validate());
}

TEST(SlottedPageLayout, FirstTupleGoldenBytes) {
    PageBuffer buffer;
    SlottedPage page = SlottedPage::format(buffer.bytes(), 7);
    SlotId slot = 99;
    ASSERT_FALSE(page.insert(bytes_of("hello"), slot, 0xBEEF));
    EXPECT_EQ(slot, 0u);

    const ConstPageSpan raw = std::as_const(buffer).bytes();
    // Header.
    EXPECT_EQ(le16(raw, 22), 1u);     // slot_count
    EXPECT_EQ(le16(raw, 24), 36u);    // free_start = 32 + 4
    EXPECT_EQ(le16(raw, 26), 8176u);  // free_end = 8192 - align8(8 + 5)
    EXPECT_EQ(le16(raw, 28), 0u);     // fragmented
    EXPECT_EQ(le16(raw, 30), 1u);     // live_tuples
    // Slot 0 at [32,36): offset 8176 = 0x1FF0, length 13.
    const std::array<std::uint8_t, 4> slot_bytes = {0xF0, 0x1F, 0x0D, 0x00};
    for (std::size_t i = 0; i < 4; ++i) {
        EXPECT_EQ(raw[32 + i], std::byte{slot_bytes[i]}) << i;
    }
    // Tuple at [8176, 8192).
    const std::array<std::uint8_t, 16> tuple = {0x05, 0x00,  // payload_length
                                                0x00, 0x00,  // slot back-pointer
                                                0xEF, 0xBE,  // flags
                                                0x00, 0x00,  // reserved
                                                'h',  'e',  'l', 'l', 'o', 0, 0, 0};  // payload + padding
    for (std::size_t i = 0; i < tuple.size(); ++i) {
        EXPECT_EQ(raw[8176 + i], std::byte{tuple[i]}) << i;
    }
    EXPECT_TRUE(zero_range(raw, 36, 8176));

    TupleHeader header;
    ASSERT_FALSE(page.tuple_header(0, header));
    EXPECT_EQ(header, (TupleHeader{5, 0, 0xBEEF}));
    EXPECT_FALSE(page.validate());
}

TEST(SlottedPageLayout, EveryTupleAndPayloadIsEightByteAligned) {
    PageBuffer buffer;  // 4 KiB aligned, so page offsets are also memory alignment
    SlottedPage page = SlottedPage::format(buffer.bytes(), 1);
    std::mt19937_64 rng(5);
    std::size_t expected_end = kPageSize;
    for (;;) {
        const std::size_t size = rng() % 61;
        SlotId slot = 0;
        if (page.insert(filled(size, 1), slot)) {
            break;
        }
        expected_end -= tuple_footprint(size);
        EXPECT_EQ(page.free_end(), expected_end);
        const ConstPageSpan raw = std::as_const(buffer).bytes();
        const std::size_t offset = le16(raw, kSlottedHeaderSize + slot * kSlotSize);
        EXPECT_EQ(offset, expected_end);
        EXPECT_EQ(offset % kTupleAlignment, 0u);
        std::span<const std::byte> payload;
        ASSERT_FALSE(page.read(slot, payload));
        EXPECT_EQ(reinterpret_cast<std::uintptr_t>(payload.data()) % kTupleAlignment, 0u);
        EXPECT_TRUE(zero_range(raw, offset + kTupleHeaderSize + size, offset + tuple_footprint(size)));
    }
    EXPECT_FALSE(page.validate());
}

// ----------------------------------------------------------------------------------------------
// Out-of-space detection
// ----------------------------------------------------------------------------------------------

TEST(SlottedPageSpace, LargestTupleFillsThePageExactly) {
    PageBuffer buffer;
    SlottedPage page = SlottedPage::format(buffer.bytes(), 1);
    SlotId slot = 0;
    EXPECT_EQ(page.insert(filled(kMaxTuplePayload + 1, 0), slot), StorageErrc::tuple_too_large);
    EXPECT_FALSE(page.can_insert(kMaxTuplePayload + 1));
    EXPECT_TRUE(page.can_insert(kMaxTuplePayload));

    ASSERT_FALSE(page.insert(filled(kMaxTuplePayload, 3), slot));
    EXPECT_EQ(page.free_start(), 36u);
    EXPECT_EQ(page.free_end(), 40u);
    EXPECT_EQ(page.contiguous_free(), 4u);
    EXPECT_FALSE(page.can_insert(0));
    EXPECT_EQ(page.max_insertable_payload(), 0u);

    const auto before = snapshot(buffer);
    EXPECT_EQ(page.insert({}, slot), StorageErrc::out_of_space);
    EXPECT_EQ(snapshot(buffer), before) << "a failed insert modified the page";
    EXPECT_EQ(payload_of(page, 0), filled(kMaxTuplePayload, 3));
    EXPECT_FALSE(page.validate());
}

TEST(SlottedPageSpace, CountsHowManyTuplesFit) {
    struct Case {
        std::size_t payload;
        std::size_t expected;  // floor(8160 / (footprint + 4))
    };
    for (const Case c : {Case{0, 680}, Case{1, 408}, Case{8, 408}, Case{9, 291}, Case{100, 70}, Case{1000, 8}}) {
        PageBuffer buffer;
        SlottedPage page = SlottedPage::format(buffer.bytes(), 1);
        std::size_t inserted = 0;
        SlotId slot = 0;
        while (page.can_insert(c.payload)) {
            ASSERT_FALSE(page.insert(filled(c.payload, 9), slot));
            EXPECT_EQ(slot, inserted);
            ++inserted;
        }
        EXPECT_EQ(inserted, c.expected) << "payload " << c.payload;
        EXPECT_EQ(page.insert(filled(c.payload, 9), slot), StorageErrc::out_of_space);
        EXPECT_EQ(page.live_tuples(), c.expected);
        EXPECT_FALSE(page.validate());
    }
}

TEST(SlottedPageSpace, MaxInsertablePayloadIsExact) {
    std::mt19937_64 rng(11);
    for (int round = 0; round < 200; ++round) {
        PageBuffer buffer;
        SlottedPage page = SlottedPage::format(buffer.bytes(), 1);
        SlotId slot = 0;
        const int tuples = static_cast<int>(rng() % 30);
        for (int i = 0; i < tuples; ++i) {
            if (page.insert(filled(rng() % 400, 2), slot)) {
                break;
            }
        }
        if (page.slot_count() > 2) {
            ASSERT_FALSE(page.erase(static_cast<SlotId>(rng() % (page.slot_count() - 1))));
        }
        const std::size_t max = page.max_insertable_payload();
        if (page.can_insert(0)) {
            EXPECT_TRUE(page.can_insert(max));
            if (max < kMaxTuplePayload) {
                EXPECT_FALSE(page.can_insert(max + 1));
            }
            ASSERT_FALSE(page.insert(filled(max, 4), slot));
            EXPECT_FALSE(page.validate());
        }
    }
}

// ----------------------------------------------------------------------------------------------
// Slots, erase and compaction
// ----------------------------------------------------------------------------------------------

TEST(SlottedPageSlots, EraseReusesLowestSlotAndTrimsDirectory) {
    PageBuffer buffer;
    SlottedPage page = SlottedPage::format(buffer.bytes(), 1);
    SlotId slot = 0;
    for (int i = 0; i < 4; ++i) {
        ASSERT_FALSE(page.insert(filled(10, static_cast<std::uint8_t>(i)), slot));
    }
    ASSERT_FALSE(page.erase(1));
    ASSERT_FALSE(page.erase(2));
    EXPECT_EQ(page.slot_count(), 4u);  // slot 3 is live, so 1 and 2 stay as free entries
    EXPECT_FALSE(page.is_live(1));
    EXPECT_EQ(le16(std::as_const(buffer).bytes(), 32 + 4), 0u);
    EXPECT_EQ(page.erase(1), StorageErrc::invalid_slot);
    std::span<const std::byte> view;
    EXPECT_EQ(page.read(2, view), StorageErrc::invalid_slot);
    EXPECT_EQ(page.read(4, view), StorageErrc::invalid_slot);
    EXPECT_FALSE(page.validate());

    ASSERT_FALSE(page.insert(filled(3, 7), slot));
    EXPECT_EQ(slot, 1u);

    ASSERT_FALSE(page.erase(3));  // trailing: trims 3 and the free 2
    EXPECT_EQ(page.slot_count(), 2u);
    EXPECT_EQ(page.free_start(), 32u + 8u);
    EXPECT_TRUE(zero_range(std::as_const(buffer).bytes(), 40, 48));
    EXPECT_FALSE(page.validate());

    ASSERT_FALSE(page.erase(1));
    ASSERT_FALSE(page.erase(0));
    EXPECT_EQ(page.slot_count(), 0u);
    EXPECT_EQ(page.free_start(), kSlottedHeaderSize);
    EXPECT_FALSE(page.validate());
}

TEST(SlottedPageCompaction, PacksTuplesToExactOffsetsAndKeepsSlotIds) {
    PageBuffer buffer;
    SlottedPage page = SlottedPage::format(buffer.bytes(), 1);
    SlotId a = 0;
    SlotId b = 0;
    SlotId c = 0;
    ASSERT_FALSE(page.insert(filled(100, 1), a));  // [8080, 8192)
    ASSERT_FALSE(page.insert(filled(200, 2), b));  // [7872, 8080)
    ASSERT_FALSE(page.insert(filled(300, 3), c));  // [7560, 7872)
    const ConstPageSpan raw = std::as_const(buffer).bytes();
    EXPECT_EQ(le16(raw, 32), 8080u);
    EXPECT_EQ(le16(raw, 36), 7872u);
    EXPECT_EQ(le16(raw, 40), 7560u);

    ASSERT_FALSE(page.erase(b));
    EXPECT_EQ(page.fragmented_bytes(), 208u);
    EXPECT_TRUE(zero_range(raw, 7872, 8080));  // erased bytes are scrubbed
    EXPECT_FALSE(page.validate());

    page.compact();
    EXPECT_EQ(page.fragmented_bytes(), 0u);
    EXPECT_EQ(le16(raw, 32), 8080u);         // a did not move
    EXPECT_EQ(le16(raw, 40), 8080u - 312u);  // c slid up by b's footprint
    EXPECT_EQ(page.free_end(), 7768u);
    EXPECT_EQ(le16(raw, 7768 + 2), c);       // back-pointer travelled with the tuple
    EXPECT_TRUE(zero_range(raw, page.free_start(), page.free_end()));
    EXPECT_EQ(payload_of(page, a), filled(100, 1));
    EXPECT_EQ(payload_of(page, c), filled(300, 3));
    EXPECT_FALSE(page.validate());

    const auto before = snapshot(buffer);
    page.compact();  // idempotent
    EXPECT_EQ(snapshot(buffer), before);
}

TEST(SlottedPageCompaction, InsertCompactsWhenOnlyFragmentedSpaceFits) {
    PageBuffer buffer;
    SlottedPage page = SlottedPage::format(buffer.bytes(), 1);
    SlotId slot = 0;
    std::vector<SlotId> slots;
    while (page.insert(filled(500, static_cast<std::uint8_t>(slots.size())), slot) == std::error_code{}) {
        slots.push_back(slot);
    }
    ASSERT_EQ(slots.size(), 15u);  // 15 × (512 + 4) = 7740 of 8160
    for (std::size_t i = 0; i < slots.size(); i += 2) {
        if (i + 1 < slots.size()) {
            ASSERT_FALSE(page.erase(slots[i]));
        }
    }
    const std::size_t contiguous = page.contiguous_free();
    EXPECT_LT(contiguous, 1500u);
    EXPECT_GT(page.contiguous_free() + page.fragmented_bytes(), 1500u);
    ASSERT_TRUE(page.can_insert(1500));
    ASSERT_FALSE(page.insert(filled(1500, 0xAA), slot));
    EXPECT_EQ(slot, 0u);
    EXPECT_EQ(page.fragmented_bytes(), 0u);  // compacted
    EXPECT_EQ(payload_of(page, 0), filled(1500, 0xAA));
    for (std::size_t i = 1; i < slots.size(); i += 2) {
        EXPECT_EQ(payload_of(page, slots[i]), filled(500, static_cast<std::uint8_t>(i)));
    }
    EXPECT_FALSE(page.validate());
}

// ----------------------------------------------------------------------------------------------
// Update and flags
// ----------------------------------------------------------------------------------------------

TEST(SlottedPageUpdate, ShrinkInPlaceGrowByRelocation) {
    PageBuffer buffer;
    SlottedPage page = SlottedPage::format(buffer.bytes(), 1);
    SlotId slot = 0;
    SlotId other = 0;
    ASSERT_FALSE(page.insert(filled(64, 1), slot, 0x0042));
    ASSERT_FALSE(page.insert(filled(8, 2), other));
    const ConstPageSpan raw = std::as_const(buffer).bytes();
    const std::size_t original_offset = le16(raw, 32);

    ASSERT_FALSE(page.update(slot, filled(20, 3)));  // 72 -> 32 bytes, stays put
    EXPECT_EQ(le16(raw, 32), original_offset);
    EXPECT_EQ(le16(raw, 34), 28u);
    EXPECT_EQ(page.fragmented_bytes(), 40u);
    EXPECT_TRUE(zero_range(raw, original_offset + 28, original_offset + 72));
    EXPECT_FALSE(page.validate());

    ASSERT_FALSE(page.update(slot, filled(300, 4)));  // relocates below `other`
    EXPECT_LT(le16(raw, 32), le16(raw, 36));
    EXPECT_EQ(payload_of(page, slot), filled(300, 4));
    EXPECT_EQ(payload_of(page, other), filled(8, 2));
    TupleHeader header;
    ASSERT_FALSE(page.tuple_header(slot, header));
    EXPECT_EQ(header, (TupleHeader{300, slot, 0x0042}));  // flags survive relocation
    EXPECT_FALSE(page.validate());

    ASSERT_FALSE(page.set_flags(other, 7));
    ASSERT_FALSE(page.tuple_header(other, header));
    EXPECT_EQ(header.flags, 7u);
    EXPECT_EQ(page.update(5, filled(1, 1)), StorageErrc::invalid_slot);
    EXPECT_EQ(page.set_flags(5, 1), StorageErrc::invalid_slot);
    EXPECT_EQ(page.update(slot, filled(kMaxTuplePayload + 1, 0)), StorageErrc::tuple_too_large);
}

TEST(SlottedPageUpdate, GrowthThatNeedsCompactionAndGrowthThatCannotFit) {
    PageBuffer buffer;
    SlottedPage page = SlottedPage::format(buffer.bytes(), 1);
    SlotId s0 = 0;
    SlotId s1 = 0;
    SlotId s2 = 0;
    ASSERT_FALSE(page.insert(filled(3000, 1), s0));
    ASSERT_FALSE(page.insert(filled(3000, 2), s1));
    ASSERT_FALSE(page.insert(filled(1000, 3), s2));
    ASSERT_FALSE(page.update(s0, filled(100, 4)));  // leaves ~2900 bytes of fragmentation
    ASSERT_LT(page.contiguous_free(), 3000u);

    // Needs the fragmented space plus s1's own old space.
    const std::size_t possible = page.contiguous_free() + page.fragmented_bytes() + tuple_footprint(3000);
    const std::size_t grow_to = (possible & ~(kTupleAlignment - 1)) - kTupleHeaderSize;
    ASSERT_FALSE(page.update(s1, filled(grow_to, 5)));
    EXPECT_EQ(page.fragmented_bytes(), 0u);
    EXPECT_EQ(page.contiguous_free(), possible - tuple_footprint(grow_to));
    EXPECT_EQ(payload_of(page, s1), filled(grow_to, 5));
    EXPECT_EQ(payload_of(page, s0), filled(100, 4));
    EXPECT_EQ(payload_of(page, s2), filled(1000, 3));
    EXPECT_FALSE(page.validate());

    const auto before = snapshot(buffer);
    EXPECT_EQ(page.update(s0, filled(101 + 8, 6)), StorageErrc::out_of_space);
    EXPECT_EQ(snapshot(buffer), before) << "a failed update modified the page";
}

TEST(SlottedPageUpdate, PayloadMayAliasThePage) {
    PageBuffer buffer;
    SlottedPage page = SlottedPage::format(buffer.bytes(), 1);
    SlotId a = 0;
    SlotId b = 0;
    ASSERT_FALSE(page.insert(filled(200, 1), a));
    ASSERT_FALSE(page.insert(filled(50, 2), b));
    ASSERT_FALSE(page.erase(a));  // fragmentation so the next calls compact

    std::span<const std::byte> view;
    ASSERT_FALSE(page.read(b, view));
    SlotId c = 0;
    ASSERT_FALSE(page.insert(view, c));  // duplicate b's bytes into a new tuple
    EXPECT_EQ(payload_of(page, c), filled(50, 2));

    ASSERT_FALSE(page.read(b, view));
    ASSERT_FALSE(page.update(b, view.subspan(10, 30)));  // shrink from own bytes
    const auto original = filled(50, 2);
    EXPECT_EQ(payload_of(page, b), std::vector<std::byte>(original.begin() + 10, original.begin() + 40));

    // Nearly fill the page, then grow c from 50 to 400 bytes whose source is the page's own
    // header and slot directory, which the update itself rewrites.
    while (page.can_insert(500)) {
        ASSERT_FALSE(page.insert(filled(500, 9), a));
    }
    ASSERT_FALSE(page.erase(a));
    const std::span<const std::byte> source(buffer.data(), 400);
    const std::vector<std::byte> expected(source.begin(), source.end());
    ASSERT_FALSE(page.update(c, source));
    EXPECT_EQ(payload_of(page, c), expected);
    EXPECT_FALSE(page.validate());
}

// ----------------------------------------------------------------------------------------------
// Checksum and validation
// ----------------------------------------------------------------------------------------------

TEST(SlottedPageChecksum, CoversEveryByteExceptItself) {
    PageBuffer buffer;
    SlottedPage page = SlottedPage::format(buffer.bytes(), 3);
    SlotId slot = 0;
    ASSERT_FALSE(page.insert(filled(777, 5), slot));
    page.set_lsn(42);
    page.seal();
    EXPECT_TRUE(page.checksum_ok());
    const ConstPageSpan raw = std::as_const(buffer).bytes();
    EXPECT_EQ(page.stored_checksum(),
              static_cast<std::uint32_t>(le16(raw, 16)) | (static_cast<std::uint32_t>(le16(raw, 18)) << 16));

    for (std::size_t i = 0; i < kPageSize; i += 5) {
        if (i >= 16 && i < 20) {
            continue;
        }
        buffer.bytes()[i] ^= std::byte{0x01};
        ASSERT_FALSE(page.checksum_ok()) << "flip at byte " << i << " went undetected";
        buffer.bytes()[i] ^= std::byte{0x01};
    }
    EXPECT_TRUE(page.checksum_ok());
    page.set_lsn(43);
    EXPECT_FALSE(page.checksum_ok());
    page.seal();
    EXPECT_TRUE(page.checksum_ok());
}

TEST(SlottedPageValidate, DetectsStructuralCorruption) {
    PageBuffer original;
    SlottedPage base = SlottedPage::format(original.bytes(), 1);
    SlotId slot = 0;
    ASSERT_FALSE(base.insert(filled(40, 1), slot));  // slot 0 at 8144
    ASSERT_FALSE(base.insert(filled(40, 2), slot));  // slot 1 at 8096
    ASSERT_FALSE(base.insert(filled(40, 3), slot));  // slot 2 at 8048
    ASSERT_FALSE(base.erase(1));
    ASSERT_FALSE(base.validate());

    const auto put16 = [](PageBuffer& page, std::size_t at, std::uint16_t value) {
        page.bytes()[at] = static_cast<std::byte>(value & 0xFFu);
        page.bytes()[at + 1] = static_cast<std::byte>(value >> 8);
    };
    struct Mutation {
        const char* what;
        std::function<void(PageBuffer&)> apply;
    };
    const std::vector<Mutation> mutations = {
        {"page type", [](PageBuffer& p) { p.bytes()[20] = std::byte{2}; }},
        {"layout version", [](PageBuffer& p) { p.bytes()[21] = std::byte{9}; }},
        {"free_start mismatch", [&](PageBuffer& p) { put16(p, 24, 40); }},
        {"misaligned free_end", [&](PageBuffer& p) { put16(p, 26, 8047); }},
        {"free_end past data", [&](PageBuffer& p) { put16(p, 26, 8096); }},
        {"slot count too large", [&](PageBuffer& p) { put16(p, 22, 3000); }},
        {"fragmented wrong", [&](PageBuffer& p) { put16(p, 28, 0); }},
        {"live count wrong", [&](PageBuffer& p) { put16(p, 30, 3); }},
        {"misaligned tuple", [&](PageBuffer& p) { put16(p, 32 + 8, 8052); }},
        {"tuple past page end", [&](PageBuffer& p) { put16(p, 32, 8184); }},
        {"overlapping tuples", [&](PageBuffer& p) {
             put16(p, 32 + 8, 8144);  // slot 2 now points at slot 0's tuple…
             put16(p, 8144 + 2, 2);   // …with a matching back-pointer
         }},
        {"bad back-pointer", [&](PageBuffer& p) { put16(p, 8144 + 2, 1); }},
        {"length/header mismatch", [&](PageBuffer& p) { put16(p, 8144, 41); }},
        {"reserved bits set", [&](PageBuffer& p) { put16(p, 8144 + 6, 1); }},
        {"free slot with length", [&](PageBuffer& p) { put16(p, 32 + 6, 4); }},
        {"length below header", [&](PageBuffer& p) { put16(p, 34, 7); }},
        {"trailing free slot", [&](PageBuffer& p) {
             put16(p, 22, 4);
             put16(p, 24, 48);
         }},
    };
    for (const Mutation& mutation : mutations) {
        PageBuffer copy;
        std::memcpy(copy.data(), original.data(), kPageSize);
        mutation.apply(copy);
        EXPECT_EQ(SlottedPage(copy.bytes()).validate(), StorageErrc::page_corrupt) << mutation.what;
    }

    PageBuffer zeros;
    EXPECT_EQ(SlottedPage(zeros.bytes()).validate(), StorageErrc::page_corrupt);
}

// ----------------------------------------------------------------------------------------------
// Model test
// ----------------------------------------------------------------------------------------------

TEST(SlottedPageModel, RandomOperationsMatchAReferenceMap) {
    for (std::uint64_t seed = 1; seed <= 6; ++seed) {
        std::mt19937_64 rng(seed);
        PageBuffer buffer;
        SlottedPage page = SlottedPage::format(buffer.bytes(), seed);
        std::map<SlotId, std::vector<std::byte>> model;
        std::size_t out_of_space = 0;

        for (int op = 0; op < 3000; ++op) {
            const auto size = static_cast<std::size_t>(rng() % 4 == 0 ? rng() % 2000 : rng() % 120);
            const auto data = filled(size, static_cast<std::uint8_t>(rng()));
            const std::uint64_t kind = rng() % 10;
            if (kind < 5 || model.empty()) {
                const bool fits = page.can_insert(size);
                SlotId slot = 0;
                const std::error_code ec = page.insert(data, slot);
                ASSERT_EQ(!ec, fits) << ec.message();
                if (ec) {
                    ASSERT_EQ(ec, StorageErrc::out_of_space);
                    ++out_of_space;
                } else {
                    ASSERT_FALSE(model.contains(slot));
                    model[slot] = data;
                }
            } else {
                auto it = model.begin();
                std::advance(it, static_cast<std::ptrdiff_t>(rng() % model.size()));
                if (kind < 8) {
                    ASSERT_FALSE(page.erase(it->first));
                    model.erase(it);
                } else {
                    const std::error_code ec = page.update(it->first, data);
                    if (ec) {
                        ASSERT_EQ(ec, StorageErrc::out_of_space);
                    } else {
                        it->second = data;
                    }
                }
            }
            ASSERT_FALSE(page.validate()) << "seed " << seed << " op " << op;
            ASSERT_EQ(page.live_tuples(), model.size());
            if (op % 97 == 0) {
                page.compact();
                ASSERT_FALSE(page.validate());
                ASSERT_TRUE(zero_range(std::as_const(buffer).bytes(), page.free_start(), page.free_end()));
            }
        }
        for (const auto& [slot, data] : model) {
            ASSERT_EQ(payload_of(page, slot), data);
        }
        EXPECT_GT(out_of_space, 0u) << "the workload never filled the page";
    }
}

}  // namespace
}  // namespace blackbox::storage
