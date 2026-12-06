"""bb-lm: a decoder-only Transformer in PyTorch.

Architecture (Llama family, matching bb-runtime's C++ engine op for op):

    x = embed[tokens]
    for each layer:
        x = x + o_proj(Attention(rope(q_proj(rms(x))), rope(k_proj(rms(x))), v_proj(rms(x))))
        x = x + down_proj(silu(gate_proj(rms(x))) * up_proj(rms(x)))
    logits = lm_head(rms(x))            # lm_head.weight IS embed.weight when tied

* **RMSNorm**: ``x / sqrt(mean(x^2) + eps) * w``, computed in float32.
* **RoPE**: "rotate-half" layout (dimension ``i`` pairs with ``i + head_dim/2``),
  ``inv_freq_i = theta^(-2i/head_dim)``, angles computed in float64 and cast to
  float32, as the C++ ``RopeTable`` does.
* **GQA**: ``kv_heads`` key/value heads shared by groups of ``heads / kv_heads``
  query heads; query head ``h`` reads KV head ``h // group``.
* **SwiGLU** MLP, no biases anywhere.
* **Weight tying**: one ``Parameter`` serves as both the embedding table and the
  output projection.

Initialization is strictly random, from a private ``torch.Generator`` seeded
by the caller. It does not read or write the global RNG, and a seed always
gives the same weights. There is no path that loads foreign pretrained
weights. Every linear layer and the embedding get ``N(0, init_std)``. The two
residual-stream output projections (``o_proj``, ``down_proj``) get
``init_std / sqrt(2 * layers)`` (GPT-2 scaling), so the residual variance does
not grow with depth. Norm weights start at 1.
"""

from __future__ import annotations

import math

import torch
from torch import nn
import torch.nn.functional as F

from .config import LMConfig


class RMSNorm(nn.Module):
    def __init__(self, dim: int, eps: float) -> None:
        super().__init__()
        self.eps = eps
        self.weight = nn.Parameter(torch.ones(dim))

    def forward(self, x: torch.Tensor) -> torch.Tensor:
        xf = x.float()
        normed = xf * torch.rsqrt(xf.pow(2).mean(dim=-1, keepdim=True) + self.eps)
        return (normed * self.weight.float()).to(x.dtype)


def rope_tables(head_dim: int, max_positions: int, theta: float) -> tuple[torch.Tensor, torch.Tensor]:
    """cos/sin tables of shape [max_positions, head_dim/2], float64 math -> float32."""
    half = head_dim // 2
    i = torch.arange(half, dtype=torch.float64)
    inv_freq = torch.pow(torch.tensor(float(theta), dtype=torch.float64), -2.0 * i / head_dim)
    angles = torch.arange(max_positions, dtype=torch.float64)[:, None] * inv_freq[None, :]
    return torch.cos(angles).float(), torch.sin(angles).float()


def apply_rope(x: torch.Tensor, cos: torch.Tensor, sin: torch.Tensor) -> torch.Tensor:
    """x: [B, H, T, hd]; cos/sin: [T, hd/2]."""
    half = x.shape[-1] // 2
    lo, hi = x[..., :half], x[..., half:]
    c = cos.to(x.dtype)
    s = sin.to(x.dtype)
    return torch.cat((lo * c - hi * s, lo * s + hi * c), dim=-1)


class Attention(nn.Module):
    def __init__(self, config: LMConfig) -> None:
        super().__init__()
        self.heads = config.heads
        self.kv_heads = config.kv_heads
        self.head_dim = config.head_dim
        self.q_proj = nn.Linear(config.dim, config.heads * config.head_dim, bias=False)
        self.k_proj = nn.Linear(config.dim, config.kv_dim, bias=False)
        self.v_proj = nn.Linear(config.dim, config.kv_dim, bias=False)
        self.o_proj = nn.Linear(config.heads * config.head_dim, config.dim, bias=False)

    def forward(self, x: torch.Tensor, cos: torch.Tensor, sin: torch.Tensor) -> torch.Tensor:
        b, t, _ = x.shape
        q = self.q_proj(x).view(b, t, self.heads, self.head_dim).transpose(1, 2)
        k = self.k_proj(x).view(b, t, self.kv_heads, self.head_dim).transpose(1, 2)
        v = self.v_proj(x).view(b, t, self.kv_heads, self.head_dim).transpose(1, 2)
        q = apply_rope(q, cos, sin)
        k = apply_rope(k, cos, sin)
        group = self.heads // self.kv_heads
        if group > 1:  # query head h reads KV head h // group
            k = k.repeat_interleave(group, dim=1)
            v = v.repeat_interleave(group, dim=1)
        scores = (q @ k.transpose(-2, -1)) * (1.0 / math.sqrt(self.head_dim))
        causal = torch.ones(t, t, dtype=torch.bool, device=x.device).triu(1)
        scores = scores.masked_fill(causal, float("-inf"))
        att = torch.softmax(scores.float(), dim=-1).to(q.dtype) @ v
        return self.o_proj(att.transpose(1, 2).reshape(b, t, self.heads * self.head_dim))


class MLP(nn.Module):
    def __init__(self, config: LMConfig) -> None:
        super().__init__()
        self.gate_proj = nn.Linear(config.dim, config.ffn, bias=False)
        self.up_proj = nn.Linear(config.dim, config.ffn, bias=False)
        self.down_proj = nn.Linear(config.ffn, config.dim, bias=False)

    def forward(self, x: torch.Tensor) -> torch.Tensor:
        return self.down_proj(F.silu(self.gate_proj(x)) * self.up_proj(x))


