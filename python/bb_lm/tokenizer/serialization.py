"""Tokenizer serialization.

Binary ``.bbtok`` (canonical; what the runtime loads). All integers are
little-endian::

    off  size  field
    0    8     magic  b"BBTOK\\x00\\r\\n"  (the CR LF catches text-mode corruption)
    8    4     u32 format version (1)
    12   1     u8  normalization form (0 NONE, 1 NFC, 2 NFKC)
    13   1     u8  pre-tokenizer id
    14   2     u16 reserved, must be 0
    16   4     u32 S = number of special tokens
    20   4     u32 M = number of merges
    24   4     u32 vocab size, must equal S + 256 + M
    28   4     u32 reserved, must be 0
    32   ...   S x { u8 length, length ASCII bytes }   special names, id order
    ...  8*M   M x { u32 left, u32 right }             merges, rank order
    end-32 32  SHA-256 of every preceding byte

The vocabulary bytes are not stored: they are derived from the merges, so a
file cannot contain a vocabulary that disagrees with its merges. Writing is
deterministic (same tokenizer, same bytes) and atomic (temp file + rename).
Reading validates every field and rejects trailing bytes.

JSON (``.json``) is an inspection/interchange format carrying the same data
plus the decoded vocabulary (hex bytes, and text where valid UTF-8). On load
the vocabulary is recomputed from the merges and must match exactly.
"""

from __future__ import annotations

import hashlib
import json
import os
import struct
import tempfile
import unicodedata

from .bpe import NUM_BYTE_TOKENS, Tokenizer
from .normalization import NormalizationForm
from .special_tokens import SpecialTokens

MAGIC = b"BBTOK\x00\r\n"
FORMAT_VERSION = 1
JSON_FORMAT = "bb_lm.bpe_tokenizer"

_HEADER = struct.Struct("<8sIBBHIIII")
_MERGE = struct.Struct("<II")
_DIGEST_SIZE = 32

assert _HEADER.size == 32


class TokenizerFormatError(ValueError):
    """The serialized tokenizer is malformed, corrupt or unsupported."""


# ---------------------------------------------------------------------- binary


def to_bytes(tok: Tokenizer) -> bytes:
    names = tok.special_tokens.names
    merges = tok.merges
    out = bytearray(
        _HEADER.pack(
            MAGIC,
            FORMAT_VERSION,
            int(tok.normalization),
            tok.pretokenizer_id,
            0,
            len(names),
            len(merges),
            tok.vocab_size,
            0,
        )
    )
    for name in names:
        raw = name.encode("ascii")
        out.append(len(raw))
        out += raw
    for left, right in merges:
        out += _MERGE.pack(left, right)
    out += hashlib.sha256(out).digest()
    return bytes(out)


def from_bytes(data: bytes) -> Tokenizer:
    data = bytes(data)
    if len(data) < _HEADER.size + _DIGEST_SIZE:
        raise TokenizerFormatError(f"file too short ({len(data)} bytes)")
    body, digest = data[:-_DIGEST_SIZE], data[-_DIGEST_SIZE:]
    if body[:8] != MAGIC:
        raise TokenizerFormatError("bad magic: not a .bbtok file (or text-mode corrupted)")
    if hashlib.sha256(body).digest() != digest:
        raise TokenizerFormatError("SHA-256 mismatch: file is corrupt or truncated")
    (_, version, form, pretok, reserved16, n_special, n_merges, vocab_size, reserved32) = _HEADER.unpack_from(
        body, 0
    )
    if version != FORMAT_VERSION:
        raise TokenizerFormatError(f"unsupported format version {version}")
    if reserved16 != 0 or reserved32 != 0:
        raise TokenizerFormatError("reserved header fields must be zero")
    try:
        normalization = NormalizationForm(form)
    except ValueError:
        raise TokenizerFormatError(f"unknown normalization form {form}") from None
    if n_special == 0:
        raise TokenizerFormatError("no special tokens")
    if vocab_size != n_special + NUM_BYTE_TOKENS + n_merges:
        raise TokenizerFormatError(
            f"vocab size {vocab_size} != {n_special} specials + 256 bytes + {n_merges} merges"
        )

    pos = _HEADER.size
    names: list[str] = []
    for i in range(n_special):
        if pos >= len(body):
            raise TokenizerFormatError(f"truncated in special token {i}")
        length = body[pos]
        pos += 1
        raw = body[pos : pos + length]
        if len(raw) != length:
            raise TokenizerFormatError(f"truncated in special token {i}")
        pos += length
        try:
            names.append(raw.decode("ascii"))
        except UnicodeDecodeError:
            raise TokenizerFormatError(f"special token {i} is not ASCII") from None

    expected_end = pos + n_merges * _MERGE.size
    if expected_end != len(body):
        raise TokenizerFormatError(
            f"merge table needs {n_merges * _MERGE.size} bytes, found {len(body) - pos}"
        )
    merges = [m for m in _MERGE.iter_unpack(body[pos:expected_end])]
    try:
        return Tokenizer(merges, SpecialTokens(tuple(names)), normalization, pretok)
    except ValueError as exc:
        raise TokenizerFormatError(str(exc)) from exc


