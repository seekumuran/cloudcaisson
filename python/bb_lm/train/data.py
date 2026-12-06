"""Tokenized pretraining data: the ``.bbds`` file format and deterministic batching.

``.bbds`` layout (little-endian)::

    off  size  field
    0    8     magic b"BBDS\\x00\\r\\n\\x1a"
    8    4     u32 version (1)
    12   4     u32 bytes per token (2 or 4)
    16   8     u64 token count
    24   4     u32 vocabulary size (every token < this)
    28   4     u32 reserved, 0
    32   ...   tokens
    end-32 32  SHA-256 of every preceding byte

Documents are stored back to back as ``<|begin_of_text|> doc <|end_of_text|>``.
Opening a dataset memory-maps the tokens. The digest is checked by default,
and it also serves as the dataset fingerprint that training checkpoints record.

Batches do not depend on any sampler state. The window offsets of micro-batch
``m`` at optimizer step ``s`` are a pure function of ``(seed, s, m)``, so
resuming at step ``s`` sees exactly the batches an uninterrupted run would
have seen.
"""

from __future__ import annotations

from collections.abc import Iterable, Iterator
from dataclasses import dataclass
import hashlib
import os
import struct
import tempfile

import numpy as np
import torch

MAGIC = b"BBDS\x00\r\n\x1a"
VERSION = 1
_HEADER = struct.Struct("<8sIIQII")
assert _HEADER.size == 32


class DatasetFormatError(ValueError):
    pass


def write_dataset(path: str | os.PathLike, documents: Iterable[list[int]], vocab_size: int) -> str:
    """Stream token documents to ``path``; returns the SHA-256 hex digest."""
    width = 2 if vocab_size <= 0x1_0000 else 4
    dtype = np.dtype("<u2") if width == 2 else np.dtype("<u4")
    path = os.fspath(path)
    fd, tmp = tempfile.mkstemp(prefix=".tmp-", dir=os.path.dirname(os.path.abspath(path)))
    try:
        digest = hashlib.sha256()
        count = 0
        with os.fdopen(fd, "w+b") as f:
            f.write(b"\x00" * _HEADER.size)
            for doc in documents:
                arr = np.asarray(doc, dtype=np.int64)
                if arr.size and (arr.min() < 0 or arr.max() >= vocab_size):
                    raise ValueError(f"token outside [0, {vocab_size})")
                f.write(arr.astype(dtype).tobytes())
                count += arr.size
            header = _HEADER.pack(MAGIC, VERSION, width, count, vocab_size, 0)
            f.seek(0)
            f.write(header)
            f.seek(0)
            while chunk := f.read(1 << 20):
                digest.update(chunk)
            f.seek(0, os.SEEK_END)
            f.write(digest.digest())
            f.flush()
            os.fsync(f.fileno())
        os.replace(tmp, path)
    except BaseException:
        if os.path.exists(tmp):
            os.unlink(tmp)
        raise
    return digest.hexdigest()


class TokenDataset:
    def __init__(self, path: str | os.PathLike, *, verify: bool = True) -> None:
        self.path = os.fspath(path)
        size = os.path.getsize(self.path)
        if size < _HEADER.size + 32:
            raise DatasetFormatError("file too short")
        with open(self.path, "rb") as f:
            magic, version, width, count, vocab, reserved = _HEADER.unpack(f.read(_HEADER.size))
            if magic != MAGIC:
                raise DatasetFormatError("bad magic: not a .bbds file")
            if version != VERSION or reserved != 0 or width not in (2, 4):
                raise DatasetFormatError("unsupported header")
            if _HEADER.size + count * width + 32 != size:
                raise DatasetFormatError("token count does not match file size")
            f.seek(size - 32)
            stored = f.read(32)
            if verify:
                f.seek(0)
                digest = hashlib.sha256()
                remaining = size - 32
                while remaining:
                    chunk = f.read(min(1 << 20, remaining))
                    digest.update(chunk)
                    remaining -= len(chunk)
                if digest.digest() != stored:
                    raise DatasetFormatError("SHA-256 mismatch: dataset is corrupt")
        self.sha256 = stored.hex()
        self.vocab_size = vocab
        self.tokens = np.memmap(self.path, dtype="<u2" if width == 2 else "<u4", mode="r",
                                offset=_HEADER.size, shape=(count,))

    def __len__(self) -> int:
        return int(self.tokens.shape[0])

    def window_starts(self, seed: int, step: int, micro: int, batch: int, seq_len: int) -> torch.Tensor:
        limit = len(self) - seq_len - 1
        if limit < 0:
            raise ValueError(f"dataset of {len(self)} tokens is shorter than seq_len + 1 = {seq_len + 1}")
        # Mix (seed, step, micro) into one 63-bit generator seed with SHA-256: no
        # correlation between neighbouring steps, and no state to checkpoint.
        key = hashlib.sha256(struct.pack("<qqq", seed, step, micro)).digest()
        gen = torch.Generator().manual_seed(int.from_bytes(key[:8], "little") >> 1)
        return torch.randint(0, limit + 1, (batch,), generator=gen)

    def batch(self, seed: int, step: int, micro: int, batch: int, seq_len: int) -> tuple[torch.Tensor, torch.Tensor]:
        starts = self.window_starts(seed, step, micro, batch, seq_len)
        rows = np.stack([np.asarray(self.tokens[s : s + seq_len + 1], dtype=np.int64) for s in starts.tolist()])
        block = torch.from_numpy(rows)
        return block[:, :-1].contiguous(), block[:, 1:].contiguous()

    def sequential_batches(self, batch: int, seq_len: int, max_batches: int) -> Iterator[tuple[torch.Tensor, torch.Tensor]]:
        """Non-overlapping windows from the start, for deterministic evaluation."""
        stride = seq_len
        n_windows = (len(self) - 1) // stride
        for b in range(min(max_batches, n_windows // batch)):
            rows = []
            for i in range(batch):
                s = (b * batch + i) * stride
                rows.append(np.asarray(self.tokens[s : s + seq_len + 1], dtype=np.int64))
            block = torch.from_numpy(np.stack(rows))
            yield block[:, :-1].contiguous(), block[:, 1:].contiguous()


@dataclass(frozen=True)
class PrepareStats:
    documents: int
    tokens: int
    sha256: str


def prepare_dataset(
    texts: Iterable[str],
    tokenizer,
    path: str | os.PathLike,
) -> PrepareStats:
    """Tokenize documents with a bb_lm tokenizer into a ``.bbds`` file.

    Special-token spellings in the raw text are encoded as plain text, never as
    control tokens.
    """
    from ..tokenizer import special_tokens as stoks

    bos = tokenizer.special_id(stoks.BOS)
    eos = tokenizer.special_id(stoks.EOS)
    counts = {"docs": 0, "tokens": 0}

    def docs():
        for text in texts:
            ids = [bos, *tokenizer.encode(text, disallowed_special=()), eos]
            counts["docs"] += 1
            counts["tokens"] += len(ids)
            yield ids

    digest = write_dataset(path, docs(), tokenizer.vocab_size)
    return PrepareStats(counts["docs"], counts["tokens"], digest)