class Block(nn.Module):
    def __init__(self, config: LMConfig) -> None:
        super().__init__()
        self.input_layernorm = RMSNorm(config.dim, config.norm_eps)
        self.self_attn = Attention(config)
        self.post_attention_layernorm = RMSNorm(config.dim, config.norm_eps)
        self.mlp = MLP(config)

    def forward(self, x: torch.Tensor, cos: torch.Tensor, sin: torch.Tensor) -> torch.Tensor:
        x = x + self.self_attn(self.input_layernorm(x), cos, sin)
        return x + self.mlp(self.post_attention_layernorm(x))


class _Body(nn.Module):
    """Named ``model`` so state-dict keys match the checkpoint names (model.layers.0...)."""

    def __init__(self, config: LMConfig) -> None:
        super().__init__()
        self.embed_tokens = nn.Embedding(config.vocab, config.dim)
        self.layers = nn.ModuleList(Block(config) for _ in range(config.layers))
        self.norm = RMSNorm(config.dim, config.norm_eps)


class BBLM(nn.Module):
    """Decoder-only language model. Construct with :meth:`from_seed`."""

    def __init__(self, config: LMConfig, *, seed: int) -> None:
        super().__init__()
        self.config = config
        # Built on the meta device: PyTorch's default initializers never run, so construction
        # neither wastes time nor draws from the global RNG. Storage is allocated afterwards
        # and filled only by reset_parameters().
        with torch.device("meta"):
            self.model = _Body(config)
            self.lm_head = nn.Linear(config.dim, config.vocab, bias=False)
        self.to_empty(device="cpu")
        if config.tie_embeddings:
            self.lm_head.weight = self.model.embed_tokens.weight
        cos, sin = rope_tables(config.head_dim, config.max_context, config.rope_theta)
        self.register_buffer("rope_cos", cos, persistent=False)
        self.register_buffer("rope_sin", sin, persistent=False)
        self.reset_parameters(seed)

    @classmethod
    def from_seed(cls, config: LMConfig, seed: int) -> "BBLM":
        return cls(config, seed=seed)

    @torch.no_grad()
    def reset_parameters(self, seed: int) -> None:
        if not isinstance(seed, int) or seed < 0:
            raise ValueError("seed must be a non-negative int")
        gen = torch.Generator(device="cpu").manual_seed(seed)
        std = self.config.init_std
        residual_std = std / math.sqrt(2 * self.config.layers)
        # Fixed traversal order: named_parameters() is deterministic and visits a
        # tied parameter once.
        for name, p in self.named_parameters():
            if name.endswith("layernorm.weight") or name == "model.norm.weight":
                p.fill_(1.0)
            elif name.endswith(("o_proj.weight", "down_proj.weight")):
                p.copy_(torch.randn(p.shape, generator=gen, dtype=torch.float32) * residual_std)
            else:
                p.copy_(torch.randn(p.shape, generator=gen, dtype=torch.float32) * std)

    def num_parameters(self) -> int:
        return sum(p.numel() for p in self.parameters())  # tied weights counted once

    def forward(self, tokens: torch.Tensor) -> torch.Tensor:
        """tokens [B, T] int64 -> logits [B, T, vocab] (float32)."""
        if tokens.dim() != 2:
            raise ValueError("tokens must be [batch, time]")
        t = tokens.shape[1]
        if t > self.config.max_context:
            raise ValueError(f"sequence length {t} exceeds max_context {self.config.max_context}")
        cos, sin = self.rope_cos[:t], self.rope_sin[:t]
        x = self.model.embed_tokens(tokens)
        for layer in self.model.layers:
            x = layer(x, cos, sin)
        return self.lm_head(self.model.norm(x)).float()

    def loss(self, tokens: torch.Tensor, targets: torch.Tensor, ignore_index: int = -100) -> torch.Tensor:
        logits = self(tokens)
        return F.cross_entropy(logits.view(-1, logits.shape[-1]), targets.reshape(-1), ignore_index=ignore_index)

    @torch.no_grad()
    def generate(
        self,
        prompt: list[int],
        max_new_tokens: int,
        *,
        temperature: float = 0.0,
        top_k: int | None = None,
        seed: int = 0,
        stop_ids: frozenset[int] = frozenset(),
    ) -> list[int]:
        """Greedy (temperature 0) or sampled decoding; recomputes the full prefix each step."""
        if not prompt:
            raise ValueError("prompt must not be empty")
        gen = torch.Generator(device="cpu").manual_seed(seed)
        ids = list(prompt)
        device = next(self.parameters()).device
        for _ in range(max_new_tokens):
            window = ids[-self.config.max_context :]
            logits = self(torch.tensor([window], device=device))[0, -1]
            if temperature <= 0:
                nxt = int(torch.argmax(logits))
            else:
                logits = logits / temperature
                if top_k is not None:
                    kth = torch.topk(logits, min(top_k, logits.numel())).values[-1]
                    logits = logits.masked_fill(logits < kth, float("-inf"))
                probs = torch.softmax(logits, dim=-1).cpu()
                nxt = int(torch.multinomial(probs, 1, generator=gen))
            ids.append(nxt)
            if nxt in stop_ids:
                break
        return ids[len(prompt) :]
