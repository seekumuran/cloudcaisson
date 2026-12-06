"""Model hyper-parameters, shared with the C++ runtime through ``bb.*`` safetensors metadata.

The validation rules and the parameter-count formula mirror ``ModelConfig`` in
``include/blackbox/runtime/transformer.hpp``, so anything this module accepts the
runtime accepts too.
"""

from __future__ import annotations

from dataclasses import asdict, dataclass, fields, replace
import math


@dataclass(frozen=True)
class LMConfig:
    vocab: int = 32_000
    dim: int = 512
    layers: int = 8
    heads: int = 8
    kv_heads: int = 2
    ffn: int = 1408
    max_context: int = 1024
    rope_theta: float = 10_000.0
    norm_eps: float = 1e-5
    tie_embeddings: bool = True
    init_std: float = 0.02  # N(0, init_std); residual output projections are scaled down further

    def __post_init__(self) -> None:
        self.validate()

    # ------------------------------------------------------------------ derived

    @property
    def head_dim(self) -> int:
        return self.dim // self.heads

    @property
    def kv_dim(self) -> int:
        return self.kv_heads * self.head_dim

    @property
    def group(self) -> int:
        """Query heads per KV head."""
        return self.heads // self.kv_heads

    def validate(self) -> None:
        for name in ("vocab", "dim", "layers", "heads", "kv_heads", "ffn", "max_context"):
            value = getattr(self, name)
            if type(value) is not int or value <= 0 or value > 0xFFFF_FFFF:
                raise ValueError(f"{name} must be a positive 32-bit integer, got {value!r}")
        if self.dim % self.heads != 0 or self.head_dim % 2 != 0:
            raise ValueError("dim must split into heads of even size")
        if self.heads % self.kv_heads != 0:
            raise ValueError("heads must be a multiple of kv_heads (GQA groups)")
        for name in ("rope_theta", "norm_eps", "init_std"):
            value = getattr(self, name)
            if not (isinstance(value, (int, float)) and math.isfinite(value) and value > 0):
                raise ValueError(f"{name} must be a positive finite number, got {value!r}")
        if not isinstance(self.tie_embeddings, bool):
            raise ValueError("tie_embeddings must be a bool")

    def parameters(self) -> int:
        """Same formula as the C++ ModelConfig::parameters()."""
        d = self.dim
        per_layer = 2 * d + d * d + 2 * d * self.kv_dim + d * d + 3 * d * self.ffn
        embeddings = (1 if self.tie_embeddings else 2) * self.vocab * d
        return per_layer * self.layers + embeddings + d

    # ------------------------------------------------------------------ metadata

    def to_metadata(self) -> dict[str, str]:
        """The ``bb.*`` keys the C++ runtime reads (floats in %.9g, as the runtime writes them)."""
        return {
            "bb.vocab": str(self.vocab),
            "bb.dim": str(self.dim),
            "bb.layers": str(self.layers),
            "bb.heads": str(self.heads),
            "bb.kv_heads": str(self.kv_heads),
            "bb.ffn": str(self.ffn),
            "bb.max_context": str(self.max_context),
            "bb.rope_theta": f"{self.rope_theta:.9g}",
            "bb.norm_eps": f"{self.norm_eps:.9g}",
            "bb.tie_embeddings": "true" if self.tie_embeddings else "false",
            "bb.arch": "llama",
        }

    @classmethod
    def from_metadata(cls, meta: dict[str, str]) -> "LMConfig":
        def integer(key: str) -> int:
            raw = meta[key]
            if not raw.isdigit():
                raise ValueError(f"bad metadata value for {key!r}: {raw!r}")
            return int(raw)

        tie = meta.get("bb.tie_embeddings", "false")
        if tie not in ("true", "false"):
            raise ValueError(f"bad metadata value for 'bb.tie_embeddings': {tie!r}")
        try:
            return cls(
                vocab=integer("bb.vocab"),
                dim=integer("bb.dim"),
                layers=integer("bb.layers"),
                heads=integer("bb.heads"),
                kv_heads=integer("bb.kv_heads"),
                ffn=integer("bb.ffn"),
                max_context=integer("bb.max_context"),
                rope_theta=float(meta["bb.rope_theta"]),
                norm_eps=float(meta["bb.norm_eps"]),
                tie_embeddings=tie == "true",
            )
        except KeyError as exc:
            raise ValueError(f"checkpoint metadata lacks {exc.args[0]!r}") from None

    # ------------------------------------------------------------------ JSON

    def to_dict(self) -> dict:
        return asdict(self)

    @classmethod
    def from_dict(cls, d: dict) -> "LMConfig":
        known = {f.name for f in fields(cls)}
        unknown = set(d) - known
        if unknown:
            raise ValueError(f"unknown config keys: {sorted(unknown)}")
        return cls(**d)

    def with_(self, **changes) -> "LMConfig":
        return replace(self, **changes)


def swiglu_hidden(dim: int, multiple_of: int = 64) -> int:
    """Llama's FFN width rule: 2/3 * 4 * dim, rounded up to ``multiple_of``."""
    hidden = int(2 * 4 * dim / 3)
    return multiple_of * ((hidden + multiple_of - 1) // multiple_of)


PRESETS: dict[str, LMConfig] = {
    # 11.1M params at the default 32k vocabulary (embeddings are 8.2M of it); CPU-trainable.
    "bb-lm-micro": LMConfig(dim=256, layers=4, heads=4, kv_heads=2, ffn=swiglu_hidden(256), max_context=512),
    # 38.9M params.
    "bb-lm-small": LMConfig(dim=512, layers=8, heads=8, kv_heads=2, ffn=swiglu_hidden(512), max_context=1024),
    # 125.3M params.
    "bb-lm-base": LMConfig(dim=768, layers=16, heads=12, kv_heads=4, ffn=swiglu_hidden(768), max_context=2048),
}
