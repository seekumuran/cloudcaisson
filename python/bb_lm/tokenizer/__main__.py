"""Command line: ``python -m bb_lm.tokenizer {train,encode,decode,inspect,convert}``."""

from __future__ import annotations

import argparse
import json
import sys
import time

from .serialization import load, save
from .trainer import DEFAULT_VOCAB_SIZE, TrainerConfig, TrainingStats, iter_text_files, train


def _cmd_train(args: argparse.Namespace) -> int:
    config = TrainerConfig(
        vocab_size=args.vocab_size,
        min_frequency=args.min_frequency,
        normalization=args.normalization,
    )
    stats = TrainingStats()
    last = [0.0]

    def progress(done: int, target: int) -> None:
        now = time.perf_counter()
        if now - last[0] >= 1.0 or done == target:
            last[0] = now
            print(f"\rmerges {done}/{target}", end="", file=sys.stderr, flush=True)

    tok = train(iter_text_files(args.inputs), config, workers=args.workers, progress=progress, stats=stats)
    print(file=sys.stderr)
    save(tok, args.output)
    for extra in args.also_save:
        save(tok, extra)
    summary = {
        "output": args.output,
        "vocab_size": tok.vocab_size,
        "target_vocab_size": config.vocab_size,
        "merges": stats.merges,
        "stopped_early": stats.stopped_early,
        "documents": stats.documents,
        "chunks": stats.chunks,
        "distinct_chunks": stats.distinct_chunks,
        "count_seconds": round(stats.count_seconds, 3),
        "merge_seconds": round(stats.merge_seconds, 3),
    }
    print(json.dumps(summary, indent=1))
    return 0


def _read_text(args: argparse.Namespace) -> str:
    if args.text is not None:
        return args.text
    return sys.stdin.buffer.read().decode("utf-8")


def _cmd_encode(args: argparse.Namespace) -> int:
    tok = load(args.tokenizer)
    if args.allow_special:
        ids = tok.encode(_read_text(args), allowed_special="all")
    else:
        ids = tok.encode(_read_text(args), disallowed_special=())
    print(" ".join(map(str, ids)))
    return 0


def _cmd_decode(args: argparse.Namespace) -> int:
    tok = load(args.tokenizer)
    ids = [int(x) for x in (args.ids or sys.stdin.read().split())]
    sys.stdout.buffer.write(tok.decode(ids, skip_special=args.skip_special).encode("utf-8"))
    sys.stdout.buffer.write(b"\n")
    return 0


def _cmd_inspect(args: argparse.Namespace) -> int:
    tok = load(args.tokenizer)
    longest = sorted(range(tok.byte_base + 256, tok.vocab_size), key=lambda i: -len(tok.token_bytes(i)))
    print(json.dumps({
        "vocab_size": tok.vocab_size,
        "special_tokens": len(tok.special_tokens),
        "merges": len(tok.merges),
        "normalization": tok.normalization.name,
        "pretokenizer": tok.pretokenizer_id,
        "longest_tokens": [tok.decode([i]) for i in longest[: args.top]],
        "last_merges": [tok.decode([i]) for i in range(max(tok.byte_base + 256, tok.vocab_size - args.top), tok.vocab_size)],
    }, ensure_ascii=False, indent=1))
    return 0


def _cmd_convert(args: argparse.Namespace) -> int:
    save(load(args.input), args.output)
    return 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(prog="python -m bb_lm.tokenizer", description=__doc__)
    sub = parser.add_subparsers(dest="command", required=True)

    p = sub.add_parser("train", help="train a tokenizer on text files / directories")
    p.add_argument("inputs", nargs="+")
    p.add_argument("-o", "--output", required=True, help=".bbtok (binary) or .json")
    p.add_argument("--also-save", action="append", default=[], metavar="PATH")
    p.add_argument("--vocab-size", type=int, default=DEFAULT_VOCAB_SIZE)
    p.add_argument("--min-frequency", type=int, default=2)
    p.add_argument("--normalization", default="NFC", choices=["NONE", "NFC", "NFKC"])
    p.add_argument("--workers", type=int, default=1)
    p.set_defaults(fn=_cmd_train)

    p = sub.add_parser("encode", help="encode --text or stdin to ids")
    p.add_argument("-t", "--tokenizer", required=True)
    p.add_argument("--text")
    p.add_argument("--allow-special", action="store_true", help="emit special ids for <|...|> spellings")
    p.set_defaults(fn=_cmd_encode)

    p = sub.add_parser("decode", help="decode ids (args or stdin) to text")
    p.add_argument("-t", "--tokenizer", required=True)
    p.add_argument("ids", nargs="*")
    p.add_argument("--skip-special", action="store_true")
    p.set_defaults(fn=_cmd_decode)

    p = sub.add_parser("inspect", help="print vocabulary statistics")
    p.add_argument("-t", "--tokenizer", required=True)
    p.add_argument("--top", type=int, default=10)
    p.set_defaults(fn=_cmd_inspect)

    p = sub.add_parser("convert", help="convert between .bbtok and .json")
    p.add_argument("input")
    p.add_argument("output")
    p.set_defaults(fn=_cmd_convert)

    args = parser.parse_args(argv)
    return args.fn(args)


if __name__ == "__main__":
    raise SystemExit(main())
