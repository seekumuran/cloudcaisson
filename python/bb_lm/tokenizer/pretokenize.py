"""Pre-tokenization: split normalized text into chunks that BPE merges stay inside.

BPE never merges across a chunk boundary, which keeps tokens linguistically
sensible (no ``"dog."`` or ``" the end"`` super-tokens) and bounds the work per
merge. The rules follow the widely used GPT-4-style split, tried in order at
each position (first alternative that matches wins):

1. English contractions ``'s 't 're 've 'm 'll 'd`` (ASCII case-insensitive).
2. An optional single non-letter, non-digit, non-newline prefix, then a run
   of letters: ``" hello"``, ``"(hello"``.
3. One to three digits: numbers tokenize in groups of three.
4. An optional space, then a run of symbols/punctuation, then any newlines.
5. Whitespace ending in a newline: ``"  \\n"``.
6. A whitespace run that is not followed by non-whitespace, i.e. trailing
   whitespace, or a run that leaves its last space to prefix the next word.
7. Any remaining whitespace run.

"Letter" means Unicode categories ``L*`` **and** ``M*`` (combining marks):
unlike a bare ``\\p{L}`` this keeps Devanagari vowel signs, Thai tone marks and
other marks inside their word. "Digit" means ``N*``. Whitespace is
``str.isspace``.

The classes are built from ``unicodedata`` once, then compiled into a single
``re`` pattern, so the scan runs in the C regex engine. The chunks always
concatenate back to the input exactly.
"""

from __future__ import annotations

import functools
import re
import sys
import unicodedata

PRETOKENIZER_ID = 1  # stored in the serialized tokenizer; bump if the rules change


class _RangeBuilder:
    """Accumulates ascending code points into regex class ranges."""

    def __init__(self) -> None:
        self.parts: list[str] = []
        self._start = -1
        self._prev = -2

    def add(self, cp: int) -> None:
        if cp != self._prev + 1:
            self._flush()
            self._start = cp
        self._prev = cp

    def _flush(self) -> None:
        if self._start >= 0:
            lo, hi = self._start, self._prev
            self.parts.append(f"\\U{lo:08x}" if lo == hi else f"\\U{lo:08x}-\\U{hi:08x}")

    def finish(self) -> str:
        self._flush()
        self._start = -1
        return "".join(self.parts)


def _classes() -> dict[str, str]:
    """Letter (L*, M*) and number (N*) ranges, split into BMP and astral planes.

    The split matters for speed: ``re`` compiles BMP ranges into an O(1)
    bitmap but checks astral ranges linearly, so astral ranges are only
    consulted (behind a one-range guard) for astral characters. Measured 3x
    faster than one combined class on ASCII-heavy text.
    """
    builders = {key: _RangeBuilder() for key in ("LB", "LA", "NB", "NA")}
    for cp in range(sys.maxunicode + 1):
        if 0xD800 <= cp <= 0xDFFF:
            continue
        major = unicodedata.category(chr(cp))[0]
        plane = "B" if cp <= 0xFFFF else "A"
        if major in "LM":
            builders["L" + plane].add(cp)
        elif major == "N":
            builders["N" + plane].add(cp)
    return {key: b.finish() for key, b in builders.items()}


@functools.lru_cache(maxsize=1)
def _pattern() -> "re.Pattern[str]":
    c = _classes()
    astral = "[\\U00010000-\\U0010ffff]"
    letter = f"(?:[{c['LB']}]|(?={astral})[{c['LA']}])"
    number = f"(?:[{c['NB']}]|(?={astral})[{c['NA']}])"
    # Neither letter nor number; may be whitespace, so callers add (?!\s) etc.
    other = f"(?:(?!{astral})[^{c['LB']}{c['NB']}]|(?={astral})[^{c['LA']}{c['NA']}])"
    source = (
        # ASCII-only on purpose: (?i) would also fold U+017F (long s), U+212A (Kelvin), ...
        "'(?:[sStTmMdD]|[rR][eE]|[vV][eE]|[lL][lL])"
        f"|(?:(?![\\r\\n]){other})?{letter}+"
        f"|{number}{{1,3}}"
        f"| ?(?:(?!\\s){other})+[\\r\\n]*"
        "|\\s*[\\r\\n]+"
        "|\\s+(?!\\S)"
        "|\\s+"
    )
    return re.compile(source)


def pretokenize(text: str) -> list[str]:
    """Split ``text`` into BPE chunks; ``"".join(pretokenize(t)) == t``."""
    return _pattern().findall(text)


def iter_pretokenize(text: str):
    """Lazy variant of :func:`pretokenize` for very large documents."""
    for match in _pattern().finditer(text):
        yield match.group(0)
