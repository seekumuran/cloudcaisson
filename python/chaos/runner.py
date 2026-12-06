"""Runs plans through the C++ simulator (``bb-chaos``) and parses its trace."""

from __future__ import annotations

import json
import os
import subprocess
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

from .plan import Plan

_REPO = Path(__file__).resolve().parents[2]
_CANDIDATES = (
    "build/src/chaos/bb-chaos.exe",
    "build/src/chaos/bb-chaos",
    "build-release/src/chaos/bb-chaos.exe",
    "build-release/src/chaos/bb-chaos",
)


def find_binary() -> Path:
    """$BB_CHAOS, else the first bb-chaos built under the repository's build directories."""
    env = os.environ.get("BB_CHAOS")
    if env:
        path = Path(env)
        if not path.is_file():
            raise FileNotFoundError(f"BB_CHAOS={env} does not exist")
        return path.resolve()
    for rel in _CANDIDATES:
        path = _REPO / rel
        if path.is_file():
            return path
    raise FileNotFoundError("bb-chaos not found: build it (cmake --build build --target blackbox_chaos_cli) "
                            "or set BB_CHAOS")


@dataclass
class RunResult:
    plan: Plan
    exit_code: int
    lines: list[str]
    events: list[dict[str, Any]]
    summary: dict[str, Any]
    stderr: str = ""

    @property
    def ok(self) -> bool:
        return bool(self.summary.get("ok"))

    @property
    def digest(self) -> str:
        return self.summary["digest"]

    @property
    def stats(self) -> dict[str, Any]:
        return self.summary["stats"]

    @property
    def violation_codes(self) -> set[str]:
        return {v["code"] for v in self.summary.get("violations", [])}

    def of(self, *kinds: str) -> list[dict[str, Any]]:
        return [e for e in self.events if e.get("ev") in kinds]


@dataclass
class Runner:
    binary: Path = field(default_factory=find_binary)
    timeout: float = 600.0

    def _call(self, args: list[str], stdin: str | None = None) -> subprocess.CompletedProcess:
        return subprocess.run([str(self.binary), *args], input=stdin, capture_output=True, text=True,
                              encoding="utf-8", timeout=self.timeout)

    def run(self, plan: Plan) -> RunResult:
        plan.validate()
        proc = self._call(["run", "-"], plan.to_json())
        if proc.returncode not in (0, 1):
            raise RuntimeError(f"bb-chaos failed ({proc.returncode}): {proc.stderr.strip()}")
        lines = proc.stdout.splitlines()
        events = [json.loads(line) for line in lines]
        if not events or events[-1].get("ev") != "summary":
            raise RuntimeError("bb-chaos trace has no summary line")
        return RunResult(plan, proc.returncode, lines, events, events[-1], proc.stderr)

    def validate(self, plan_json: str) -> tuple[bool, str]:
        proc = self._call(["validate", "-"], plan_json)
        return proc.returncode == 0, (proc.stdout + proc.stderr).strip()

    def points(self) -> list[str]:
        proc = self._call(["points"])
        proc.check_returncode()
        return proc.stdout.split()

    def rng(self, seed: int, count: int) -> list[int]:
        proc = self._call(["rng", str(seed), str(count)])
        proc.check_returncode()
        return [int(x) for x in proc.stdout.split()]
