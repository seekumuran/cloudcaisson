"""``python -m bb_lm.train {prepare,train,export,sample,info}``

    prepare  text files/dirs + tokenizer      -> train.bbds / val.bbds
    train    preset or JSON model config      -> run dir (checkpoints, log, model.safetensors)
    export   training checkpoint              -> bb-runtime safetensors (F32/BF16/F16)
    sample   safetensors + tokenizer + prompt -> generated text
    info     safetensors                      -> config and parameter count
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import sys

import torch


def _cmd_prepare(args: argparse.Namespace) -> int:
    from ..tokenizer import iter_text_files, load
    from .data import prepare_dataset

    tok = load(args.tokenizer)
    docs = list(iter_text_files(args.inputs))
    # Deterministic split by content hash, so adding files never reshuffles existing ones.
    train_docs, val_docs = [], []
    for doc in docs:
        bucket = hashlib.sha256(doc.encode("utf-8")).digest()[0] / 256.0
        (val_docs if bucket < args.val_fraction else train_docs).append(doc)
    os.makedirs(args.out, exist_ok=True)
    result = {}
    for name, part in (("train", train_docs), ("val", val_docs)):
        if part:
            stats = prepare_dataset(part, tok, os.path.join(args.out, f"{name}.bbds"))
            result[name] = {"documents": stats.documents, "tokens": stats.tokens, "sha256": stats.sha256}
    print(json.dumps(result, indent=1))
    return 0


def _model_config(args: argparse.Namespace):
    from ..model import PRESETS, LMConfig

    if args.config:
        with open(args.config, encoding="utf-8") as f:
            config = LMConfig.from_dict(json.load(f))
    else:
        config = PRESETS[args.preset]
    overrides = {k: getattr(args, k) for k in ("vocab", "dim", "layers", "heads", "kv_heads", "ffn", "max_context")
                 if getattr(args, k) is not None}
    if args.untied:
        overrides["tie_embeddings"] = False
    return config.with_(**overrides) if overrides else config


def _cmd_train(args: argparse.Namespace) -> int:
    from .data import TokenDataset
    from .trainer import Trainer, TrainConfig

    train_data = TokenDataset(args.train)
    val_data = TokenDataset(args.val) if args.val else None
    model_config = _model_config(args)
    if args.vocab is None and model_config.vocab != train_data.vocab_size:
        model_config = model_config.with_(vocab=train_data.vocab_size)
    tc_fields = {}
    if args.train_config:
        with open(args.train_config, encoding="utf-8") as f:
            tc_fields.update(json.load(f))
    for key in ("seq_len", "micro_batch", "grad_accum", "max_steps", "lr", "min_lr", "warmup_steps",
                "weight_decay", "grad_clip", "seed", "threads", "log_every", "eval_every", "eval_batches",
                "checkpoint_every", "export_dtype"):
        value = getattr(args, key)
        if value is not None:
            tc_fields[key] = value
    train_config = TrainConfig.from_dict(tc_fields)
    extra = {}
    if args.tokenizer:
        with open(args.tokenizer, "rb") as f:
            extra["bb.tokenizer.sha256"] = hashlib.sha256(f.read()).hexdigest()
    trainer = Trainer(model_config, train_config, train_data, args.out, val_data=val_data, extra_metadata=extra)
    print(f"model: {model_config.parameters():,} parameters; {train_config.tokens_per_step:,} tokens/step",
          file=sys.stderr)

    def progress(step: int, loss: float) -> None:
        if step % train_config.log_every == 0:
            print(f"step {step:>7}/{train_config.max_steps}  loss {loss:.4f}  lr {train_config.lr_at(step - 1):.2e}",
                  file=sys.stderr, flush=True)

    result = trainer.run(resume=not args.no_resume, stop_at=args.stop_at, on_step=progress)
    print(json.dumps(result.__dict__, indent=1))
    return 0


def _cmd_export(args: argparse.Namespace) -> int:
    from ..model import BBLM, LMConfig, export_safetensors

    ckpt = torch.load(args.checkpoint, map_location="cpu", weights_only=True)
    config = LMConfig.from_dict(ckpt["run"]["model_config"])
    model = BBLM.from_seed(config, 0)
    model.load_state_dict(ckpt["model"])
    export_safetensors(model, args.output, dtype=args.dtype,
                       extra_metadata={"bb.train.step": str(ckpt["step"]),
                                       "bb.train.data_sha256": ckpt["run"]["train_data_sha256"]})
    print(args.output)
    return 0


def _cmd_sample(args: argparse.Namespace) -> int:
    from ..model import load_safetensors
    from ..tokenizer import load
    from ..tokenizer import special_tokens as stoks

    model, _ = load_safetensors(args.model)
    model.eval()
    tok = load(args.tokenizer)
    prompt = [tok.special_id(stoks.BOS), *tok.encode(args.prompt, disallowed_special=())]
    out = model.generate(prompt, args.max_new_tokens, temperature=args.temperature, top_k=args.top_k,
                         seed=args.seed, stop_ids=frozenset({tok.special_id(stoks.EOS)}))
    sys.stdout.buffer.write((args.prompt + tok.decode(out, skip_special=True) + "\n").encode("utf-8"))
    return 0


def _cmd_info(args: argparse.Namespace) -> int:
    from .. import safetensors as st
    from ..model import LMConfig

    tensors, meta = st.load(args.model)
    config = LMConfig.from_metadata(meta)
    print(json.dumps({"config": config.to_dict(), "parameters": config.parameters(), "tensors": len(tensors),
                      "metadata": meta}, indent=1))
    return 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(prog="python -m bb_lm.train", description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest="command", required=True)

    p = sub.add_parser("prepare")
    p.add_argument("inputs", nargs="+")
    p.add_argument("-t", "--tokenizer", required=True)
    p.add_argument("-o", "--out", required=True, help="output directory for train.bbds / val.bbds")
    p.add_argument("--val-fraction", type=float, default=0.02)
    p.set_defaults(fn=_cmd_prepare)

    p = sub.add_parser("train")
    p.add_argument("--train", required=True)
    p.add_argument("--val")
    p.add_argument("-o", "--out", required=True)
    p.add_argument("--preset", default="bb-lm-micro")
    p.add_argument("--config", help="model config JSON (overrides --preset)")
    p.add_argument("--train-config", help="train config JSON")
    p.add_argument("--tokenizer", help="recorded (SHA-256) in the exported metadata")
    for key in ("vocab", "dim", "layers", "heads", "kv_heads", "ffn", "max_context"):
        p.add_argument(f"--{key.replace('_', '-')}", dest=key, type=int)
    p.add_argument("--untied", action="store_true")
    for key, typ in (("seq_len", int), ("micro_batch", int), ("grad_accum", int), ("max_steps", int),
                     ("lr", float), ("min_lr", float), ("warmup_steps", int), ("weight_decay", float),
                     ("grad_clip", float), ("seed", int), ("threads", int), ("log_every", int),
                     ("eval_every", int), ("eval_batches", int), ("checkpoint_every", int)):
        p.add_argument(f"--{key.replace('_', '-')}", dest=key, type=typ)
    p.add_argument("--export-dtype", dest="export_dtype", choices=["F32", "BF16", "F16"])
    p.add_argument("--stop-at", type=int, help="checkpoint and stop at this step (resume later)")
    p.add_argument("--no-resume", action="store_true")
    p.set_defaults(fn=_cmd_train)

    p = sub.add_parser("export")
    p.add_argument("checkpoint")
    p.add_argument("output")
    p.add_argument("--dtype", default="F32", choices=["F32", "BF16", "F16"])
    p.set_defaults(fn=_cmd_export)

    p = sub.add_parser("sample")
    p.add_argument("model")
    p.add_argument("-t", "--tokenizer", required=True)
    p.add_argument("--prompt", default="")
    p.add_argument("--max-new-tokens", type=int, default=64)
    p.add_argument("--temperature", type=float, default=0.0)
    p.add_argument("--top-k", type=int)
    p.add_argument("--seed", type=int, default=0)
    p.set_defaults(fn=_cmd_sample)

    p = sub.add_parser("info")
    p.add_argument("model")
    p.set_defaults(fn=_cmd_info)

    args = parser.parse_args(argv)
    return args.fn(args)


if __name__ == "__main__":
    raise SystemExit(main())
