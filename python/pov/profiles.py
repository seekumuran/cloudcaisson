"""Benchmark profiles: what each suite runs. ``full`` is the executive run; ``quick`` is a
smoke-sized run (CI, sanitizer builds) that exercises every code path in about a minute."""

from __future__ import annotations

from typing import Any

PROFILES: dict[str, dict[str, Any]] = {
    "full": {
        "seed": 45,
        "scaling": {"nodes": [1, 3, 5], "clients": [1, 8, 32], "seconds": 4.0, "payload": 128, "wal": "disk"},
        "failover": {"nodes": 3, "clients": 8, "trials": 10, "seconds": 2.0, "payload": 128, "wal": "disk"},
        "swim": {"trials": 10},
        "chaos": {"profiles": ["partition", "crash", "disk", "saga", "storm", "mixed"], "seeds": 25,
                  "determinism_seeds": 1},
        # ~170M-parameter Llama-shaped checkpoint in BF16 (the bb-runtime reference model).
        "streaming": {"dim": 1024, "layers": 12, "heads": 16, "kv_heads": 4, "ffn": 2816, "vocab": 16000,
                      "context": 512, "prompt": 32, "generate": 32},
    },
    "quick": {
        "seed": 45,
        "scaling": {"nodes": [1, 3], "clients": [4], "seconds": 1.0, "payload": 64, "wal": "memory"},
        "failover": {"nodes": 3, "clients": 2, "trials": 2, "seconds": 1.0, "payload": 64, "wal": "memory"},
        "swim": {"trials": 1},
        "chaos": {"profiles": ["partition", "crash"], "seeds": 2, "determinism_seeds": 1},
        "streaming": {"dim": 256, "layers": 4, "heads": 8, "kv_heads": 4, "ffn": 768, "vocab": 2048,
                      "context": 128, "prompt": 8, "generate": 8},
    },
}


def profile(name: str) -> dict[str, Any]:
    if name not in PROFILES:
        raise ValueError(f"unknown profile {name!r}; expected one of {sorted(PROFILES)}")
    return PROFILES[name]
