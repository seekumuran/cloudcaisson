"""Seed sweeps, determinism checks and failing-plan shrinking."""

from __future__ import annotations

from dataclasses import dataclass, field
from typing import Callable, Iterable

from . import checkers
from .plan import Plan, generate
from .runner import Runner, RunResult


@dataclass
class Verdict:
    """One run, judged by both the C++ simulator and the Python checkers."""

    result: RunResult
    python: list[checkers.Violation]

    @property
    def cpp_codes(self) -> set[str]:
        return self.result.violation_codes

    @property
    def python_codes(self) -> set[str]:
        return {v.code for v in self.python}

    @property
    def failed(self) -> bool:
        return not self.result.ok or bool(self.python)

    @property
    def agree(self) -> bool:
        """Both sides reach the same verdict (pass/fail)."""
        return self.result.ok == (not self.python)


def judge(runner: Runner, plan: Plan) -> Verdict:
    result = runner.run(plan)
    return Verdict(result, checkers.check(result.events))


@dataclass
class SweepReport:
    verdicts: dict[int, Verdict] = field(default_factory=dict)

    @property
    def failing_seeds(self) -> list[int]:
        return [s for s, v in self.verdicts.items() if v.failed]

    @property
    def disagreements(self) -> list[int]:
        return [s for s, v in self.verdicts.items() if not v.agree]

    def codes(self) -> set[str]:
        out: set[str] = set()
        for v in self.verdicts.values():
            out |= v.cpp_codes | v.python_codes
        return out


def sweep(runner: Runner, seeds: Iterable[int], make_plan: Callable[[int], Plan], *,
          stop_on_failure: bool = False) -> SweepReport:
    report = SweepReport()
    for seed in seeds:
        verdict = judge(runner, make_plan(seed))
        report.verdicts[seed] = verdict
        if stop_on_failure and verdict.failed:
            break
    return report


def sweep_profile(runner: Runner, profile: str, seeds: Iterable[int], *, bugs: list[str] | None = None,
                  stop_on_failure: bool = False, **kwargs) -> SweepReport:
    return sweep(runner, seeds, lambda s: generate(s, profile, bugs=bugs, **kwargs), stop_on_failure=stop_on_failure)


@dataclass
class Determinism:
    identical: bool
    digests: list[str]
    first_difference: int | None  # line number of the first differing trace line


def check_determinism(runner: Runner, plan: Plan, runs: int = 2) -> Determinism:
    results = [runner.run(plan) for _ in range(runs)]
    base = results[0].lines
    first = None
    for r in results[1:]:
        for i, (a, b) in enumerate(zip(base, r.lines)):
            if a != b:
                first = i if first is None else min(first, i)
                break
        else:
            if len(base) != len(r.lines):
                first = min(len(base), len(r.lines)) if first is None else first
    digests = [r.digest for r in results]
    return Determinism(first is None and len(set(digests)) == 1, digests, first)


# --- shrinking -----------------------------------------------------------------------------

@dataclass
class ShrinkResult:
    plan: Plan
    runs: int
    codes: set[str]


def shrink(runner: Runner, plan: Plan, *, codes: set[str] | None = None, max_runs: int = 200) -> ShrinkResult:
    """Minimises a failing plan while it keeps failing with one of `codes` (default: the codes
    it fails with now): ddmin over the fault list, then fewer sagas, a shorter run, and each
    background fault rate switched off. Deterministic, so the result reproduces exactly."""
    runs = 0

    def fails(candidate: Plan) -> bool:
        nonlocal runs
        if runs >= max_runs:
            return False
        runs += 1
        v = judge(runner, candidate)
        return bool((v.cpp_codes | v.python_codes) & target)

    first = judge(runner, plan)
    runs += 1
    target = set(codes) if codes else (first.cpp_codes | first.python_codes)
    if not (first.cpp_codes | first.python_codes) & target:
        raise ValueError("the plan does not fail with the requested codes")

    best = plan.copy()

    def with_faults(faults: list[dict]) -> Plan:
        p = best.copy()
        p.faults = faults
        return p

    # ddmin over faults (Zeller & Hildebrandt): try removing chunks, refining granularity.
    faults = list(best.faults)
    if faults and fails(with_faults([])):
        faults = []
    n = 2
    while len(faults) >= 1 and runs < max_runs:
        chunk = max(1, len(faults) // n)
        reduced = False
        for i in range(0, len(faults), chunk):
            complement = faults[:i] + faults[i + chunk:]
            if complement != faults and fails(with_faults(complement)):
                faults = complement
                n = max(n - 1, 2)
                reduced = True
                break
        if not reduced:
            if chunk == 1:
                break
            n = min(len(faults), n * 2)
    best = with_faults(faults)

    # Fewer sagas (binary search down), then a shorter fault phase.
    lo, hi = 0, best.sagas.count
    while lo < hi and runs < max_runs:
        mid = (lo + hi) // 2
        p = best.copy()
        p.sagas.count = mid
        if fails(p):
            hi = mid
        else:
            lo = mid + 1
    if hi != best.sagas.count:
        best.sagas.count = hi
    last_fault = max((f["at"] for f in best.faults), default=0)
    for ticks in sorted({max(last_fault + 50, best.ticks // 4), max(last_fault + 50, best.ticks // 2)}):
        if ticks < best.ticks and runs < max_runs:
            p = best.copy()
            p.ticks = ticks
            if fails(p):
                best = p
                break
    # Background noise off, one knob at a time.
    for section, name in (("network", "drop_ppm"), ("network", "duplicate_ppm"), ("disk", "write_error_ppm"),
                          ("disk", "sync_error_ppm")):
        if getattr(getattr(best, section), name) and runs < max_runs:
            p = best.copy()
            setattr(getattr(p, section), name, 0)
            if fails(p):
                best = p
    final = judge(runner, best)
    runs += 1
    return ShrinkResult(best, runs, final.cpp_codes | final.python_codes)
