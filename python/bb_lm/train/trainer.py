"""Reproducible pretraining loop.

One optimizer step:

    lr = cosine_lr(step)
    for m in range(grad_accum):                  # gradient accumulation
        x, y = train.batch(seed, step, m, micro_batch, seq_len)
        (model.loss(x, y) / grad_accum).backward()
    norm = clip_grad_norm(params, grad_clip)
    AdamW.step()

Reproducibility contract:

* **Same inputs, same weights.** The model is initialized from ``seed``.
  Batches are a pure function of ``(seed, step, micro)``. The model has no
  dropout. ``torch.use_deterministic_algorithms`` is on and the CPU thread
  count is fixed. Two runs with the same inputs and thread count produce
  bit-identical weights.
* **Resume is exact.** A checkpoint stores the model, the optimizer moments
  and the step, which is all the state there is. Training to step ``k``,
  stopping and resuming to ``n`` gives bit-identical weights to an
  uninterrupted run to ``n``.
* **Guarded.** A resume refuses a checkpoint whose model config, train config
  or dataset digest differs from the current run.

Run directory::

    out_dir/run.json             model + train config + dataset digests
    out_dir/log.jsonl            one JSON object per logged step / eval
    out_dir/checkpoints/step_XXXXXXXX.pt   (+ latest.txt naming the newest)
    out_dir/model.safetensors    bb-runtime export after the final step
"""

from __future__ import annotations

from dataclasses import asdict, dataclass, fields
import json
import math
import os
import tempfile
import time
from collections.abc import Callable

import torch

from ..model import BBLM, LMConfig, export_safetensors
from .data import TokenDataset
from .optim import AdamW, clip_grad_norm, cosine_lr, parameter_groups

CKPT_FORMAT = "bb_lm.train_checkpoint"
CKPT_VERSION = 1


@dataclass(frozen=True)
class TrainConfig:
    seq_len: int = 256
    micro_batch: int = 8
    grad_accum: int = 4
    max_steps: int = 1000
    lr: float = 3e-4
    min_lr: float = 3e-5
    warmup_steps: int = 100
    beta1: float = 0.9
    beta2: float = 0.95
    eps: float = 1e-8
    weight_decay: float = 0.1
    grad_clip: float = 1.0
    seed: int = 1337
    threads: int = 4
    log_every: int = 10
    eval_every: int = 100
    eval_batches: int = 8
    checkpoint_every: int = 200
    keep_checkpoints: int = 2
    export_dtype: str = "F32"

    def __post_init__(self) -> None:
        positive = ("seq_len", "micro_batch", "grad_accum", "max_steps", "threads", "log_every",
                    "eval_every", "eval_batches", "checkpoint_every", "keep_checkpoints")
        for name in positive:
            if type(getattr(self, name)) is not int or getattr(self, name) <= 0:
                raise ValueError(f"{name} must be a positive int")
        if self.warmup_steps < 0 or self.warmup_steps > self.max_steps:
            raise ValueError("warmup_steps must be in [0, max_steps]")
        if not (0 <= self.min_lr <= self.lr):
            raise ValueError("need 0 <= min_lr <= lr")
        if self.export_dtype not in ("F32", "BF16", "F16"):
            raise ValueError("export_dtype must be F32, BF16 or F16")

    @property
    def tokens_per_step(self) -> int:
        return self.seq_len * self.micro_batch * self.grad_accum

    def lr_at(self, step: int) -> float:
        return cosine_lr(step, max_lr=self.lr, min_lr=self.min_lr,
                         warmup_steps=self.warmup_steps, total_steps=self.max_steps)

    @classmethod
    def from_dict(cls, d: dict) -> "TrainConfig":
        unknown = set(d) - {f.name for f in fields(cls)}
        if unknown:
            raise ValueError(f"unknown train config keys: {sorted(unknown)}")
        return cls(**d)


@dataclass
class TrainResult:
    step: int
    train_loss: float
    val_loss: float | None
    export_path: str | None
    resumed_from: int | None


class TrainingError(RuntimeError):
    pass


def set_reproducible(threads: int) -> None:
    torch.use_deterministic_algorithms(True)
    torch.set_num_threads(threads)


