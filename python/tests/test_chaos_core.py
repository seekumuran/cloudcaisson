"""python/chaos: RNG parity, plans, validation parity with C++, and the trace checkers."""

from __future__ import annotations

import json
import unittest

from chaos import FAIL_POINTS, PROFILES, Plan, PlanError, Rng, Runner, check, generate, leadership, splitmix64
from chaos import checkers


def _runner() -> Runner:
    return Runner()


class RngTest(unittest.TestCase):
    def test_reference_vector(self):
        # Vigna's splitmix64.c seeded with 0.
        r = Rng(0)
        self.assertEqual([r.next() for _ in range(3)],
                         [0xE220A8397B1DCDAF, 0x6E789E6AA1B965F4, 0x06C45D188009454F])

    def test_bit_identical_to_cpp(self):
        runner = _runner()
        for seed in (0, 1, 42, 2**63 + 12345, 2**64 - 1):
            r = Rng(seed)
            self.assertEqual(runner.rng(seed, 50), [r.next() for _ in range(50)], seed)

    def test_helpers(self):
        r = Rng(9)
        self.assertTrue(all(0 <= r.below(7) < 7 for _ in range(200)))
        self.assertTrue(all(3 <= r.between(3, 5) <= 5 for _ in range(200)))
        a, b = Rng(5), Rng(5)
        self.assertFalse(a.chance(0))
        self.assertEqual(a.next(), b.next(), "chance(0) must not consume the stream")
        self.assertNotEqual(Rng(5).fork(1).next(), Rng(5).fork(2).next())
        self.assertEqual(splitmix64(0)[1], 0xE220A8397B1DCDAF)


class PlanTest(unittest.TestCase):
    def test_round_trip(self):
        for profile in PROFILES:
            plan = generate(4, profile)
            again = Plan.from_json(plan.to_json())
            self.assertEqual(again.to_dict(), plan.to_dict())

    def test_generation_is_deterministic_and_seed_sensitive(self):
        for profile in PROFILES:
            self.assertEqual(generate(7, profile).to_json(), generate(7, profile).to_json())
            self.assertNotEqual(generate(7, profile).to_json(), generate(8, profile).to_json())

    def test_profiles_contain_their_faults(self):
        kinds = lambda p: {f["kind"] for f in p.faults}  # noqa: E731
        self.assertTrue(kinds(generate(1, "partition")) & {"partition_leader", "partition", "link_down", "isolate"})
        self.assertTrue(kinds(generate(1, "crash")) & {"crash", "crash_leader"})
        storm = generate(1, "storm", nodes=3)
        self.assertEqual(storm.election_ticks, 6)
        self.assertEqual(sum(f["kind"] == "failpoint" for f in storm.faults), 3)
        saga = generate(1, "saga")
        self.assertTrue(any(f.get("node") == "worker" and f.get("point", "").startswith("saga.")
                            for f in saga.faults))

    def test_every_generated_plan_is_accepted_by_cpp(self):
        runner = _runner()
        for profile in PROFILES:
            for seed in range(1, 6):
                ok, message = runner.validate(generate(seed, profile, nodes=3 + seed % 3).to_json())
                self.assertTrue(ok, f"{profile}/{seed}: {message}")

    def test_validation_agrees_with_cpp(self):
        runner = _runner()
        bad = [
            {"nodes": 0},
            {"nodes": 3, "faults": [{"at": 1, "kind": "crash", "node": 4}]},
            {"faults": [{"at": 1, "kind": "failpoint", "node": 1, "point": "raft.nope"}]},
            {"faults": [{"at": 1, "kind": "teleport"}]},
            {"faults": [{"at": 1, "kind": "heal", "node": 2}]},
            {"faults": [{"kind": "heal"}]},
            {"network": {"drop_ppm": 2_000_000}},
            {"network": {"min_delay": 3, "max_delay": 2}},
            {"bugs": ["everything"]},
            {"heartbeat_ticks": 10, "election_ticks": 10},
            {"faults": [{"at": 1, "kind": "partition", "groups": [[1, 2], [2, 3]]}]},
            {"faults": [{"at": 1, "kind": "partition_leader", "minority": 5}]},
            {"faults": [{"at": 1, "kind": "partition_leader", "worker": "left"}]},
            {"sagas": {"count": 3, "accounts": 1}},
            {"surprise": 1},
        ]
        for d in bad:
            with self.subTest(plan=d):
                cpp_ok, message = runner.validate(json.dumps(d))
                self.assertFalse(cpp_ok, message)
                with self.assertRaises((PlanError, TypeError)):
                    Plan.from_dict(d)

    def test_fail_points_match_the_binary(self):
        self.assertEqual(sorted(_runner().points()), sorted(FAIL_POINTS))


def _trace(*events):
    return list(events) + [{"ev": "summary", "stats": {"settled": True}}]