# ---------------------------------------------------------------------- JSON


def to_json_dict(tok: Tokenizer) -> dict:
    vocab = []
    for token_id in range(tok.vocab_size):
        raw = tok.token_bytes(token_id)
        entry: dict = {"id": token_id, "hex": raw.hex()}
        try:
            entry["text"] = raw.decode("utf-8")
        except UnicodeDecodeError:
            pass
        if tok.is_special(token_id):
            entry["special"] = True
        vocab.append(entry)
    return {
        "format": JSON_FORMAT,
        "version": FORMAT_VERSION,
        "normalization": tok.normalization.name,
        "pretokenizer": tok.pretokenizer_id,
        "unicode_version": unicodedata.unidata_version,
        "vocab_size": tok.vocab_size,
        "special_tokens": list(tok.special_tokens.names),
        "merges": [[left, right] for left, right in tok.merges],
        "vocab": vocab,
    }


def from_json_dict(doc: dict) -> Tokenizer:
    try:
        if doc.get("format") != JSON_FORMAT:
            raise TokenizerFormatError(f"not a {JSON_FORMAT} document")
        if doc.get("version") != FORMAT_VERSION:
            raise TokenizerFormatError(f"unsupported version {doc.get('version')!r}")
        merges = doc["merges"]
        if not isinstance(merges, list) or not all(
            isinstance(m, list) and len(m) == 2 and all(type(x) is int for x in m) for m in merges
        ):
            raise TokenizerFormatError("merges must be a list of [int, int]")
        tok = Tokenizer(
            [tuple(m) for m in merges],
            SpecialTokens(tuple(doc["special_tokens"])),
            NormalizationForm.parse(doc["normalization"]),
            doc["pretokenizer"],
        )
    except (KeyError, TypeError, ValueError) as exc:
        if isinstance(exc, TokenizerFormatError):
            raise
        raise TokenizerFormatError(f"invalid tokenizer JSON: {exc}") from exc
    if doc.get("vocab_size") != tok.vocab_size:
        raise TokenizerFormatError(f"vocab_size {doc.get('vocab_size')!r} != derived {tok.vocab_size}")
    vocab = doc.get("vocab")
    if vocab is not None:
        if not isinstance(vocab, list) or len(vocab) != tok.vocab_size:
            raise TokenizerFormatError("vocab table length does not match merges")
        for token_id, entry in enumerate(vocab):
            if not isinstance(entry, dict):
                raise TokenizerFormatError(f"vocab entry {token_id} is not an object")
            if entry.get("id") != token_id or entry.get("hex") != tok.token_bytes(token_id).hex():
                raise TokenizerFormatError(f"vocab entry {token_id} disagrees with the merges")
    return tok


# ---------------------------------------------------------------------- files


def _atomic_write(path: str, data: bytes) -> None:
    directory = os.path.dirname(os.path.abspath(path))
    fd, tmp = tempfile.mkstemp(prefix=".tmp-", dir=directory)
    try:
        with os.fdopen(fd, "wb") as f:
            f.write(data)
            f.flush()
            os.fsync(f.fileno())
        os.replace(tmp, path)
    except BaseException:
        try:
            os.unlink(tmp)
        except FileNotFoundError:
            pass
        raise


def save(tok: Tokenizer, path: str | os.PathLike) -> None:
    """Write ``.json`` as JSON, anything else as binary ``.bbtok``."""
    path = os.fspath(path)
    if path.lower().endswith(".json"):
        text = json.dumps(to_json_dict(tok), ensure_ascii=False, indent=1, sort_keys=True)
        _atomic_write(path, (text + "\n").encode("utf-8"))
    else:
        _atomic_write(path, to_bytes(tok))


def load(path: str | os.PathLike) -> Tokenizer:
    path = os.fspath(path)
    with open(path, "rb") as f:
        data = f.read()
    if path.lower().endswith(".json"):
        try:
            doc = json.loads(data.decode("utf-8"))
        except (UnicodeDecodeError, json.JSONDecodeError) as exc:
            raise TokenizerFormatError(f"invalid JSON: {exc}") from exc
        if not isinstance(doc, dict):
            raise TokenizerFormatError("top-level JSON value must be an object")
        return from_json_dict(doc)
    return from_bytes(data)
