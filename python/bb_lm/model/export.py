"""PyTorch <-> safetensors conversion for bb-runtime checkpoints.

Matrices are written as F32, BF16 or F16. Norm weights are always written as
F32, because the C++ runtime reads them as raw ``float*``. With tied
embeddings only ``model.embed_tokens.weight`` is written, and
``bb.tie_embeddings = "true"`` tells the runtime to reuse it as the LM head.
"""

from __future__ import annotations

import os

import torch

from .. import safetensors as st
from .config import LMConfig
from .transformer import BBLM

_TORCH_DTYPES = {"F32": torch.float32, "BF16": torch.bfloat16, "F16": torch.float16}
_BITS_VIEW = {torch.float32: torch.int32, torch.bfloat16: torch.int16, torch.float16: torch.int16}


def tensor_to_raw(t: torch.Tensor, dtype: str) -> st.RawTensor:
    target = _TORCH_DTYPES[dtype]
    data = t.detach().to("cpu", target).contiguous()
    # numpy has no bfloat16: reinterpret the bits as an integer type, then take the bytes.
    raw = data.view(_BITS_VIEW[target]).numpy().astype(f"<i{data.element_size()}", copy=False).tobytes()
    return st.RawTensor(dtype, tuple(data.shape), raw)


def raw_to_tensor(raw: st.RawTensor) -> torch.Tensor:
    if raw.dtype not in _TORCH_DTYPES:
        raise ValueError(f"unsupported dtype {raw.dtype}")
    target = _TORCH_DTYPES[raw.dtype]
    bits = torch.frombuffer(bytearray(raw.data), dtype=_BITS_VIEW[target]) if raw.data else torch.empty(0, dtype=_BITS_VIEW[target])
    return bits.view(target).reshape(raw.shape).clone()


def checkpoint_tensors(model: BBLM, dtype: str = "F32") -> dict[str, st.RawTensor]:
    if dtype not in _TORCH_DTYPES:
        raise ValueError(f"dtype must be one of {sorted(_TORCH_DTYPES)}")
    out: dict[str, st.RawTensor] = {}
    for name, p in model.named_parameters():  # tied weight appears once, as embed_tokens
        is_norm = p.dim() == 1
        out[name] = tensor_to_raw(p, "F32" if is_norm else dtype)
    expected_head = not model.config.tie_embeddings
    if ("lm_head.weight" in out) != expected_head:
        raise AssertionError("tied/untied state does not match the parameter list")
    return out


def export_safetensors(
    model: BBLM,
    path: str | os.PathLike,
    *,
    dtype: str = "F32",
    extra_metadata: dict[str, str] | None = None,
) -> None:
    metadata = dict(extra_metadata or {})
    clash = set(metadata) & set(model.config.to_metadata())
    if clash:
        raise ValueError(f"extra metadata may not override model keys: {sorted(clash)}")
    metadata.update(model.config.to_metadata())
    metadata["bb.weights_dtype"] = dtype
    st.save(path, checkpoint_tensors(model, dtype), metadata)


def load_safetensors(path: str | os.PathLike) -> tuple[BBLM, dict[str, str]]:
    """Rebuild a model from a bb-lm checkpoint (one this package exported)."""
    tensors, metadata = st.load(path)
    config = LMConfig.from_metadata(metadata)
    model = BBLM.from_seed(config, 0)
    expected = {name for name, _ in model.named_parameters()}
    if set(tensors) != expected:
        missing, extra = expected - set(tensors), set(tensors) - expected
        raise ValueError(f"tensor set mismatch: missing {sorted(missing)}, unexpected {sorted(extra)}")
    with torch.no_grad():
        for name, p in model.named_parameters():
            t = raw_to_tensor(tensors[name])
            if tuple(t.shape) != tuple(p.shape):
                raise ValueError(f"{name}: shape {tuple(t.shape)} != {tuple(p.shape)}")
            p.copy_(t.float())
    return model, metadata
