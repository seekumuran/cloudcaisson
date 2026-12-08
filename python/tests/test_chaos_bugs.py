"""The harness must catch real bugs. Each plan below breaks the host in one way (a lying
disk, a forgotten vote, acknowledging before persisting, a non-idempotent state machine);
the C++ simulator and the Python checkers must each flag it, the very same plan must pass
without the bug, and the shrinker must reduce a failing plan to a minimal reproducer."""

from __future__ import annotations

import unittest

from chaos import Plan, Runner, generate, judge, shrink
from chaos.runner import RunResult


def setUpModule():
    global RUNNER
    RUNNER = Runner()


# (bug, profile, nodes, seed, codes at least one of which must be reported). Seeds were found
# by `python -m chaos sweep --profile storm --bug <bug>` (each also passes without the bug);
# runs are deterministic, so they stay found on every platform and build type. Re-found after
# Raft gained Pre-Vote: calmer elections changed which schedules expose each host bug.
CASES = [
    ("lying_fsync", "crash", 3, 2, {"state_machine_safety", "leader_completeness", "durability", "convergence"}),
    ("forget_vote", "storm", 3, 24, {"election_safety"}),
    ("send_before_persist", "storm", 3, 78, {"election_safety", "state_machine_safety", "durability",
                                             "leader_completeness", "convergence"}),
    ("send_before_persist", "storm", 5, 17, {"election_safety", "state_machine_safety", "durability",
                                             "leader_completeness", "convergence"}),
    ("non_idempotent_apply", "mixed", 3, 1, {"exactly_once"}),
]


class BugDetectionTest(unittest.TestCase):
    def test_each_bug_is_caught_and_the_control_passes(self):
        for bug, profile, nodes, seed, expected in CASES:
            with self.subTest(bug=bug, seed=seed):
                plan = generate(seed, profile, nodes=nodes, ticks=1500, sagas=15, bugs=[bug])
                v = judge(RUNNER, plan)
                self.assertFalse(v.result.ok, f"C++ missed {bug}")
                self.assertTrue(v.python, f"Python missed {bug}")
                self.assertTrue((v.cpp_codes | v.python_codes) & expected,
                                f"{bug}: got {sorted(v.cpp_codes | v.python_codes)}")
                control = plan.copy()
                control.bugs = []
                c = judge(RUNNER, control)
                self.assertTrue(c.result.ok and not c.python,
                                f"control without {bug} failed: {sorted(c.cpp_codes | c.python_codes)}")

    def test_split_brain_from_a_forgotten_vote_is_visible_in_the_trace(self):
        v = judge(RUNNER, generate(24, "storm", nodes=3, ticks=1500, sagas=15, bugs=["forget_vote"]))
        leaders: dict[int, set] = {}
        for e in v.result.of("leader"):
            leaders.setdefault(e["term"], set()).add(e["node"])
        self.assertTrue(any(len(nodes) > 1 for nodes in leaders.values()), "two leaders of one term")


class _FakeRunner:
    """Fails (code "boom") exactly when the plan holds both faults at ticks 300 and 700."""

    def __init__(self):
        self.runs = 0

    def run(self, plan: Plan) -> RunResult:
        self.runs += 1
        ats = {f["at"] for f in plan.faults}
        bad = {300, 700} <= ats
        events = [{"ev": "final", "node": 1, "applied": 0, "hash": "0", "balances": {}},
                  {"ev": "summary", "ok": not bad, "digest": "0" * 64,
                   "violations": [{"code": "boom", "detail": "", "t": 0}] if bad else [],
                   "stats": {"settled": True}}]
        return RunResult(plan, int(bad), [], events, events[-1])


class ShrinkTest(unittest.TestCase):
    def test_ddmin_isolates_the_two_faults_that_matter(self):
        plan = Plan(seed=1, nodes=3, ticks=1000)
        plan.faults = [{"at": t, "kind": "heal"} for t in range(100, 1000, 100)]
        plan.network.drop_ppm = 1000
        fake = _FakeRunner()
        res = shrink(fake, plan, max_runs=100)
        self.assertEqual(sorted(f["at"] for f in res.plan.faults), [300, 700])
        self.assertEqual(res.codes, {"boom"})
        self.assertEqual(res.plan.network.drop_ppm, 0, "irrelevant noise is switched off")
        self.assertLess(fake.runs, 60)

    def test_shrinks_to_a_minimal_reproducer(self):
        plan = generate(1, "mixed", nodes=3, ticks=700, sagas=6, bugs=["non_idempotent_apply"])
        self.assertGreater(len(plan.faults), 3)
        res = shrink(RUNNER, plan, codes={"exactly_once"}, max_runs=40)
        self.assertIn("exactly_once", res.codes)
        # Duplicate proposals alone (retries while a commit is pending) expose the bug: no fault
        # is needed, and a single saga is enough.
        self.assertEqual(res.plan.faults, [])
        self.assertLessEqual(res.plan.sagas.count, 1)
        self.assertLessEqual(res.plan.ticks, plan.ticks)
        again = judge(RUNNER, res.plan)
        self.assertIn("exactly_once", again.cpp_codes, "the shrunk plan reproduces")


if __name__ == "__main__":
    unittest.main()
