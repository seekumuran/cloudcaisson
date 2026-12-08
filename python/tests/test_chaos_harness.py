"""End-to-end chaos scenarios through bb-chaos: split-brain elections, packet loss, disk
faults and crashes mid-saga must all keep every invariant, as judged independently by the
C++ simulator and by the Python checkers; and every run must be reproducible bit for bit."""

from __future__ import annotations

import unittest

from chaos import Plan, Runner, check_determinism, generate, judge, leadership, sweep_profile


def setUpModule():
    global RUNNER
    RUNNER = Runner()


def _assert_clean(test: unittest.TestCase, verdict, what: str) -> None:
    test.assertTrue(verdict.result.ok, f"{what}: C++ found {verdict.result.summary['violations'][:3]}")
    test.assertEqual(verdict.python, [], f"{what}: Python found {[str(v) for v in verdict.python[:3]]}")
    test.assertTrue(verdict.result.stats["settled"], what)


class SplitBrainTest(unittest.TestCase):
    def test_deposed_leader_in_a_minority_with_the_worker(self):
        plan = Plan.from_dict({
            "seed": 11, "nodes": 5, "ticks": 900, "compact_every": 16,
            "network": {"drop_ppm": 10000, "min_delay": 1, "max_delay": 2},
            "sagas": {"count": 8, "first_start": 30, "start_every": 40},
            "faults": [
                {"at": 150, "kind": "partition_leader", "minority": 2, "worker": "minority"},
                {"at": 400, "kind": "heal"},
                {"at": 500, "kind": "crash_leader", "restart_after": 30},
                {"at": 600, "kind": "partition_leader", "worker": "majority"},
                {"at": 750, "kind": "heal"},
            ]})
        v = judge(RUNNER, plan)
        _assert_clean(self, v, "split brain")
        info = leadership(v.result.events)
        self.assertGreaterEqual(info["max_concurrent_leaders"], 2, "the old leader must still believe it leads")
        for terms in info["split_brains"]:
            self.assertEqual(len(set(terms)), len(terms), "concurrent leaders must be of different terms")
        # The worker sat with the deposed leader: its proposals there never committed, yet every
        # transfer finished exactly once after the heal.
        self.assertEqual(v.result.stats["sagas_completed"] + v.result.stats["sagas_compensated"], 8)

    def test_partition_profile_sweep(self):
        report = sweep_profile(RUNNER, "partition", range(1, 4), nodes=5, ticks=1000, sagas=8)
        self.assertEqual(report.failing_seeds, [], report.codes())
        self.assertEqual(report.disagreements, [])
        for seed, v in report.verdicts.items():
            # Overlapping leaders depend on check-quorum timing (SplitBrainTest forces them); every
            # seed must at least re-elect behind partitions.
            self.assertGreater(v.result.stats["leaders_elected"], 1, seed)
            self.assertGreater(v.result.stats["messages_blocked"], 0, seed)


class PacketLossTest(unittest.TestCase):
    def test_heavy_loss_duplication_and_reordering(self):
        plan = Plan.from_dict({
            "seed": 21, "nodes": 5, "ticks": 1200, "compact_every": 10,
            "network": {"drop_ppm": 150000, "duplicate_ppm": 100000, "min_delay": 1, "max_delay": 5},
            "sagas": {"count": 8, "first_start": 20, "start_every": 60},
            "faults": [{"at": 300, "kind": "network", "drop_ppm": 400000, "duplicate_ppm": 200000},
                       {"at": 500, "kind": "link_down", "from": 1, "to": 2},
                       {"at": 520, "kind": "link_down", "from": 3, "to": "worker"},
                       {"at": 700, "kind": "network", "drop_ppm": 50000, "duplicate_ppm": 0},
                       {"at": 900, "kind": "heal"}]})
        v = judge(RUNNER, plan)
        _assert_clean(self, v, "packet loss")
        st = v.result.stats
        self.assertGreater(st["messages_dropped"], 100)
        self.assertGreater(st["messages_duplicated"], 50)
        self.assertGreater(st["snapshots_sent"], 0, "lagging followers must catch up by snapshot")


class DiskFaultTest(unittest.TestCase):
    def test_disk_profile_sweep(self):
        report = sweep_profile(RUNNER, "disk", range(1, 4), nodes=5, ticks=1000, sagas=8)
        self.assertEqual(report.failing_seeds, [], report.codes())
        self.assertEqual(report.disagreements, [])
        total = lambda k: sum(v.result.stats[k] for v in report.verdicts.values())  # noqa: E731
        self.assertGreater(total("disk_sync_errors") + total("disk_write_errors"), 0)
        self.assertGreater(total("node_crashes"), 0)
        self.assertGreater(total("power_losses"), 0)


