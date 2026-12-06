"""Byte-level BPE tokenizer: encoding, decoding and the vocabulary model.

Id layout (fixed, see ``special_tokens``)::

    [0, S)               special tokens            S = len(special_tokens)
    [S, S + 256)         one token per byte value  id = S + byte
    [S + 256, V)         learned merges            id = S + 256 + rank

A merge ``(left, right)`` with rank ``r`` produces token ``S + 256 + r`` whose
bytes are ``bytes(left) + bytes(right)``. Both operands must be byte or merge
tokens with a smaller id, so the vocabulary is fully defined by the merge
list. Two different merges may spell the same bytes; they are still distinct
ids and decode identically.

Encoding: split out allowed special tokens, normalize each remaining segment,
pre-tokenize it into chunks, then within each chunk repeatedly merge the
adjacent pair with the lowest rank (all its occurrences, left to right) until
no ranked pair remains. This reproduces exactly the segmentation the trainer
assigned to every training chunk.
"""

from __future__ import annotations

import codecs
from collections.abc import Iterable, Sequence
import re

from .normalization import NormalizationForm, normalize
from .pretokenize import PRETOKENIZER_ID, pretokenize
from .special_tokens import SpecialTokens, default_special_tokens

NUM_BYTE_TOKENS = 256
_CACHE_LIMIT = 1 << 16


def compile_special_pattern(names: Iterable[str]) -> "re.Pattern[str]":
    # Longest first so the alternation is unambiguous even for prefix-sharing
    # names (SpecialTokens already rejects substrings; this is belt and braces).
    ordered = sorted(names, key=len, reverse=True)
    return re.compile("|".join(re.escape(n) for n in ordered))


