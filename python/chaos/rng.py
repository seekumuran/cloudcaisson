"""SplitMix64, bit-identical to include/blackbox/chaos/rng.hpp.

Plans generated here from a seed are therefore reproducible from the seed alone, and the
same arithmetic is available on both sides of the harness (``bb-chaos rng`` prints the C++
stream so the parity is tested, not assumed).
"""

from __future__ import annotations

MASK64 = (1 << 64) - 1
GOLDEN = 0x9E3779B97F4A7C15


def splitmix64(state: int) -> tuple[int, int]:
    """Advances ``state``; returns ``(new_state, output)``."""
    state = (state + GOLDEN) & MASK64
    z = state
    z = ((z ^ (z >> 30)) * 0xBF58476D1CE4E5B9) & MASK64
    z = ((z ^ (z >> 27)) * 0x94D049BB133111EB) & MASK64
    return state, z ^ (z >> 31)


class Rng:
    """The C++ ``chaos::Rng``: next / below / between / chance(ppm) / fork."""

    __slots__ = ("_state",)

    def __init__(self, seed: int) -> None:
        self._state = seed & MASK64

    def next(self) -> int:
        self._state, out = splitmix64(self._state)
        return out

    def below(self, bound: int) -> int:
        if bound <= 0:
            raise ValueError("bound must be positive")
        return self.next() % bound

    def between(self, lo: int, hi: int) -> int:
        if hi < lo:
            raise ValueError("empty range")
        return lo + self.below(hi - lo + 1)

    def chance(self, ppm: int) -> bool:
        # Draws nothing for ppm == 0, exactly like the C++ side.
        return ppm != 0 and self.below(1_000_000) < ppm

    def choice(self, items):
        if not items:
            raise ValueError("empty sequence")
        return items[self.below(len(items))]

    def fork(self, salt: int) -> "Rng":
        s = self.next() ^ ((salt * 0xD6E8FEB86659FD93) & MASK64)
        _, out = splitmix64(s)
        return Rng(out)
