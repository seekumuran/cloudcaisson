"""Shared helpers for the bb_lm model / training tests."""

from __future__ import annotations

import math
import os
import shutil
import subprocess
import tempfile

import numpy as np
import torch

from bb_lm.model import LMConfig

PROBE_ENV = "BB_LM_PROBE"


def tiny_config(**changes) -> LMConfig:
    base = LMConfig(vocab=97, dim=48, layers=2, heads=6, kv_heads=2, ffn=100, max_context=64)
    return base.with_(**changes) if changes else base


def probe_path() -> str | None:
    path = os.environ.get(PROBE_ENV)
    return path if path and os.path.exists(path) else None


def run_probe(*args: str) -> subprocess.CompletedProcess:
    exe = probe_path()
    if exe is None:
        raise RuntimeError(f"{PROBE_ENV} is not set to the blackbox_lm_probe executable")
    return subprocess.run([exe, *args], capture_output=True, text=True, timeout=120)


def probe_logits(model_path: str, tokens: list[int], vocab: int) -> np.ndarray:
    """(len(tokens) + 1) x vocab: per-token decode rows, then the batched-prefill last row."""
    with tempfile.TemporaryDirectory() as d:
        out = os.path.join(d, "logits.f32")
        r = run_probe("logits", model_path, out, *map(str, tokens))
        if r.returncode != 0:
            raise AssertionError(f"probe failed ({r.returncode}): {r.stderr}")
        rows = np.fromfile(out, dtype="<f4")
    return rows.reshape(len(tokens) + 1, vocab)


def relative_error(a: np.ndarray, b: np.ndarray) -> float:
    """max |a - b| relative to the logits' scale (same metric as the C++ engine tests)."""
    scale = max(1.0, float(np.abs(b).max()))
    return float(np.abs(a - b).max()) / scale


class TempDir:
    def __enter__(self) -> str:
        self.path = tempfile.mkdtemp(prefix="bblm-")
        return self.path

    def __exit__(self, *exc) -> None:
        shutil.rmtree(self.path, ignore_errors=True)


def reference_forward(model, tokens: list[int]) -> torch.Tensor:
    """Naive single-sequence forward in float64 with explicit loops: an oracle that shares
    no code with bb_lm.model.transformer (own RoPE, attention, norm and MLP)."""
    c = model.config
    sd = {k: v.detach().double() for k, v in model.state_dict().items()}
    hd = c.head_dim
    half = hd // 2
    group = c.heads // c.kv_heads

    def rms(x, w):
        return x / math.sqrt(float((x * x).mean()) + c.norm_eps) * w

    def rope(v, pos):
        out = v.clone()
        for i in range(half):
            theta = pos * c.rope_theta ** (-2.0 * i / hd)
            co, si = math.cos(theta), math.sin(theta)
            out[i] = v[i] * co - v[i + half] * si
            out[i + half] = v[i] * si + v[i + half] * co
        return out

    xs = [sd["model.embed_tokens.weight"][t].clone() for t in tokens]
    for layer in range(c.layers):
        p = f"model.layers.{layer}."
        keys, values, outs = [], [], []
        for pos, x in enumerate(xs):
            h = rms(x, sd[p + "input_layernorm.weight"])
            q = sd[p + "self_attn.q_proj.weight"] @ h
            k = sd[p + "self_attn.k_proj.weight"] @ h
            v = sd[p + "self_attn.v_proj.weight"] @ h
            keys.append([rope(k[j * hd:(j + 1) * hd], pos) for j in range(c.kv_heads)])
            values.append([v[j * hd:(j + 1) * hd] for j in range(c.kv_heads)])
            att = []
            for head in range(c.heads):
                qh = rope(q[head * hd:(head + 1) * hd], pos)
                kvh = head // group
                scores = torch.tensor([float(qh @ keys[t][kvh]) / math.sqrt(hd) for t in range(pos + 1)],
                                      dtype=torch.float64)
                w = torch.softmax(scores, dim=0)
                att.append(sum(w[t] * values[t][kvh] for t in range(pos + 1)))
            x = x + sd[p + "self_attn.o_proj.weight"] @ torch.cat(att)
            h = rms(x, sd[p + "post_attention_layernorm.weight"])
            g = sd[p + "mlp.gate_proj.weight"] @ h
            u = sd[p + "mlp.up_proj.weight"] @ h
            outs.append(x + sd[p + "mlp.down_proj.weight"] @ (g * torch.sigmoid(g) * u))
        xs = outs
    head_w = sd["model.embed_tokens.weight"] if c.tie_embeddings else sd["lm_head.weight"]
    return torch.stack([head_w @ rms(x, sd["model.norm.weight"]) for x in xs])
