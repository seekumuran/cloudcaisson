"""python/pov: output parsing, acceptance criteria, deterministic report rendering, the CLI's
--check mode, and (with BB_POV_BENCH / BB_INFERENCE_BENCH / BB_CHAOS set) a quick-profile run
of the real drivers end to end."""

from __future__ import annotations

import copy
import json
import os
import tempfile
import unittest
from pathlib import Path

from pov import report, runner
from pov.__main__ import main as pov_main


def sample() -> dict:
    trial = {"suite": "failover", "trial": 0, "nodes": 3, "clients": 4, "wal": "disk", "killed_leader": 2,
             "new_leader": 3, "recovered": True, "election_ms": 180.5, "write_rto_ms": 182.0, "rejoin_ms": 900.0,
             "acked_writes": 1000, "lost_acked_writes": 0, "duplicate_applies": 0, "converged": True,
             "client_errors": 2}
    modes = [
        {"mode": "naive", "prefill_tps": 1.2, "decode_tps": 1.4, "peak_ws_mb": 111.0, "weights_in_memory_mb": 0.0,
         "read_gb": 21.0, "tokens": "abc"},
        {"mode": "streamed", "prefill_tps": 10.0, "decode_tps": 11.5, "peak_ws_mb": 80.0,
         "weights_in_memory_mb": 55.0, "read_gb": 7.0, "overlap": 0.95, "io_ms": 5900.0, "stall_ms": 300.0,
         "tokens": "abc", "isa": "avx2"},
        {"mode": "resident", "prefill_tps": 80.0, "decode_tps": 90.0, "peak_ws_mb": 299.0,
         "weights_in_memory_mb": 330.0, "read_gb": 0.0, "overlap": 0.0, "tokens": "abc", "isa": "avx2"},
        {"mode": "resident-scalar", "prefill_tps": 30.0, "decode_tps": 33.0, "peak_ws_mb": 299.0,
         "weights_in_memory_mb": 330.0, "read_gb": 0.0, "overlap": 0.0, "tokens": "abc", "isa": "scalar"},
    ]
    return {
        "schema": "blackbox-pov/1", "profile": "full", "config": {"seed": 45, "scaling": {"payload": 128, "wal": "disk",
                                                                                         "seconds": 4.0}},
        "started_at": "2026-12-06T10:00:00+00:00", "duration_s": 600.0,
        "environment": {"cpu": "Test CPU", "logical_cpus": 12, "memory_gib": 16.0, "os": "TestOS"},
        "source": {"sha256": "ab" * 32, "files": 10}, "binaries": {"blackbox_pov_bench.exe": "cd" * 32},
        "scaling": [
            {"suite": "scaling", "nodes": 1, "clients": 8, "wal": "disk", "writes": 2600, "errors": 0,
             "writes_per_s": 1300.0, "p50_us": 6000.0, "p95_us": 8500.0, "p99_us": 9600.0, "wal_syncs": 2600},
            {"suite": "scaling", "nodes": 3, "clients": 8, "wal": "disk", "writes": 1300, "errors": 0,
             "writes_per_s": 650.0, "p50_us": 9000.0, "p95_us": 12500.0, "p99_us": 14500.0, "wal_syncs": 3900},
        ],
        "failover": [trial, dict(trial, trial=1, write_rto_ms=540.0, election_ms=538.0)],
        "swim": [{"suite": "swim", "trial": 0, "nodes": 5, "victim": 3, "recovered": True, "rto_ms": 240.0,
                  "decision_us": 60.0, "displaced": 3, "lost": 0, "violations": 0}],
        "chaos": {"profiles": {"crash": {"runs": 2, "failing_seeds": [], "disagreements": [], "violation_codes": [],
                                         "settled": 2, "settle_ticks": [0, 4], "node_crashes": 52, "power_losses": 52,
                                         "leaders_elected": 9, "proposals": 223, "sagas_completed": 10,
                                         "sagas_compensated": 2, "late_forwards_fenced": 0, "digests": {}}},
                  "determinism": [{"profile": "crash", "seed": 45, "identical": True, "digest": "x"}]},
        "streaming": {"config": {"dim": 1024, "layers": 12, "prompt": 32, "generate": 32}, "params_m": 168.0,
                      "checkpoint_mib": 330.0, "modes": modes, "identical_tokens": True},
        "errors": [],
    }


