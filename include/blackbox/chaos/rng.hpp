#pragma once

// Deterministic randomness for fault injection: SplitMix64 (Steele, Lea & Flood 2014), the
// same generator python/chaos/rng.py implements, so a fault plan generated from a seed in
// Python and a simulation seeded in C++ agree bit for bit on every platform.

#include <cstdint>

namespace blackbox::chaos {

/// Advances `state` and returns the next output.
[[nodiscard]] constexpr std::uint64_t splitmix64(std::uint64_t& state) noexcept {
    state += 0x9E37'79B9'7F4A'7C15u;
    std::uint64_t z = state;
    z = (z ^ (z >> 30)) * 0xBF58'476D'1CE4'E5B9u;
    z = (z ^ (z >> 27)) * 0x94D0'49BB'1331'11EBu;
    return z ^ (z >> 31);
}

class Rng {
public:
    explicit constexpr Rng(std::uint64_t seed) noexcept : state_(seed) {}

    [[nodiscard]] constexpr std::uint64_t next() noexcept { return splitmix64(state_); }
    /// Uniform in [0, bound) (bound > 0); modulo bias is irrelevant at these bounds.
    [[nodiscard]] constexpr std::uint64_t below(std::uint64_t bound) noexcept { return next() % bound; }
    /// Uniform in [lo, hi] (lo <= hi).
    [[nodiscard]] constexpr std::uint64_t between(std::uint64_t lo, std::uint64_t hi) noexcept {
        return lo + below(hi - lo + 1);
    }
    /// True with probability ppm / 1'000'000. Draws nothing when ppm is 0, so enabling a fault
    /// class never perturbs the random stream of a plan that does not use it.
    [[nodiscard]] constexpr bool chance(std::uint32_t ppm) noexcept { return ppm != 0 && below(1'000'000) < ppm; }
    /// An independent child stream (for one node, one link, …).
    [[nodiscard]] constexpr Rng fork(std::uint64_t salt) noexcept {
        std::uint64_t s = next() ^ (salt * 0xD6E8'FEB8'6659'FD93u);
        return Rng(splitmix64(s));
    }

private:
    std::uint64_t state_;
};

}  // namespace blackbox::chaos
