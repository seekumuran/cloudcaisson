"""Deliberately naive reference implementations used as test oracles.

They share no code with ``bb_lm.tokenizer``: the pre-tokenizer is a
character-by-character scanner over ``unicodedata`` categories, and the trainer
recounts every pair from scratch on every step.
"""

from __future__ import annotations

import unicodedata


def _is_letter(ch: str) -> bool:
    return unicodedata.category(ch)[0] in "LM"


def _is_number(ch: str) -> bool:
    return unicodedata.category(ch)[0] == "N"


def _is_space(ch: str) -> bool:
    return ch.isspace()


def _is_other(ch: str) -> bool:
    return not (_is_letter(ch) or _is_number(ch) or _is_space(ch))


def reference_pretokenize(text: str) -> list[str]:
    out: list[str] = []
    i, n = 0, len(text)
    while i < n:
        end = _match_at(text, i)
        out.append(text[i:end])
        i = end
    return out


def _run(text: str, i: int, pred) -> int:
    while i < len(text) and pred(text[i]):
        i += 1
    return i


def _match_at(text: str, i: int) -> int:
    n = len(text)
    ch = text[i]
    # 1. contractions, first alternative in order: 's 't 're 've 'm 'll 'd
    if ch == "'":
        for suffix in ("s", "t", "re", "ve", "m", "ll", "d"):
            seg = text[i + 1 : i + 1 + len(suffix)]
            if seg.isascii() and seg.lower() == suffix:
                return i + 1 + len(suffix)
    # 2. [^\r\n L N]? L+
    if _is_letter(ch):
        return _run(text, i, _is_letter)
    if ch not in "\r\n" and not _is_letter(ch) and not _is_number(ch) and i + 1 < n and _is_letter(text[i + 1]):
        return _run(text, i + 1, _is_letter)
    # 3. N{1,3}
    if _is_number(ch):
        j = i
        while j < n and j - i < 3 and _is_number(text[j]):
            j += 1
        return j
    # 4. " "? other+ [\r\n]*
    start = i + 1 if ch == " " and i + 1 < n and _is_other(text[i + 1]) else i
    if _is_other(text[start]):
        j = _run(text, start, _is_other)
        return _run(text, j, lambda c: c in "\r\n")
    # whitespace rules
    j = _run(text, i, _is_space)
    assert j > i
    # 5. \s*[\r\n]+  -> ends right after the last newline in the run
    last_nl = max((k for k in range(i, j) if text[k] in "\r\n"), default=-1)
    if last_nl >= 0:
        return last_nl + 1
    # 6. \s+(?!\S)
    if j == n:
        return j
    if j - 1 > i:
        return j - 1
    # 7. \s+
    return j


def reference_train(chunk_counts: dict[bytes, int], num_merges: int, byte_base: int, min_frequency: int):
    words = {bytes(k): [byte_base + b for b in k] for k in chunk_counts}
    merges: list[tuple[int, int]] = []
    next_id = byte_base + 256
    while len(merges) < num_merges:
        counts: dict[tuple[int, int], int] = {}
        for key, word in words.items():
            for pair in zip(word, word[1:]):
                counts[pair] = counts.get(pair, 0) + chunk_counts[key]
        if not counts:
            break
        best = min(counts, key=lambda p: (-counts[p], p))
        if counts[best] < min_frequency:
            break
        merges.append(best)
        for key, word in words.items():
            out, i = [], 0
            while i < len(word):
                if i + 1 < len(word) and (word[i], word[i + 1]) == best:
                    out.append(next_id)
                    i += 2
                else:
                    out.append(word[i])
                    i += 1
            words[key] = out
        next_id += 1
    return merges, words