class Tokenizer:
    """Immutable byte-level BPE tokenizer."""

    def __init__(
        self,
        merges: Sequence[tuple[int, int]],
        special_tokens: Sequence[str] | SpecialTokens | None = None,
        normalization: NormalizationForm | str = NormalizationForm.NFC,
        pretokenizer_id: int = PRETOKENIZER_ID,
    ) -> None:
        if special_tokens is None:
            special_tokens = default_special_tokens()
        if not isinstance(special_tokens, SpecialTokens):
            special_tokens = SpecialTokens(tuple(special_tokens))
        if pretokenizer_id != PRETOKENIZER_ID:
            raise ValueError(
                f"pre-tokenizer {pretokenizer_id} is not supported (this build: {PRETOKENIZER_ID})"
            )
        self._special = special_tokens
        self._normalization = NormalizationForm.parse(normalization)
        self._pretokenizer_id = pretokenizer_id

        s = len(special_tokens)
        self._byte_base = s
        self._merge_base = s + NUM_BYTE_TOKENS

        vocab: list[bytes] = [name.encode("ascii") for name in special_tokens.names]
        vocab.extend(bytes((b,)) for b in range(NUM_BYTE_TOKENS))
        ranks: dict[tuple[int, int], int] = {}
        merge_list: list[tuple[int, int]] = []
        for rank, pair in enumerate(merges):
            if len(pair) != 2:
                raise ValueError(f"merge {rank} is not a pair: {pair!r}")
            left, right = int(pair[0]), int(pair[1])
            limit = self._merge_base + rank
            for operand in (left, right):
                if not s <= operand < limit:
                    raise ValueError(
                        f"merge {rank} operand {operand} outside [{s}, {limit}): operands must be "
                        "byte or earlier merge tokens"
                    )
            if (left, right) in ranks:
                raise ValueError(f"merge {rank} duplicates merge {ranks[(left, right)]}: {(left, right)}")
            ranks[(left, right)] = rank
            merge_list.append((left, right))
            vocab.append(vocab[left] + vocab[right])

        self._merges = tuple(merge_list)
        self._ranks = ranks
        self._vocab = tuple(vocab)
        self._special_ids = special_tokens.ids()
        self._special_re = compile_special_pattern(special_tokens.names)
        self._cache: dict[bytes, tuple[int, ...]] = {}

    # ------------------------------------------------------------------ properties

    @property
    def vocab_size(self) -> int:
        return len(self._vocab)

    @property
    def merges(self) -> tuple[tuple[int, int], ...]:
        return self._merges

    @property
    def special_tokens(self) -> SpecialTokens:
        return self._special

    @property
    def normalization(self) -> NormalizationForm:
        return self._normalization

    @property
    def pretokenizer_id(self) -> int:
        return self._pretokenizer_id

    @property
    def byte_base(self) -> int:
        """Id of the token for byte ``0x00``; byte ``b`` is ``byte_base + b``."""
        return self._byte_base

    def special_id(self, name: str) -> int:
        try:
            return self._special_ids[name]
        except KeyError:
            raise KeyError(f"unknown special token: {name!r}") from None

    def is_special(self, token_id: int) -> bool:
        return 0 <= token_id < self._byte_base

    def token_bytes(self, token_id: int) -> bytes:
        """Raw bytes of a token (a special token's bytes are its ASCII name)."""
        if not 0 <= token_id < len(self._vocab):
            raise IndexError(f"token id {token_id} outside vocabulary of {len(self._vocab)}")
        return self._vocab[token_id]

    def __eq__(self, other: object) -> bool:
        if not isinstance(other, Tokenizer):
            return NotImplemented
        return (
            self._merges == other._merges
            and self._special.names == other._special.names
            and self._normalization == other._normalization
            and self._pretokenizer_id == other._pretokenizer_id
        )

    def __hash__(self) -> int:
        return hash((self._merges, self._special.names, self._normalization))

    def __repr__(self) -> str:
        return (
            f"Tokenizer(vocab_size={self.vocab_size}, merges={len(self._merges)}, "
            f"special={len(self._special)}, normalization={self._normalization.name})"
        )

    # ------------------------------------------------------------------ encoding

    def _bpe(self, chunk: bytes) -> tuple[int, ...]:
        cached = self._cache.get(chunk)
        if cached is not None:
            return cached
        base = self._byte_base
        ids = [base + b for b in chunk]
        ranks = self._ranks
        merge_base = self._merge_base
        while len(ids) >= 2:
            best = -1
            for pair in zip(ids, ids[1:]):
                r = ranks.get(pair)
                if r is not None and (best < 0 or r < best):
                    best = r
            if best < 0:
                break
            left, right = self._merges[best]
            new_id = merge_base + best
            out: list[int] = []
            i = 0
            n = len(ids)
            while i < n:
                if i + 1 < n and ids[i] == left and ids[i + 1] == right:
                    out.append(new_id)
                    i += 2
                else:
                    out.append(ids[i])
                    i += 1
            ids = out
        result = tuple(ids)
        if len(self._cache) >= _CACHE_LIMIT:
            self._cache.clear()
        self._cache[chunk] = result
        return result

    def encode_ordinary(self, text: str) -> list[int]:
        """Encode ``text`` treating any special-token spelling as plain text."""
        out: list[int] = []
        for chunk in pretokenize(normalize(text, self._normalization)):
            out.extend(self._bpe(chunk.encode("utf-8")))
        return out

    def _resolve_special_sets(
        self,
        allowed_special: "str | Iterable[str]",
        disallowed_special: "str | Iterable[str]",
    ) -> tuple[frozenset[str], frozenset[str]]:
        every = frozenset(self._special.names)
        if allowed_special == "all":
            allowed = every
        elif isinstance(allowed_special, str):
            raise ValueError("allowed_special must be 'all' or a collection of token names")
        else:
            allowed = frozenset(allowed_special)
        if disallowed_special == "all":
            disallowed = every - allowed
        elif isinstance(disallowed_special, str):
            raise ValueError("disallowed_special must be 'all' or a collection of token names")
        else:
            disallowed = frozenset(disallowed_special)
        unknown = (allowed | disallowed) - every
        if unknown:
            raise KeyError(f"unknown special tokens: {sorted(unknown)}")
        if allowed & disallowed:
            raise ValueError(f"tokens both allowed and disallowed: {sorted(allowed & disallowed)}")
        return allowed, disallowed

    def encode(
        self,
        text: str,
        *,
        allowed_special: "str | Iterable[str]" = frozenset(),
        disallowed_special: "str | Iterable[str]" = "all",
    ) -> list[int]:
        """Encode ``text``.

        * A special-token spelling in ``allowed_special`` becomes its special id.
        * One in ``disallowed_special`` raises ``ValueError`` (the default for
          every special not allowed), so untrusted text cannot smuggle control
          tokens in unnoticed.
        * Any other spelling is encoded as ordinary text.

        Pass ``disallowed_special=()`` to encode every spelling as plain text.
        """
        allowed, disallowed = self._resolve_special_sets(allowed_special, disallowed_special)
        out: list[int] = []
        pos = 0
        for match in self._special_re.finditer(text):
            name = match.group(0)
            if name in allowed:
                out.extend(self.encode_ordinary(text[pos : match.start()]))
                out.append(self._special_ids[name])
                pos = match.end()
            elif name in disallowed:
                raise ValueError(
                    f"text contains disallowed special token {name!r} at index {match.start()}; "
                    "pass allowed_special to emit it or disallowed_special=() to encode it as text"
                )
        out.extend(self.encode_ordinary(text[pos:]))
        return out

    def encode_batch(self, texts: Iterable[str], **kwargs) -> list[list[int]]:
        return [self.encode(t, **kwargs) for t in texts]

    # ------------------------------------------------------------------ decoding

    def decode_bytes(self, ids: Iterable[int], *, skip_special: bool = False) -> bytes:
        vocab = self._vocab
        size = len(vocab)
        base = self._byte_base
        parts: list[bytes] = []
        for token_id in ids:
            if not 0 <= token_id < size:
                raise IndexError(f"token id {token_id} outside vocabulary of {size}")
            if skip_special and token_id < base:
                continue
            parts.append(vocab[token_id])
        return b"".join(parts)

    def decode(self, ids: Iterable[int], *, errors: str = "replace", skip_special: bool = False) -> str:
        """Decode to text. Byte sequences that are not valid UTF-8 (possible for
        arbitrary id lists) become U+FFFD unless ``errors="strict"``."""
        return self.decode_bytes(ids, skip_special=skip_special).decode("utf-8", errors=errors)

    def stream_decoder(self, *, errors: str = "replace", skip_special: bool = False) -> "StreamDecoder":
        return StreamDecoder(self, errors=errors, skip_special=skip_special)


class StreamDecoder:
    """Incremental decoder for token-by-token generation.

    A multi-byte UTF-8 character is often split over several byte tokens;
    ``push`` returns only completed characters and holds partial ones back.
    """

    def __init__(self, tokenizer: Tokenizer, *, errors: str = "replace", skip_special: bool = False) -> None:
        self._tokenizer = tokenizer
        self._skip_special = skip_special
        self._decoder = codecs.getincrementaldecoder("utf-8")(errors=errors)

    def push(self, token_id: int) -> str:
        if self._skip_special and self._tokenizer.is_special(token_id):
            return ""
        return self._decoder.decode(self._tokenizer.token_bytes(token_id))

    def finish(self) -> str:
        """Flush; an incomplete trailing sequence becomes U+FFFD (or raises)."""
        return self._decoder.decode(b"", final=True)