class CheckerTest(unittest.TestCase):
    def test_election_safety(self):
        ok = _trace({"ev": "leader", "node": 1, "term": 2}, {"ev": "leader", "node": 2, "term": 3},
                    {"ev": "leader", "node": 1, "term": 2})
        self.assertEqual(checkers.election_safety(ok), [])
        bad = _trace({"ev": "leader", "node": 1, "term": 2}, {"ev": "leader", "node": 3, "term": 2})
        self.assertEqual([v.code for v in checkers.election_safety(bad)], ["election_safety"])

    def test_leader_completeness(self):
        events = [{"ev": "apply", "node": 1, "index": 7, "hash": "h"},
                  {"ev": "leader", "node": 2, "term": 3, "last_index": 7}]
        self.assertEqual(checkers.leader_completeness(events), [])
        events.append({"ev": "leader", "node": 3, "term": 4, "last_index": 6})
        self.assertEqual([v.code for v in checkers.leader_completeness(events)], ["leader_completeness"])
        events = [{"ev": "apply", "node": 1, "index": 7, "term": 2, "hash": "h"},
                  {"ev": "leader", "node": 2, "term": 3, "last_index": 9, "applied_index": 7, "term_at_applied": 2},
                  {"ev": "leader", "node": 3, "term": 4, "last_index": 9, "applied_index": 7, "term_at_applied": 1}]
        self.assertEqual([v.code for v in checkers.leader_completeness(events)], ["leader_completeness"],
                         "same length, different entry")

    def test_state_machine_safety(self):
        ok = [{"ev": "apply", "node": 1, "index": 1, "hash": "a"}, {"ev": "apply", "node": 2, "index": 1, "hash": "a"},
              {"ev": "apply", "node": 1, "index": 2, "hash": "b"}, {"ev": "crash", "node": 1},
              {"ev": "restore", "node": 1, "index": 2, "hash": "b"}]
        self.assertEqual(checkers.state_machine_safety(ok), [])
        diverged = ok + [{"ev": "apply", "node": 2, "index": 2, "hash": "c"}]
        self.assertEqual({v.code for v in checkers.state_machine_safety(diverged)}, {"state_machine_safety"})
        gap = [{"ev": "apply", "node": 1, "index": 1, "hash": "a"}, {"ev": "apply", "node": 1, "index": 3, "hash": "c"}]
        self.assertTrue(checkers.state_machine_safety(gap))

    def test_durability_and_convergence(self):
        base = [{"ev": "apply", "node": 1, "index": 5, "hash": "h5"}]
        final = lambda n, i, h: {"ev": "final", "node": n, "applied": i, "hash": h, "balances": {}}  # noqa: E731
        self.assertEqual(checkers.durability_and_convergence(base + [final(1, 5, "h5"), final(2, 5, "h5")]), [])
        codes = {v.code for v in checkers.durability_and_convergence(base + [final(1, 4, "h4"), final(2, 4, "h4")])}
        self.assertEqual(codes, {"durability"})
        codes = {v.code for v in checkers.durability_and_convergence(base + [final(1, 5, "h5"), final(2, 6, "h6")])}
        self.assertIn("convergence", codes)

    def _saga_trace(self, effects, status="completed", reject=False):
        balances: dict[str, int] = {}
        for _, _, account, delta in effects:
            balances[account] = balances.get(account, 0) + delta
        return _trace(*[{"ev": "effect", "key": k, "kind": kind, "account": a, "delta": d} for k, kind, a, d in effects],
                      {"ev": "final", "node": 1, "applied": 1, "hash": "x", "balances": balances},
                      {"ev": "saga_final", "id": "s0", "status": status, "from": "a0", "to": "a1", "amount": 5,
                       "reject": reject})

    def test_saga_outcomes(self):
        good = self._saga_trace([("s0/debit", "F", "a0", -5), ("s0/credit", "F", "a1", 5)])
        self.assertEqual(checkers.saga_outcomes(good), [])
        undone = self._saga_trace([("s0/debit", "F", "a0", -5), ("s0/debit", "R", "a0", 5)], "compensated", True)
        self.assertEqual(checkers.saga_outcomes(undone), [])
        dup = self._saga_trace([("s0/debit", "F", "a0", -5), ("s0/debit", "F", "a0", -5),
                                ("s0/credit", "F", "a1", 5)])
        self.assertTrue({"exactly_once", "conservation", "saga_atomicity"} <= {v.code for v in
                                                                                 checkers.saga_outcomes(dup)})
        half = self._saga_trace([("s0/debit", "F", "a0", -5)], "compensated", True)
        self.assertIn("saga_atomicity", {v.code for v in checkers.saga_outcomes(half)})
        stuck = self._saga_trace([("s0/debit", "F", "a0", -5)], "running")
        codes = {v.code for v in checkers.saga_outcomes(stuck)}
        self.assertEqual(codes, {"liveness"}, "money in flight is only a liveness problem")

    def test_leadership_overlap(self):
        events = [{"ev": "leader", "node": 1, "term": 2}, {"ev": "leader", "node": 3, "term": 3},
                  {"ev": "stepdown", "node": 1, "term": 3}, {"ev": "leader", "node": 2, "term": 4},
                  {"ev": "crash", "node": 3}]
        info = leadership(events)
        self.assertEqual(info["max_concurrent_leaders"], 2)
        self.assertEqual(info["terms_led"], 3)
        self.assertEqual(info["split_brains"], [(2, 3), (3, 4)])
        self.assertEqual(checkers.election_safety(events), [], "split brain across terms is legal")
        self.assertTrue(check(_trace(*events)), "a trace without final states fails convergence")


if __name__ == "__main__":
    unittest.main()
