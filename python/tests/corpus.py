"""Deterministic synthetic multilingual corpus for tests."""

from __future__ import annotations

import random

_SYLLABLES_LATIN = [c + v for c in "bcdfghjklmnprstvwz" for v in "aeiou"] + ["th", "sh", "ch", "qu", "str"]
_SCRIPTS = [
    "αβγδεζηθικλμνξοπρστυφχψω",
    "абвгдежзийклмнопрстуфхцчшщыэюя",
    "कखगघचछजझटठडढतथदधनपफबभमयरलवशसह",
    "的一是不了人我在有他这中大来上个国到说们为子和你地出道也时年",
]
_MARKS_DEVANAGARI = "ािीुूेैोौं्"
_PUNCT = [".", ",", "!", "?", ";", ":", " -", " (", ")", "\"", "'s", "'re", " {", "}", "();", " ->", " =="]


def make_lexicon(rng: random.Random, size: int) -> list[str]:
    words: set[str] = set()
    while len(words) < size:
        kind = rng.random()
        if kind < 0.75:
            w = "".join(rng.choice(_SYLLABLES_LATIN) for _ in range(rng.randint(1, 5)))
            if rng.random() < 0.2:
                w = w.capitalize()
        elif kind < 0.97:
            script = rng.choice(_SCRIPTS)
            w = "".join(rng.choice(script) for _ in range(rng.randint(2, 7)))
            if script[0] == "क":
                w = "".join(ch + (rng.choice(_MARKS_DEVANAGARI) if rng.random() < 0.4 else "") for ch in w)
        else:
            w = "".join(chr(rng.randint(0x1F600, 0x1F64F)) for _ in range(rng.randint(1, 2)))
        words.add(w)
    return sorted(words)


def make_corpus(seed: int, *, lexicon_size: int, n_words: int, n_docs: int) -> list[str]:
    """Zipf-distributed words with punctuation, numbers, newlines and
    occasional special-token spellings (which training must ignore)."""
    rng = random.Random(seed)
    lexicon = make_lexicon(rng, lexicon_size)
    rng.shuffle(lexicon)
    weights = [1.0 / (rank + 1) ** 0.9 for rank in range(len(lexicon))]
    picks = rng.choices(lexicon, weights=weights, k=n_words)
    docs: list[str] = []
    per_doc = max(1, n_words // n_docs)
    for d in range(n_docs):
        parts: list[str] = []
        for w in picks[d * per_doc : (d + 1) * per_doc]:
            r = rng.random()
            parts.append(w if not parts else " " + w)
            if r < 0.08:
                parts.append(rng.choice(_PUNCT))
            elif r < 0.10:
                parts.append(f" {rng.randint(0, 99999)}")
            elif r < 0.12:
                parts.append("\n" if rng.random() < 0.7 else "\n\n")
            elif r < 0.1205:
                parts.append(" <|tool_call|>")
        docs.append("".join(parts))
    return docs