def by_id(outcomes):
    return {o.id: o for o in outcomes}


class Parsing(unittest.TestCase):
    def test_pov_lines(self):
        rows = runner.parse_pov_lines('noise\nPOV {"suite":"swim","rto_ms":1.5}\nPOV {"a":true}\n')
        self.assertEqual(rows, [{"suite": "swim", "rto_ms": 1.5}, {"a": True}])

    def test_result_lines_convert_numbers_but_not_token_hashes(self):
        rows = runner.parse_result_lines("x\nRESULT mode=streamed decode_tps=11.5 tokens=0123456789abcdef "
                                         "isa=avx2 threads=8\n")
        self.assertEqual(rows, [{"mode": "streamed", "decode_tps": 11.5, "tokens": "0123456789abcdef",
                                 "isa": "avx2", "threads": 8.0}])

    def test_source_fingerprint_is_stable(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "src").mkdir()
            (root / "src" / "a.cpp").write_bytes(b"int a;")
            first = runner.source_fingerprint(root)
            self.assertEqual(first, runner.source_fingerprint(root))
            (root / "src" / "a.cpp").write_bytes(b"int b;")
            self.assertNotEqual(first["sha256"], runner.source_fingerprint(root)["sha256"])


class Criteria(unittest.TestCase):
    def test_all_pass_on_a_healthy_run(self):
        outcomes = by_id(report.evaluate(sample()))
        for cid in ("RPO-1", "RTO-1", "INT-1", "RTO-2", "CHAOS-1", "CHAOS-2", "STR-1", "STR-2", "STR-3", "STR-4",
                    "SCALE-1"):
            self.assertEqual(outcomes[cid].status, "PASS", (cid, outcomes[cid].measured))
        self.assertEqual(outcomes["SCALE-3N"].status, "INFO")
        self.assertIn("50.0%", outcomes["SCALE-3N"].measured)

    def test_a_single_lost_write_fails_rpo(self):
        r = sample()
        r["failover"][1]["lost_acked_writes"] = 1
        self.assertEqual(by_id(report.evaluate(r))["RPO-1"].status, "FAIL")

    def test_slow_or_unrecovered_failover_fails_rto(self):
        r = sample()
        r["failover"][1]["write_rto_ms"] = 1500.0
        self.assertEqual(by_id(report.evaluate(r))["RTO-1"].status, "FAIL")
        r = sample()
        r["failover"][0]["recovered"] = False
        self.assertEqual(by_id(report.evaluate(r))["RTO-1"].status, "FAIL")

    def test_chaos_failures_disagreements_and_nondeterminism_fail(self):
        r = sample()
        r["chaos"]["profiles"]["crash"]["failing_seeds"] = [46]
        self.assertEqual(by_id(report.evaluate(r))["CHAOS-1"].status, "FAIL")
        r = sample()
        r["chaos"]["profiles"]["crash"]["disagreements"] = [45]
        self.assertEqual(by_id(report.evaluate(r))["CHAOS-1"].status, "FAIL")
        r = sample()
        r["chaos"]["determinism"][0]["identical"] = False
        self.assertEqual(by_id(report.evaluate(r))["CHAOS-2"].status, "FAIL")

    def test_streaming_criteria(self):
        r = sample()
        r["streaming"]["identical_tokens"] = False
        r["streaming"]["modes"][1]["io_ms"] = 3000.0    # serialized: wall ~= io + compute
        r["streaming"]["modes"][1]["stall_ms"] = 2900.0
        out = by_id(report.evaluate(r))
        self.assertEqual(out["STR-1"].status, "FAIL")
        self.assertEqual(out["STR-3"].status, "FAIL")
        self.assertEqual(out["STR-4"].measured.split("x")[0], "64.3")

    def test_pipeline_overlap_is_the_share_of_the_shorter_activity_hidden(self):
        cfg = {"prompt": 32, "generate": 32}
        # Disk-bound decode (the full-profile shape): 3,148 ms I/O, 2,420 ms stalled, ~3,176 ms wall.
        pipe = report.pipeline({"prefill_tps": 232.636, "decode_tps": 10.533, "io_ms": 3147.6, "stall_ms": 2420.1,
                                "read_gb": 8.93}, cfg)
        self.assertEqual(pipe["bound"], "I/O")
        self.assertGreater(pipe["hidden_pct"], 95.0)
        self.assertAlmostEqual(pipe["disk_gbps"], 2.837, places=2)
        self.assertIsNone(report.pipeline({"prefill_tps": 1.0}, cfg))

    def test_missing_suites_are_reported_not_passed(self):
        r = sample()
        r["failover"] = []
        r["streaming"] = {}
        out = by_id(report.evaluate(r))
        self.assertEqual(out["RPO-1"].status, "MISSING")
        self.assertEqual(out["STR-2"].status, "MISSING")

    def test_percentiles(self):
        self.assertEqual(report.percentile([5, 1, 3, 2, 4], 95), 5.0)
        self.assertEqual(report.percentile([5, 1, 3, 2, 4], 50), 3.0)
        self.assertEqual(report.median([1, 2, 3, 4]), 2.5)
        self.assertEqual(report.percentile([], 99), 0.0)


