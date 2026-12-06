"""bb_lm.train — reproducible pretraining pipeline for bb_lm.model."""

from .data import DatasetFormatError, PrepareStats, TokenDataset, prepare_dataset, write_dataset
from .optim import AdamW, clip_grad_norm, cosine_lr, parameter_groups
from .trainer import Trainer, TrainConfig, TrainingError, TrainResult, evaluate, set_reproducible

__all__ = [
    "AdamW", "DatasetFormatError", "PrepareStats", "TokenDataset", "TrainConfig", "TrainResult",
    "Trainer", "TrainingError", "clip_grad_norm", "cosine_lr", "evaluate", "parameter_groups",
    "prepare_dataset", "set_reproducible", "write_dataset",
]
