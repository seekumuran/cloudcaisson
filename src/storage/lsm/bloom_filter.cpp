#include "blackbox/storage/lsm/bloom_filter.hpp"

#include <algorithm>
#include <cmath>

namespace blackbox::storage::lsm {

namespace {

std::size_t probes_for(int bits_per_key) noexcept {
    const long k = std::lround(bits_per_key * 0.69314718056);
    return static_cast<std::size_t>(std::clamp(k, 1L, 30L));
}

void probe(std::uint64_t hash, std::size_t bits, std::size_t probes, auto&& visit) {
    const std::uint64_t h1 = hash;
    const std::uint64_t h2 = (hash >> 33) | (hash << 31) | 1u;  // odd, so probes spread
    for (std::size_t j = 0; j < probes; ++j) {
        const std::size_t bit = (h1 + j * h2) % bits;  // < bits, which is a size_t
        visit(bit);
    }
}

}  // namespace

std::uint64_t hash_key(Bytes key) noexcept {
    std::uint64_t h = 0xCBF2'9CE4'8422'2325u;  // FNV-1a 64
    for (const std::byte b : key) {
        h ^= static_cast<std::uint64_t>(b);
        h *= 0x0000'0100'0000'01B3u;
    }
    h ^= h >> 30;  // SplitMix64 finalizer: FNV alone is weak in the low bits
    h *= 0xBF58'476D'1CE4'E5B9u;
    h ^= h >> 27;
    h *= 0x94D0'49BB'1331'11EBu;
    return h ^ (h >> 31);
}

BloomFilterBuilder::BloomFilterBuilder(int bits_per_key) noexcept : bits_per_key_(std::max(bits_per_key, 1)) {}

void BloomFilterBuilder::add(Bytes key) { hashes_.push_back(hash_key(key)); }

std::vector<std::byte> BloomFilterBuilder::finish() const {
    const std::size_t bits = std::max<std::size_t>(64, hashes_.size() * static_cast<std::size_t>(bits_per_key_));
    const std::size_t bytes = (bits + 7) / 8;
    const std::size_t probes = probes_for(bits_per_key_);
    std::vector<std::byte> filter(bytes + 1);
    for (const std::uint64_t hash : hashes_) {
        probe(hash, bytes * 8, probes, [&](std::size_t bit) { filter[bit / 8] |= std::byte{1} << (bit % 8); });
    }
    filter[bytes] = static_cast<std::byte>(probes);
    return filter;
}

bool bloom_may_contain(Bytes filter, Bytes key) noexcept {
    if (filter.size() < 2) {
        return true;
    }
    const std::size_t bytes = filter.size() - 1;
    const auto probes = static_cast<std::size_t>(filter[bytes]);
    if (probes == 0 || probes > 30) {
        return true;
    }
    bool all = true;
    probe(hash_key(key), bytes * 8, probes, [&](std::size_t bit) {
        all = all && (filter[bit / 8] & (std::byte{1} << (bit % 8))) != std::byte{0};
    });
    return all;
}

}  // namespace blackbox::storage::lsm
