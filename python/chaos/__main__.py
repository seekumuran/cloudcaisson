"""python -m chaos: generate, run, sweep and shrink fault plans.

  python -m chaos gen   --seed 7 --profile partition [--bug forget_vote] > plan.json
  python -m chaos run   plan.json [--trace out.jsonl]
  python -m chaos sweep --profile storm --seeds 1-50 [--bug send_before_persist] [--stop]
  python -m chaos shrink plan.json [--code election_safety] > minimal.json
  python -m chaos points
"""

from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path

from . import checkers
from .explore import check_determinism, judge, shrink, sweep_profile
from .plan import BUGS, PROFILES, Plan, generate
from .runner import Runner


def _seeds(text: str) -> list[int]:
    out: list[int] = []
    for part in text.split(","):
        if "-" in part:
            lo, hi = part.split("-", 1)
            out.extend(range(int(lo), int(hi) + 1))
        else:
            out.append(int(part))
    return out


def _load(path: str) -> Plan:
    return Plan.from_json(sys.stdin.read() if path == "-" else Path(path).read_text(encoding="utf-8"))


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(prog="python -m chaos", description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--binary", help="bb-chaos executable (default: $BB_CHAOS or the build tree)")
    sub = ap.add_subparsers(dest="cmd", required=True)

    g = sub.add_parser("gen", help="generate a plan from a seed and profile")
    g.add_argument("--seed", type=int, required=True)
    g.add_argument("--profile", choices=PROFILES, default="mixed")
    g.add_argument("--nodes", type=int, default=5)
    g.add_argument("--ticks", type=int, default=2000)
    g.add_argument("--sagas", type=int, default=20)
    g.add_argument("--bug", action="append", choices=BUGS, default=[])

    r = sub.add_parser("run", help="run a plan and check it")
    r.add_argument("plan")
    r.add_argument("--trace", help="write the JSON-lines trace here")
    r.add_argument("--determinism", action="store_true", help="also run it twice and compare traces")

    s = sub.add_parser("sweep", help="run a profile over many seeds")
    s.add_argument("--profile", choices=PROFILES, default="mixed")
    s.add_argument("--seeds", default="1-20")
    s.add_argument("--bug", action="append", choices=BUGS, default=[])
    s.add_argument("--stop", action="store_true", help="stop at the first failing seed")

    k = sub.add_parser("shrink", help="minimise a failing plan")
    k.add_argument("plan")
    k.add_argument("--code", action="append", default=[], help="keep failing with this violation code")
    k.add_argument("--max-runs", type=int, default=200)

    sub.add_parser("points", help="list the fail points a plan may arm")

    args = ap.parse_args(argv)
    if args.cmd == "gen":
        print(generate(args.seed, args.profile, nodes=args.nodes, ticks=args.ticks, sagas=args.sagas,
                       bugs=args.bug).to_json(indent=1))
        return 0
    runner = Runner(binary=Path(args.binary)) if args.binary else Runner()
    if args.cmd == "points":
        print("\n".join(runner.points()))
        return 0
    if args.cmd == "run":
        plan = _load(args.plan)
        verdict = judge(runner, plan)
        if args.trace:
            Path(args.trace).write_text("\n".join(verdict.result.lines) + "\n", encoding="utf-8")
        stats = verdict.result.stats
        print(f"digest {verdict.result.digest}")
        print(f"elections: {checkers.leadership(verdict.result.events)}")
        print("stats: " + json.dumps(stats))
        print(f"C++ verdict: {'ok' if verdict.result.ok else sorted(verdict.cpp_codes)}")
        print(f"Python verdict: {'ok' if not verdict.python else [str(v) for v in verdict.python[:10]]}")
        if args.determinism:
            d = check_determinism(runner, plan)
            print(f"deterministic: {d.identical} {d.digests}")
            if not d.identical:
                return 3
        return 1 if verdict.failed else 0
    if args.cmd == "sweep":
        failed = 0
        for seed in _seeds(args.seeds):
            report = sweep_profile(runner, args.profile, [seed], bugs=args.bug)
            v = report.verdicts[seed]
            st = v.result.stats
            tag = "FAIL" if v.failed else "ok  "
            print(f"{tag} seed={seed:<5} cpp={sorted(v.cpp_codes)} py={sorted(v.python_codes)} "
                  f"leaders={st['leaders_elected']} split_brain_ticks={st['split_brain_ticks']} "
                  f"crashes={st['node_crashes']}+{st['worker_crashes']} sagas={st['sagas_completed']}c/"
                  f"{st['sagas_compensated']}x{'' if v.agree else '  DISAGREE'}", flush=True)
            failed += v.failed
            if args.stop and v.failed:
                break
        return 1 if failed else 0
    if args.cmd == "shrink":
        plan = _load(args.plan)
        res = shrink(runner, plan, codes=set(args.code) or None, max_runs=args.max_runs)
        print(f"shrunk in {res.runs} runs to {len(res.plan.faults)} faults, {res.plan.sagas.count} sagas, "
              f"{res.plan.ticks} ticks; fails with {sorted(res.codes)}", file=sys.stderr)
        print(res.plan.to_json(indent=1))
        return 0
    return 2


if __name__ == "__main__":
    sys.exit(main())
