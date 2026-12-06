"""safetensors reader/writer, from scratch, byte-compatible with bb-runtime.

Layout: ``[u64 LE header length N][N bytes JSON header][data section]``.

The writer reproduces ``serialize_safetensors`` in ``src/runtime/safetensors_writer.cpp``
exactly, so for the same tensors and metadata the Python and C++ writers emit
identical bytes:

* tensors ordered by descending dtype width, then by name (byte order);
* ``__metadata__`` first, keys sorted; compact JSON, no whitespace;
* header padded with spaces to a multiple of 8 so the data section is
  8-aligned and every tensor is naturally aligned in a mapped file;
* data ranges tile the data section with no holes.

The reader validates the same invariants the C++ parser enforces by default
(exact tiling, known dtypes, byte counts matching shapes, no unknown fields).
This module only handles raw bytes; ``bb_lm.model.export`` converts tensors.
"""

from __future__ import annotations

from dataclasses import dataclass
import json
import os
import struct
import tempfile

DTYPE_BITS: dict[str, int] = {
    "BOOL": 8, "U8": 8, "I8": 8, "F8_E4M3": 8, "F8_E5M2": 8,
    "I16": 16, "U16": 16, "F16": 16, "BF16": 16,
    "I32": 32, "U32": 32, "F32": 32,
    "I64": 64, "U64": 64, "F64": 64,
}

MAX_HEADER_BYTES = 100_000_000


class SafetensorsError(ValueError):
    pass


@dataclass(frozen=True)
class RawTensor:
    dtype: str
    shape: tuple[int, ...]
    data: bytes

    def __post_init__(self) -> None:
        if self.dtype not in DTYPE_BITS:
            raise SafetensorsError(f"unknown dtype {self.dtype!r}")
        if any(type(d) is not int or d < 0 for d in self.shape):
            raise SafetensorsError(f"bad shape {self.shape!r}")
        numel = 1
        for d in self.shape:
            numel *= d
        bits = numel * DTYPE_BITS[self.dtype]
        if bits % 8 != 0 or bits // 8 != len(self.data):
            raise SafetensorsError(
                f"{self.dtype}{list(self.shape)} needs {bits / 8:g} bytes, got {len(self.data)}"
            )


def _json_string(s: str) -> str:
    # Matches the C++ append_json_string: escape '"', '\\' and control characters only.
    out = ['"']
    for ch in s:
        if ch == '"':
            out.append('\\"')
        elif ch == "\\":
            out.append("\\\\")
        elif ord(ch) < 0x20:
            out.append({"\b": "\\b", "\f": "\\f", "\n": "\\n", "\r": "\\r", "\t": "\\t"}.get(ch, f"\\u{ord(ch):04x}"))
        else:
            out.append(ch)
    out.append('"')
    return "".join(out)


def serialize(tensors: dict[str, RawTensor], metadata: dict[str, str] | None = None) -> bytes:
    metadata = metadata or {}
    for name in tensors:
        if not name or name == "__metadata__":
            raise SafetensorsError(f"invalid tensor name {name!r}")
    for key, value in metadata.items():
        if not isinstance(key, str) or not isinstance(value, str):
            raise SafetensorsError("metadata must map str -> str")

    order = sorted(tensors, key=lambda n: (-DTYPE_BITS[tensors[n].dtype], n.encode("utf-8")))
    parts: list[str] = []
    if metadata:
        items = sorted(metadata.items(), key=lambda kv: kv[0].encode("utf-8"))
        parts.append('"__metadata__":{' + ",".join(f"{_json_string(k)}:{_json_string(v)}" for k, v in items) + "}")
    offset = 0
    for name in order:
        t = tensors[name]
        end = offset + len(t.data)
        shape = "[" + ",".join(str(d) for d in t.shape) + "]"
        parts.append(f'{_json_string(name)}:{{"dtype":"{t.dtype}","shape":{shape},"data_offsets":[{offset},{end}]}}')
        offset = end
    header = ("{" + ",".join(parts) + "}").encode("utf-8")
    header += b" " * ((8 - len(header) % 8) % 8)
    chunks = [struct.pack("<Q", len(header)), header]
    chunks.extend(tensors[name].data for name in order)
    return b"".join(chunks)


def deserialize(blob: bytes) -> tuple[dict[str, RawTensor], dict[str, str]]:
    if len(blob) < 8:
        raise SafetensorsError("file shorter than the 8-byte header length")
    (n,) = struct.unpack_from("<Q", blob, 0)
    if n > MAX_HEADER_BYTES or 8 + n > len(blob):
        raise SafetensorsError(f"header length {n} does not fit the file")
    try:
        header = json.loads(blob[8 : 8 + n].decode("utf-8"), object_pairs_hook=_no_duplicates)
    except (UnicodeDecodeError, json.JSONDecodeError) as exc:
        raise SafetensorsError(f"bad header: {exc}") from exc
    if not isinstance(header, dict):
        raise SafetensorsError("header must be a JSON object")
    data = memoryview(blob)[8 + n :]
    metadata = header.pop("__metadata__", None) or {}
    if not isinstance(metadata, dict) or not all(isinstance(v, str) for v in metadata.values()):
        raise SafetensorsError("__metadata__ must be an object of strings")

    tensors: dict[str, RawTensor] = {}
    ranges: list[tuple[int, int, str]] = []
    for name, entry in header.items():
        if not isinstance(entry, dict) or set(entry) != {"dtype", "shape", "data_offsets"}:
            raise SafetensorsError(f"tensor {name!r}: need exactly dtype, shape, data_offsets")
        begin, end = entry["data_offsets"]
        if not (type(begin) is int and type(end) is int and 0 <= begin <= end <= len(data)):
            raise SafetensorsError(f"tensor {name!r}: bad data_offsets")
        tensors[name] = RawTensor(entry["dtype"], tuple(entry["shape"]), bytes(data[begin:end]))
        ranges.append((begin, end, name))
    cursor = 0
    for begin, end, name in sorted(ranges):
        if begin != cursor:
            raise SafetensorsError(f"tensor {name!r}: data section has a hole or overlap at {cursor}")
        cursor = end
    if cursor != len(data):
        raise SafetensorsError("trailing bytes after the last tensor")
    return tensors, dict(metadata)


def _no_duplicates(pairs):
    out = {}
    for k, v in pairs:
        if k in out:
            raise SafetensorsError(f"duplicate key {k!r}")
        out[k] = v
    return out


def save(path: str | os.PathLike, tensors: dict[str, RawTensor], metadata: dict[str, str] | None = None) -> None:
    blob = serialize(tensors, metadata)
    path = os.fspath(path)
    fd, tmp = tempfile.mkstemp(prefix=".tmp-", dir=os.path.dirname(os.path.abspath(path)))
    try:
        with os.fdopen(fd, "wb") as f:
            f.write(blob)
            f.flush()
            os.fsync(f.fileno())
        os.replace(tmp, path)
    except BaseException:
        if os.path.exists(tmp):
            os.unlink(tmp)
        raise


def load(path: str | os.PathLike) -> tuple[dict[str, RawTensor], dict[str, str]]:
    with open(path, "rb") as f:
        return deserialize(f.read())
