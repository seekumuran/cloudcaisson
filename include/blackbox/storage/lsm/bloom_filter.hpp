#pragma once

// Bloom filter over user keys, one per SSTable.
//
// Encoding: the bit array (ceil(bits / 8) bytes, bit i is byte i / 8, mask 1 << (i % 8))
// followed by one byte holding the probe count k. Probes use double hashing on a 64-bit key
// hash: bit_j = (h1 + j * h2) mod bits. With b bits per key, k = round(b * ln 2) clamped to
// [1, 30], giving about a 0.6^b false-positive rate (~1% at 10 bits per key).

#include "blackbox/storage/lsm/format.hpp"

#include <cstdint>
#include <vector>

namespace blackbox::storage::lsm {

[[nodiscard]] std::uint64_t hash_key(Bytes key) noexcept;

class BloomFilterBuilder {
public:
    explicit BloomFilterBuilder(int bits_per_key) noexcept;
    void add(Bytes key);
    [[nodiscard]] std::size_t keys() const noexcept { return hashes_.size(); }
    /// Builds the encoded filter for every key added so far.
    [[nodiscard]] std::vector<std::byte> finish() const;

private:
    int bits_per_key_;
    std::vector<std::uint64_t> hashes_;
};

/// False means `key` was definitely never added. A malformed filter answers true.
[[nodiscard]] bool bloom_may_contain(Bytes filter, Bytes key) noexcept;

}  // namespace blackbox::storage::lsm
