"""Unicode normalization applied to text before byte-level BPE.

The tokenizer works on UTF-8 bytes, so it can represent any string. The
normalizer only canonicalizes equivalent spellings so that they share tokens:
``"e" + U+0301`` and ``U+00E9`` both become ``U+00E9`` under NFC.

Forms:

* ``NFC``  (default) canonical composition. Never changes how text looks.
* ``NFKC`` compatibility composition. Also folds ligatures, full-width forms,
  superscripts and similar; lossy (``"x²"`` becomes ``"x2"``).
* ``NONE`` no change; ``decode(encode(s)) == s`` for every string.

``decode(encode(s)) == normalize(s)`` holds for every form. Line endings,
whitespace and case are never altered.

Lone surrogates (``"\\ud800"``) are not valid Unicode scalar values and cannot
be UTF-8 encoded; they are rejected with ``ValueError`` rather than silently
replaced, so encoding is never lossy beyond the chosen normalization form.
"""

from __future__ import annotations

import enum
import unicodedata


class NormalizationForm(enum.IntEnum):
    """Stored as a single byte in the serialized tokenizer; values are stable."""

    NONE = 0
    NFC = 1
    NFKC = 2

    @classmethod
    def parse(cls, value: "str | int | NormalizationForm") -> "NormalizationForm":
        if isinstance(value, NormalizationForm):
            return value
        if isinstance(value, int):
            return cls(value)
        try:
            return cls[value.upper()]
        except KeyError:
            raise ValueError(f"unknown normalization form: {value!r}") from None


def _check_scalar_values(text: str) -> None:
    for i, ch in enumerate(text):
        if 0xD800 <= ord(ch) <= 0xDFFF:
            raise ValueError(f"lone surrogate U+{ord(ch):04X} at index {i}")


def normalize(text: str, form: NormalizationForm = NormalizationForm.NFC) -> str:
    """Normalize ``text``; raises ``ValueError`` on lone surrogates."""
    if not isinstance(text, str):
        raise TypeError(f"expected str, got {type(text).__name__}")
    if text.isascii():
        return text  # ASCII is invariant under every form; skip the scan.
    _check_scalar_values(text)
    if form is NormalizationForm.NONE:
        return text
    name = "NFC" if form is NormalizationForm.NFC else "NFKC"
    if unicodedata.is_normalized(name, text):
        return text
    return unicodedata.normalize(name, text)