class MidSagaCrashTest(unittest.TestCase):
    def test_worker_dies_at_every_saga_fail_point(self):
        points = ["saga.action.before", "saga.action.after", "saga.compensation.before",
                  "saga.compensation.after", "saga.log.before_write", "saga.log.before_sync",
                  "saga.log.after_sync", "disk.write", "disk.sync"]
        faults = []
        for i, point in enumerate(points):
            faults.append({"at": 20 + 90 * i, "kind": "failpoint", "node": "worker", "point": point,
                           "action": "crash", "skip": i % 3, "times": 2})
        faults += [{"at": 400, "kind": "crash_leader", "restart_after": 15},
                   {"at": 600, "kind": "partition_leader", "worker": "minority"},
                   {"at": 700, "kind": "heal"}]
        plan = Plan.from_dict({"seed": 33, "nodes": 3, "ticks": 1100, "restart_delay": 10,
                               "network": {"drop_ppm": 10000, "duplicate_ppm": 10000, "min_delay": 1, "max_delay": 2},
                               "sagas": {"count": 12, "fail_ppm": 400000, "first_start": 10, "start_every": 70},
                               "faults": faults})
        v = judge(RUNNER, plan)
        _assert_clean(self, v, "mid-saga crashes")
        fired = {e["point"] for e in v.result.of("failpoint_fired") if e["node"] == "worker"}
        self.assertGreaterEqual(len(fired), 6, f"too few saga fail points fired: {sorted(fired)}")
        self.assertGreater(v.result.stats["worker_crashes"], 8)
        self.assertGreater(v.result.stats["sagas_compensated"], 0)

    def test_saga_profile_sweep(self):
        report = sweep_profile(RUNNER, "saga", range(1, 4), nodes=3, ticks=1000, sagas=10)
        self.assertEqual(report.failing_seeds, [], report.codes())
        self.assertEqual(report.disagreements, [])


class StormTest(unittest.TestCase):
    def test_storm_seed_9_regression(self):
        # 5-node election storm that exposed the InstallSnapshot log-truncation bug in
        # RaftNode: a follower discarded entries it had acknowledged and was never replicated
        # to again (liveness + durability violations). Must stay clean.
        v = judge(RUNNER, generate(9, "storm", nodes=5, ticks=1500, sagas=15))
        _assert_clean(self, v, "storm seed 9")
        self.assertGreater(v.result.stats["node_crashes"], 100)


class FenceTest(unittest.TestCase):
    def test_late_forward_after_its_revoke_is_refused(self):
        # Storm seed 134 (seed 6 before Raft gained Pre-Vote): a debit request is still in flight
        # when its step gives up and is compensated; the revoke commits first, then the late debit
        # commits. The bank's fence must refuse it (without the fence: conservation +
        # saga_atomicity violations).
        v = judge(RUNNER, generate(134, "storm", nodes=5, ticks=1500, sagas=15))
        _assert_clean(self, v, "storm seed 134")
        self.assertGreaterEqual(v.result.stats["late_forwards_fenced"], 1)
        self.assertTrue(v.result.of("fenced"))


class DeterminismTest(unittest.TestCase):
    def test_same_plan_same_trace(self):
        d = check_determinism(RUNNER, generate(5, "mixed", nodes=5, ticks=800, sagas=8))
        self.assertTrue(d.identical, f"traces diverge at line {d.first_difference}: {d.digests}")

    def test_seed_changes_the_run(self):
        a = RUNNER.run(generate(5, "crash", ticks=600, sagas=4))
        b = RUNNER.run(generate(6, "crash", ticks=600, sagas=4))
        self.assertNotEqual(a.digest, b.digest)

    def test_trace_shape(self):
        r = RUNNER.run(generate(2, "mixed", nodes=3, ticks=500, sagas=4))
        self.assertEqual(r.events[0]["ev"], "plan")
        self.assertEqual(r.events[-1]["ev"], "summary")
        self.assertEqual(len(r.digest), 64)
        self.assertEqual(len(r.of("final")), 3)
        self.assertEqual(len(r.of("saga_final")), 4)


if __name__ == "__main__":
    unittest.main()
