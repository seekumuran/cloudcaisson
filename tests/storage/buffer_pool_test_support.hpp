#pragma once

#include "blackbox/storage/page.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace blackbox::storage::testing {

inline constexpr std::size_t kWords = kPageSize / sizeof(std::uint64_t);

inline std::uint64_t mix(std::uint64_t page, std::uint64_t version, std::uint64_t word) {
    std::uint64_t x = page * 0x9E37'79B9'7F4A'7C15u ^ version * 0xC2B2'AE3D'27D4'EB4Fu ^ (word + 1);
    x ^= x >> 31;
    x *= 0xBF58'476D'1CE4'E5B9u;
    return x ^ (x >> 29);
}

/// Fills a page so that every word depends on (page, version): a torn or mixed page is
/// detectable from the page alone.
inline void stamp(PageSpan page, std::uint64_t page_id, std::uint64_t version) {
    std::uint64_t words[kWords];
    words[0] = page_id;
    words[1] = version;
    for (std::size_t i = 2; i < kWords; ++i) {
        words[i] = mix(page_id, version, i);
    }
    std::memcpy(page.data(), words, kPageSize);
}

inline std::uint64_t word_at(ConstPageSpan page, std::size_t index) {
    std::uint64_t value = 0;
    std::memcpy(&value, page.data() + index * sizeof(value), sizeof(value));
    return value;
}

/// True if the page is a whole stamp() image for `page_id`; its version goes to `version`.
inline bool consistent(ConstPageSpan page, std::uint64_t page_id, std::uint64_t& version) {
    version = word_at(page, 1);
    if (word_at(page, 0) != page_id) {
        return false;
    }
    for (std::size_t i = 2; i < kWords; ++i) {
        if (word_at(page, i) != mix(page_id, version, i)) {
            return false;
        }
    }
    return true;
}

}  // namespace blackbox::storage::testing