def _atomic_torch_save(obj, path: str) -> None:
    # PyTorch's zip writer rejects dot-prefixed / extension-less names on Windows.
    fd, tmp = tempfile.mkstemp(prefix="tmp-", suffix=".pt.partial", dir=os.path.dirname(path))
    os.close(fd)
    try:
        torch.save(obj, tmp)
        os.replace(tmp, path)
    except BaseException:
        if os.path.exists(tmp):
            os.unlink(tmp)
        raise


def _atomic_text(path: str, text: str) -> None:
    fd, tmp = tempfile.mkstemp(prefix=".tmp-", dir=os.path.dirname(path))
    with os.fdopen(fd, "w", encoding="utf-8", newline="\n") as f:
        f.write(text)
    os.replace(tmp, path)


@torch.no_grad()
def evaluate(model: BBLM, data: TokenDataset, seq_len: int, batch: int, max_batches: int) -> float:
    was_training = model.training
    model.eval()
    total, n = 0.0, 0
    for x, y in data.sequential_batches(batch, seq_len, max_batches):
        total += model.loss(x, y).item()
        n += 1
    model.train(was_training)
    if n == 0:
        raise ValueError("validation set too small for one batch")
    return total / n


class Trainer:
    def __init__(
        self,
        model_config: LMConfig,
        train_config: TrainConfig,
        train_data: TokenDataset,
        out_dir: str | os.PathLike,
        *,
        val_data: TokenDataset | None = None,
        extra_metadata: dict[str, str] | None = None,
    ) -> None:
        if train_data.vocab_size > model_config.vocab:
            raise ValueError(f"dataset vocabulary {train_data.vocab_size} exceeds model vocab {model_config.vocab}")
        if train_config.seq_len > model_config.max_context:
            raise ValueError("seq_len exceeds the model's max_context")
        self.mc = model_config
        self.tc = train_config
        self.train_data = train_data
        self.val_data = val_data
        self.out_dir = os.fspath(out_dir)
        self.ckpt_dir = os.path.join(self.out_dir, "checkpoints")
        self.extra_metadata = dict(extra_metadata or {})
        os.makedirs(self.ckpt_dir, exist_ok=True)
        set_reproducible(train_config.threads)

        self.run_info = {
            "model_config": model_config.to_dict(),
            "train_config": asdict(train_config),
            "train_data_sha256": train_data.sha256,
            "val_data_sha256": val_data.sha256 if val_data is not None else None,
            "parameters": model_config.parameters(),
        }
        self.model = BBLM.from_seed(model_config, train_config.seed)
        self.model.train()
        self.optimizer = AdamW(
            parameter_groups(self.model, train_config.weight_decay),
            lr=train_config.lr,
            betas=(train_config.beta1, train_config.beta2),
            eps=train_config.eps,
        )
        self.step = 0
        self.resumed_from: int | None = None

    # ------------------------------------------------------------------ checkpoints

    def _ckpt_path(self, step: int) -> str:
        return os.path.join(self.ckpt_dir, f"step_{step:08d}.pt")

    def latest_checkpoint(self) -> str | None:
        pointer = os.path.join(self.ckpt_dir, "latest.txt")
        if not os.path.exists(pointer):
            return None
        with open(pointer, encoding="utf-8") as f:
            name = f.read().strip()
        path = os.path.join(self.ckpt_dir, name)
        return path if os.path.exists(path) else None

    def save_checkpoint(self) -> str:
        path = self._ckpt_path(self.step)
        _atomic_torch_save(
            {
                "format": CKPT_FORMAT,
                "version": CKPT_VERSION,
                "step": self.step,
                "run": self.run_info,
                "model": self.model.state_dict(),
                "optimizer": self.optimizer.state_dict(),
            },
            path,
        )
        _atomic_text(os.path.join(self.ckpt_dir, "latest.txt"), os.path.basename(path) + "\n")
        kept = sorted(n for n in os.listdir(self.ckpt_dir) if n.startswith("step_") and n.endswith(".pt"))
        for old in kept[: -self.tc.keep_checkpoints]:
            os.unlink(os.path.join(self.ckpt_dir, old))
        return path

    def load_checkpoint(self, path: str) -> None:
        ckpt = torch.load(path, map_location="cpu", weights_only=True)
        if ckpt.get("format") != CKPT_FORMAT or ckpt.get("version") != CKPT_VERSION:
            raise TrainingError(f"{path} is not a bb_lm training checkpoint")
        saved = ckpt["run"]
        for key in ("model_config", "train_config", "train_data_sha256", "val_data_sha256"):
            if saved[key] != self.run_info[key]:
                raise TrainingError(f"cannot resume: {key} differs from the checkpoint")
        self.model.load_state_dict(ckpt["model"])
        self.optimizer.load_state_dict(ckpt["optimizer"])
        self.step = int(ckpt["step"])
        self.resumed_from = self.step

    # ------------------------------------------------------------------ loop

    def _log(self, record: dict) -> None:
        with open(os.path.join(self.out_dir, "log.jsonl"), "a", encoding="utf-8", newline="\n") as f:
            f.write(json.dumps(record, sort_keys=True) + "\n")

    def train_step(self) -> tuple[float, float, float]:
        tc = self.tc
        lr = tc.lr_at(self.step)
        for group in self.optimizer.param_groups:
            group["lr"] = lr
        self.optimizer.zero_grad(set_to_none=True)
        total = 0.0
        for micro in range(tc.grad_accum):
            x, y = self.train_data.batch(tc.seed, self.step, micro, tc.micro_batch, tc.seq_len)
            loss = self.model.loss(x, y)
            if not torch.isfinite(loss):
                raise TrainingError(f"non-finite loss at step {self.step} micro-batch {micro}")
            (loss / tc.grad_accum).backward()
            total += loss.item()
        norm = clip_grad_norm(self.model.parameters(), tc.grad_clip)
        if not math.isfinite(norm):
            raise TrainingError(f"non-finite gradient norm at step {self.step}")
        self.optimizer.step()
        self.step += 1
        return total / tc.grad_accum, norm, lr

    def run(
        self,
        *,
        resume: bool = True,
        stop_at: int | None = None,
        on_step: Callable[[int, float], None] | None = None,
    ) -> TrainResult:
        """Train to ``max_steps`` (or stop early at ``stop_at``, checkpointing there)."""
        tc = self.tc
        run_json = os.path.join(self.out_dir, "run.json")
        if resume and (latest := self.latest_checkpoint()) is not None:
            self.load_checkpoint(latest)
            self._log({"event": "resume", "step": self.step})
        elif self.latest_checkpoint() is not None:
            raise TrainingError(f"{self.out_dir} already holds checkpoints; pass resume=True or use a new directory")
        _atomic_text(run_json, json.dumps(self.run_info, indent=1, sort_keys=True) + "\n")

        end = tc.max_steps if stop_at is None else min(stop_at, tc.max_steps)
        loss = float("nan")
        val_loss = None
        window_t0, window_tokens = time.perf_counter(), 0
        while self.step < end:
            loss, norm, lr = self.train_step()
            window_tokens += tc.tokens_per_step
            if on_step is not None:
                on_step(self.step, loss)
            if self.step % tc.log_every == 0 or self.step == end:
                elapsed = time.perf_counter() - window_t0
                self._log({"step": self.step, "loss": loss, "grad_norm": norm, "lr": lr,
                           "tokens_per_s": window_tokens / elapsed if elapsed > 0 else None})
                window_t0, window_tokens = time.perf_counter(), 0
            if self.val_data is not None and (self.step % tc.eval_every == 0 or self.step == tc.max_steps):
                val_loss = evaluate(self.model, self.val_data, tc.seq_len, tc.micro_batch, tc.eval_batches)
                self._log({"step": self.step, "val_loss": val_loss})
            if self.step % tc.checkpoint_every == 0 or self.step == end:
                self.save_checkpoint()

        export_path = None
        if self.step >= tc.max_steps:
            export_path = os.path.join(self.out_dir, "model.safetensors")
            meta = {
                **self.extra_metadata,
                "bb.train.step": str(self.step),
                "bb.train.seed": str(tc.seed),
                "bb.train.tokens": str(self.step * tc.tokens_per_step),
                "bb.train.data_sha256": self.train_data.sha256,
            }
            export_safetensors(self.model, export_path, dtype=tc.export_dtype, extra_metadata=meta)
        return TrainResult(self.step, loss, val_loss, export_path, self.resumed_from)
