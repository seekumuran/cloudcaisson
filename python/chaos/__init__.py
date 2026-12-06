"""bb chaos: a deterministic network-partition and fault-injection harness.

The simulator is C++ (``bb-chaos``, src/chaos/): it drives the real bb-control Raft and
bb-saga engines through a fault plan on one thread with simulated time, and every fault
(partition, dropped/duplicated/delayed message, EIO, short write, lost fsync, power loss,
crash at a named fail point) is a pure function of the plan. This package is the control
plane around it:

  plan      Plan dataclasses (JSON-identical to the C++ parser), validation, and
            ``generate(seed, profile)`` for split-brain / crash / disk / saga / storm plans;
  runner    runs ``bb-chaos`` and parses the JSON-lines trace;
  checkers  re-checks every invariant from the trace alone (a second implementation);
  explore   seed sweeps, determinism checks, and ddmin shrinking of failing plans;
  rng       SplitMix64, bit-identical to the C++ generator.

Command line: ``python -m chaos --help``.
"""

from .checkers import Violation, check, leadership
from .explore import Determinism, ShrinkResult, SweepReport, Verdict, check_determinism, judge, shrink, sweep, \
    sweep_profile
from .plan import BUGS, FAIL_POINTS, PROFILES, Disk, Network, Plan, PlanError, Sagas, generate
from .rng import Rng, splitmix64
from .runner import RunResult, Runner, find_binary

__all__ = [
    "BUGS", "FAIL_POINTS", "PROFILES", "Determinism", "Disk", "Network", "Plan", "PlanError", "Rng", "RunResult",
    "Runner", "Sagas", "ShrinkResult", "SweepReport", "Verdict", "Violation", "check", "check_determinism",
    "find_binary", "generate", "judge", "leadership", "shrink", "splitmix64", "sweep", "sweep_profile",
]
