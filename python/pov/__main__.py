"""python -m pov {all,run,report}

  all      build (release preset), run every suite, write the results JSON and the report
  run      build and run, write only the results JSON
  report   render the report from an existing results JSON (--check: verify, don't write)

Defaults: --profile full, --build-dir build-release, --results docs/benchmarks/pov-results.json,
--report docs/BENCHMARKS.md. Exit status: 0 when every acceptance criterion passed, 1 when one
failed or a suite did not complete, 2 for usage errors or a stale report under --check.
"""

from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path

from .profiles import PROFILES
from .report import evaluate, render
from .runner import REPO, run_all, write_json


def _paths(args: argparse.Namespace) -> tuple[Path, Path]:
    return (REPO / args.results if not Path(args.results).is_absolute() else Path(args.results),
            REPO / args.report if not Path(args.report).is_absolute() else Path(args.report))


def _status(results: dict) -> int:
    failed = [o for o in evaluate(results) if o.status in ("FAIL", "MISSING")]
    for o in failed:
        print(f"[pov] {o.status}: {o.id} {o.criterion}: {o.measured} (target {o.target})", file=sys.stderr)
    return 1 if failed or results.get("errors") else 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(prog="python -m pov", description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("command", choices=["all", "run", "report"])
    parser.add_argument("--profile", default="full", choices=sorted(PROFILES))
    parser.add_argument("--build-dir", default="build-release")
    parser.add_argument("--results", default="docs/benchmarks/pov-results.json")
    parser.add_argument("--report", default="docs/BENCHMARKS.md")
    parser.add_argument("--skip-build", action="store_true", help="use the binaries already in --build-dir")
    parser.add_argument("--check", action="store_true", help="report: fail if the report is not up to date")
    args = parser.parse_args(argv)
    results_path, report_path = _paths(args)

    if args.command in ("all", "run"):
        build_dir = Path(args.build_dir)
        build_dir = build_dir if build_dir.is_absolute() else REPO / build_dir
        command = "make pov-benchmark" if args.profile == "full" else f"make pov-benchmark POV_PROFILE={args.profile}"
        results = run_all(args.profile, build_dir, skip_build=args.skip_build, command=command)
        write_json(results, results_path)
        print(f"[pov] results: {results_path}")
        if args.command == "run":
            return _status(results)
    else:
        if not results_path.is_file():
            print(f"[pov] no results file at {results_path}; run `make pov-benchmark` first", file=sys.stderr)
            return 2
        results = json.loads(results_path.read_text(encoding="utf-8"))

    text = render(results)
    if args.command == "report" and args.check:
        current = report_path.read_text(encoding="utf-8") if report_path.is_file() else ""
        if current != text:
            print(f"[pov] {report_path} is out of date with {results_path}", file=sys.stderr)
            return 2
        print(f"[pov] {report_path} matches {results_path}")
        return _status(results)
    report_path.parent.mkdir(parents=True, exist_ok=True)
    report_path.write_text(text, encoding="utf-8", newline="\n")
    print(f"[pov] report: {report_path}")
    return _status(results)


if __name__ == "__main__":
    sys.exit(main())
