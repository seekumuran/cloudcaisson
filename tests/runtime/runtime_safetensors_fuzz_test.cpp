// Hostile-input robustness: every truncation, every single-byte corruption and a seeded stream
// of random mutations of a valid image either parse into descriptors that satisfy the format's
// invariants or fail with SafetensorsError — never another exception, a crash, or (under the
// sanitizers) an out-of-bounds read.

#include "blackbox/runtime/safetensors.hpp"

#include "runtime_test_util.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <random>

namespace {

using namespace blackbox::runtime;
using bbrt_test::keep;
using bbrt_test::le_bytes;

std::vector<std::byte> sample_image() {
    const std::vector<TensorSource> sources = {
        {"layers.0.attn.q_proj.weight", DType::F32, {4, 3}, keep(le_bytes<float>({1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12}))},
        {"layers.0.attn.k_proj.bias", DType::BF16, {3}, keep(le_bytes<std::uint16_t>({0x3F80, 0x4000, 0x4040}))},
        {"scale", DType::F64, {}, keep(le_bytes<double>({0.5}))},
        {"packed\n\"q\"", DType::F4, {2, 2}, keep(le_bytes<std::uint8_t>({0x12, 0x34}))},
        {"empty", DType::I32, {0, 5}, {}},
    };
    const std::vector<std::pair<std::string, std::string>> metadata = {{"format", "pt"}, {"note", "\xC3\xA9t\xC3\xA9"}};
    return serialize_safetensors(sources, metadata);
}

/// Parses; on success checks every invariant the parser promises. Returns true when it parsed.
bool parse_and_check(const std::vector<std::byte>& image, const ParseOptions& options = {}) {
    std::optional<SafetensorsView> parsed;
    try {
        parsed.emplace(SafetensorsView::parse(image, options));
    } catch (const SafetensorsError&) {
        return false;
    }
    const SafetensorsView& view = *parsed;
    const std::byte* data_begin = image.data() + view.data_offset();
    const std::byte* image_end = image.data() + image.size();
    std::uint64_t covered = 0;
    for (const TensorDescriptor& t : view.tensors()) {
        EXPECT_LE(t.data_begin, t.data_end);
        EXPECT_EQ(t.bytes.size(), t.nbytes());
        EXPECT_EQ(t.nbytes() * 8, t.numel() * dtype_bits(t.dtype));
        if (!t.bytes.empty()) {
            EXPECT_GE(t.bytes.data(), data_begin);
            EXPECT_LE(t.bytes.data() + t.bytes.size(), image_end);
        }
        if (options.require_contiguous) {
            EXPECT_EQ(t.data_begin, covered);
            covered = t.data_end;
        }
        EXPECT_EQ(view.find(t.name), &t);
        // Touch every byte so ASan would see any out-of-bounds span.
        std::uint32_t sum = 0;
        for (const std::byte b : t.bytes) {
            sum += std::to_integer<std::uint32_t>(b);
        }
        (void)sum;
    }
    if (options.require_contiguous) {
        EXPECT_EQ(covered, view.data().size());
    }
    return true;
}

TEST(RuntimeSafetensorsFuzz, TheSampleIsValid) { EXPECT_TRUE(parse_and_check(sample_image())); }

TEST(RuntimeSafetensorsFuzz, EveryTruncationIsRejected) {
    const std::vector<std::byte> image = sample_image();
    for (std::size_t length = 0; length < image.size(); ++length) {
        const std::vector<std::byte> cut(image.begin(), image.begin() + static_cast<std::ptrdiff_t>(length));
        EXPECT_FALSE(parse_and_check(cut)) << "length " << length;
        ParseOptions loose;
        loose.require_contiguous = false;
        (void)parse_and_check(cut, loose);
    }
}

TEST(RuntimeSafetensorsFuzz, EverySingleByteCorruptionIsSafe) {
    const std::vector<std::byte> image = sample_image();
    std::mt19937_64 rng(0xB1AC'B0C5);
    for (std::size_t i = 0; i < image.size(); ++i) {
        for (int trial = 0; trial < 4; ++trial) {
            std::vector<std::byte> bad = image;
            const auto value = static_cast<std::byte>(rng() & 0xFF);
            if (value == bad[i]) {
                continue;
            }
            bad[i] = value;
            (void)parse_and_check(bad);
        }
    }
}

TEST(RuntimeSafetensorsFuzz, RandomMutationsAreSafe) {
    const std::vector<std::byte> image = sample_image();
    std::mt19937_64 rng(20261204);
    static constexpr char kInteresting[] = "{}[]\":,0123456789-.eE\\u \t\nFUI";
    int parsed = 0;
    for (int iteration = 0; iteration < 4000; ++iteration) {
        std::vector<std::byte> bad = image;
        const int edits = 1 + static_cast<int>(rng() % 4);
        for (int e = 0; e < edits; ++e) {
            const std::size_t at = 8 + rng() % (bad.size() - 8);
            switch (rng() % 4) {
                case 0: bad[at] = static_cast<std::byte>(kInteresting[rng() % (sizeof(kInteresting) - 1)]); break;
                case 1: bad.erase(bad.begin() + static_cast<std::ptrdiff_t>(at)); break;
                case 2:
                    bad.insert(bad.begin() + static_cast<std::ptrdiff_t>(at),
                               static_cast<std::byte>(kInteresting[rng() % (sizeof(kInteresting) - 1)]));
                    break;
                default: bad[at] = static_cast<std::byte>(rng() & 0xFF); break;
            }
        }
        // Half the time, keep the length prefix consistent with an edited header length so the
        // mutation reaches the JSON parser instead of failing at the prefix.
        if (rng() % 2 == 0) {
            const std::uint64_t delta = bad.size() - image.size();
            std::uint64_t length = 0;
            for (std::size_t i = 0; i < 8; ++i) {
                length |= std::uint64_t{std::to_integer<std::uint8_t>(bad[i])} << (8 * i);
            }
            length += delta;
            for (std::size_t i = 0; i < 8; ++i) {
                bad[i] = static_cast<std::byte>((length >> (8 * i)) & 0xFF);
            }
        }
        parsed += parse_and_check(bad) ? 1 : 0;
    }
    // Some mutations (e.g. a digit swap inside a metadata string) stay valid; most do not.
    EXPECT_LT(parsed, 4000);
}

}  // namespace
