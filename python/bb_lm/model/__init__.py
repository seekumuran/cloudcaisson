"""bb_lm.model — decoder-only Transformer (PyTorch) and bb-runtime checkpoint export."""

from .config import PRESETS, LMConfig, swiglu_hidden
from .export import checkpoint_tensors, export_safetensors, load_safetensors
from .transformer import BBLM, RMSNorm, apply_rope, rope_tables

__all__ = [
    "BBLM", "LMConfig", "PRESETS", "RMSNorm", "apply_rope", "checkpoint_tensors",
    "export_safetensors", "load_safetensors", "rope_tables", "swiglu_hidden",
]