class Rendering(unittest.TestCase):
    def test_render_is_a_pure_function_of_the_results(self):
        r = sample()
        text = report.render(r)
        self.assertEqual(text, report.render(copy.deepcopy(r)))
        self.assertTrue(text.startswith("# CloudCaisson Proof-of-Value Benchmark Report\n"))
        self.assertIn("**Verdict: ALL CRITERIA MET**", text)
        self.assertIn(report.canonical_sha256(r), text)
        self.assertIn("| RPO-1 | Recovery |", text)
        self.assertIn("not group-committed", text)  # 1.00 fsyncs/write/node on disk
        for heading in ("## 1. Scaling", "## 2. Chaos recovery", "## 3. bb-runtime weight streaming",
                        "## 4. Environment and reproducibility"):
            self.assertIn(heading, text)

    def test_failures_and_errors_change_the_verdict(self):
        r = sample()
        r["failover"][0]["lost_acked_writes"] = 3
        r["errors"] = ["swim: exit 1"]
        text = report.render(r)
        self.assertIn("CRITERIA NOT MET", text)
        self.assertIn("❌ FAIL", text)
        self.assertIn("`swim: exit 1`", text)


class Cli(unittest.TestCase):
    def test_report_and_check(self):
        with tempfile.TemporaryDirectory() as tmp:
            results = Path(tmp) / "r.json"
            md = Path(tmp) / "B.md"
            results.write_text(json.dumps(sample()), encoding="utf-8")
            self.assertEqual(pov_main(["report", "--results", str(results), "--report", str(md)]), 0)
            self.assertEqual(pov_main(["report", "--check", "--results", str(results), "--report", str(md)]), 0)
            md.write_text(md.read_text(encoding="utf-8") + "edited\n", encoding="utf-8")
            self.assertEqual(pov_main(["report", "--check", "--results", str(results), "--report", str(md)]), 2)
            bad = sample()
            bad["swim"][0]["rto_ms"] = 5000.0
            results.write_text(json.dumps(bad), encoding="utf-8")
            self.assertEqual(pov_main(["report", "--results", str(results), "--report", str(md)]), 1)
            self.assertEqual(pov_main(["report", "--results", str(Path(tmp) / "none.json"), "--report", str(md)]), 2)


@unittest.skipUnless(os.environ.get("BB_POV_BENCH") and os.environ.get("BB_INFERENCE_BENCH")
                     and os.environ.get("BB_CHAOS"), "driver binaries not provided")
class EndToEnd(unittest.TestCase):
    def test_quick_profile_runs_every_suite(self):
        build_dir = Path(os.environ["BB_POV_BENCH"]).parents[1]
        results = runner.run_all("quick", build_dir, skip_build=True, log=lambda _m: None)
        self.assertEqual(results["errors"], [])
        self.assertEqual(len(results["scaling"]), 2)
        self.assertEqual(len(results["failover"]), 2)
        self.assertEqual(len(results["swim"]), 1)
        self.assertEqual(len(results["streaming"]["modes"]), 4)
        outcomes = by_id(report.evaluate(results))
        # Correctness criteria hold at any size; performance ones are judged on the full profile.
        for cid in ("RPO-1", "INT-1", "CHAOS-1", "CHAOS-2", "STR-1", "SCALE-1"):
            self.assertEqual(outcomes[cid].status, "PASS", (cid, outcomes[cid].measured))
        self.assertEqual(report.render(results), report.render(json.loads(json.dumps(results))))


if __name__ == "__main__":
    unittest.main()
