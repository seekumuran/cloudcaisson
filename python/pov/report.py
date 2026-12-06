"""Renders docs/BENCHMARKS.md from a results dict.

``render(results)`` is a pure function: no clock, no environment, no randomness. The same
results always give the same bytes, so the report in the repository can be verified against the
JSON next to it (``python -m pov report --check``).

Acceptance criteria are stated up front (``CRITERIA``): each has a target fixed before the run
and evaluates to PASS / FAIL, or INFO for context that has no pass bar.
"""

from __future__ import annotations

import hashlib
import json
import math
from dataclasses import dataclass
from typing import Any, Iterable

# ---------------------------------------------------------------------------------- statistics


def _sorted(values: Iterable[float]) -> list[float]:
    return sorted(float(v) for v in values)


def percentile(values: Iterable[float], p: float) -> float:
    """Nearest-rank percentile (0 for no values)."""
    xs = _sorted(values)
    if not xs:
        return 0.0
    rank = max(1, math.ceil(p / 100.0 * len(xs)))
    return xs[min(rank, len(xs)) - 1]


def median(values: Iterable[float]) -> float:
    xs = _sorted(values)
    if not xs:
        return 0.0
    mid = len(xs) // 2
    return xs[mid] if len(xs) % 2 else (xs[mid - 1] + xs[mid]) / 2


def fmt(value: float, places: int = 1) -> str:
    return f"{value:,.{places}f}"


def canonical_sha256(results: dict[str, Any]) -> str:
    return hashlib.sha256(json.dumps(results, sort_keys=True, separators=(",", ":")).encode()).hexdigest()


def pipeline(streamed: dict[str, Any], config: dict[str, Any]) -> dict[str, Any] | None:
    """How well the double-buffered weight stream overlaps disk I/O with compute.

    The compute thread either computes or stalls waiting for a layer, so compute = wall - stall,
    where wall is the measured prefill + decode time. With perfect overlap wall = max(io, compute);
    fully serialized, wall = io + compute. The overlap achieved is therefore
    (io + compute - wall) / min(io, compute): the share of the shorter activity hidden behind
    the longer one. (The streamer's own overlap_efficiency, I/O hidden behind compute, cannot
    exceed compute / io when decode is disk-bound, so it is reported but not judged.)
    """
    try:
        prompt = float(config["prompt"])
        generate = float(config["generate"])
        wall = 1000.0 * (prompt / float(streamed["prefill_tps"]) + generate / float(streamed["decode_tps"]))
        io = float(streamed["io_ms"]) - float(streamed.get("first_io_ms", 0.0))
        stall = float(streamed["stall_ms"])
    except (KeyError, ValueError, ZeroDivisionError):
        return None
    compute = max(0.0, wall - stall)
    shorter = min(io, compute)
    if shorter <= 0 or wall <= 0:
        return None
    hidden = max(0.0, min(1.0, (io + compute - wall) / shorter))
    gbps = float(streamed.get("read_gb", 0.0)) / (float(streamed["io_ms"]) / 1000.0) if streamed.get("io_ms") else 0.0
    return {"hidden_pct": 100.0 * hidden, "io_ms": io, "compute_ms": compute, "wall_ms": wall,
            "bound": "I/O" if io >= compute else "compute", "disk_gbps": gbps}


# ---------------------------------------------------------------------------------- criteria


@dataclass
class Outcome:
    id: str
    area: str
    criterion: str
    target: str
    measured: str
    status: str  # PASS, FAIL, INFO, MISSING


def _missing(cid: str, area: str, criterion: str, target: str) -> Outcome:
    return Outcome(cid, area, criterion, target, "no data", "MISSING")


def _passfail(ok: bool) -> str:
    return "PASS" if ok else "FAIL"


def _scaling_row(rows: list[dict[str, Any]], nodes: int, clients: int) -> dict[str, Any] | None:
    return next((r for r in rows if r.get("nodes") == nodes and r.get("clients") == clients), None)


def evaluate(results: dict[str, Any]) -> list[Outcome]:
    out: list[Outcome] = []
    failover = results.get("failover") or []
    swim = results.get("swim") or []
    chaos = results.get("chaos") or {}
    streaming = results.get("streaming") or {}
    scaling = results.get("scaling") or []

    # Recovery: RPO, RTO, integrity.
    if failover:
        lost = sum(int(t.get("lost_acked_writes", 0)) for t in failover)
        acked = sum(int(t.get("acked_writes", 0)) for t in failover)
        out.append(Outcome("RPO-1", "Recovery", "Zero acknowledged writes lost when the leader dies (RPO)",
                           "0 lost", f"{lost} of {acked:,} lost over {len(failover)} trials",
                           _passfail(lost == 0 and acked > 0)))
        recovered = [t for t in failover if t.get("recovered")]
        rtos = [float(t["write_rto_ms"]) for t in recovered]
        p95 = percentile(rtos, 95)
        out.append(Outcome("RTO-1", "Recovery", "Write availability restored after leader loss (RTO, p95)",
                           "<= 1,000 ms, every trial",
                           f"p50 {fmt(median(rtos))} ms, p95 {fmt(p95)} ms, max {fmt(max(rtos, default=0))} ms "
                           f"({len(recovered)}/{len(failover)} recovered)",
                           _passfail(len(recovered) == len(failover) and p95 <= 1000)))
        dups = sum(int(t.get("duplicate_applies", 0)) for t in failover)
        converged = sum(1 for t in failover if t.get("converged"))
        out.append(Outcome("INT-1", "Recovery", "Replicas converge; every write applied exactly once",
                           "0 duplicates, all converged", f"{dups} duplicates, {converged}/{len(failover)} converged",
                           _passfail(dups == 0 and converged == len(failover))))
    else:
        out += [_missing("RPO-1", "Recovery", "Zero acknowledged writes lost when the leader dies (RPO)", "0 lost"),
                _missing("RTO-1", "Recovery", "Write availability restored after leader loss (RTO, p95)",
                         "<= 1,000 ms"),
                _missing("INT-1", "Recovery", "Replicas converge; every write applied exactly once", "0 duplicates")]
    if swim:
        ok = [t for t in swim if t.get("recovered")]
        rtos = [float(t["rto_ms"]) for t in ok]
        worst = max(rtos, default=0.0)
        out.append(Outcome("RTO-2", "Recovery", "Workloads rescheduled after a node failure (SWIM -> orchestrator)",
                           "<= 1,000 ms, every trial",
                           f"p50 {fmt(median(rtos))} ms, max {fmt(worst)} ms ({len(ok)}/{len(swim)} recovered)",
                           _passfail(len(ok) == len(swim) and worst <= 1000)))
    else:
        out.append(_missing("RTO-2", "Recovery", "Workloads rescheduled after a node failure", "<= 1,000 ms"))
    profiles = chaos.get("profiles") or {}
    if profiles:
        runs = sum(int(p["runs"]) for p in profiles.values())
        failing = sum(len(p["failing_seeds"]) for p in profiles.values())
        disagree = sum(len(p["disagreements"]) for p in profiles.values())
        out.append(Outcome("CHAOS-1", "Recovery", "Fault-injection sweep: no safety or liveness violation",
                           "0 violations, C++ and Python checkers agree",
                           f"{failing} failing of {runs} runs over {len(profiles)} profiles, {disagree} disagreements",
                           _passfail(failing == 0 and disagree == 0 and runs > 0)))
        det = chaos.get("determinism") or []
        same = sum(1 for d in det if d.get("identical"))
        out.append(Outcome("CHAOS-2", "Recovery", "Fault scenarios replay bit-for-bit (deterministic simulation)",
                           "all replays identical", f"{same}/{len(det)} identical",
                           _passfail(bool(det) and same == len(det))))
    else:
        out += [_missing("CHAOS-1", "Recovery", "Fault-injection sweep: no safety or liveness violation",
                         "0 violations"),
                _missing("CHAOS-2", "Recovery", "Fault scenarios replay bit-for-bit", "all identical")]

    # Streaming.
    modes = {m.get("mode"): m for m in streaming.get("modes") or []}
    if len(modes) == 4:
        out.append(Outcome("STR-1", "Streaming", "All four engines generate identical tokens",
                           "identical", "identical" if streaming.get("identical_tokens") else "DIFFERENT",
                           _passfail(bool(streaming.get("identical_tokens")))))
        res_mb = float(modes["resident"]["weights_in_memory_mb"])
        str_mb = float(modes["streamed"]["weights_in_memory_mb"])
        share = 100.0 * str_mb / res_mb if res_mb else 100.0
        out.append(Outcome("STR-2", "Streaming", "Weights held in memory when streaming, vs fully resident",
                           "<= 25% of resident", f"{fmt(str_mb)} MiB vs {fmt(res_mb)} MiB ({fmt(share)}%)",
                           _passfail(share <= 25.0)))
        pipe = pipeline(modes["streamed"], streaming.get("config") or {})
        if pipe:
            out.append(Outcome("STR-3", "Streaming", "Streaming pipeline overlaps compute and disk I/O",
                               ">= 90% of the shorter one hidden",
                               f"{fmt(pipe['hidden_pct'])}% ({pipe['bound']}-bound: I/O {fmt(pipe['io_ms'], 0)} ms, "
                               f"compute {fmt(pipe['compute_ms'], 0)} ms, wall {fmt(pipe['wall_ms'], 0)} ms)",
                               _passfail(pipe["hidden_pct"] >= 90.0)))
        else:
            out.append(_missing("STR-3", "Streaming", "Streaming pipeline overlaps compute and disk I/O", ">= 90%"))
        naive = float(modes["naive"]["decode_tps"])
        resident = float(modes["resident"]["decode_tps"])
        speedup = resident / naive if naive else 0.0
        out.append(Outcome("STR-4", "Streaming", "Optimized engine decode speed vs naive sequential loader",
                           ">= 10x", f"{fmt(speedup)}x ({fmt(resident, 2)} vs {fmt(naive, 2)} tok/s)",
                           _passfail(speedup >= 10.0)))
    else:
        for cid, text in (("STR-1", "All four engines generate identical tokens"),
                          ("STR-2", "Weights held in memory when streaming"),
                          ("STR-3", "Disk I/O hidden behind compute"),
                          ("STR-4", "Optimized engine decode speed vs naive")):
            out.append(_missing(cid, "Streaming", text, "-"))

    # Scaling.
    if scaling:
        errors = sum(int(r.get("errors", 0)) for r in scaling)
        out.append(Outcome("SCALE-1", "Scaling", "Replicated clusters serve sustained write load without errors",
                           "0 failed writes", f"{errors} failed of {sum(int(r['writes']) for r in scaling):,}",
                           _passfail(errors == 0)))
        top = max(int(r["clients"]) for r in scaling)
        base = _scaling_row(scaling, 1, top)
        for n in sorted({int(r["nodes"]) for r in scaling} - {1}):
            row = _scaling_row(scaling, n, top)
            if base and row and float(base["writes_per_s"]) > 0:
                ratio = 100.0 * float(row["writes_per_s"]) / float(base["writes_per_s"])
                out.append(Outcome(f"SCALE-{n}N", "Scaling",
                                   f"{n}-node durable throughput vs single node ({top} clients)", "context",
                                   f"{fmt(float(row['writes_per_s']))} vs {fmt(float(base['writes_per_s']))} writes/s "
                                   f"({fmt(ratio)}%)", "INFO"))
    else:
        out.append(_missing("SCALE-1", "Scaling", "Replicated clusters serve sustained write load", "0 failed"))
    return out


# ---------------------------------------------------------------------------------- rendering


def _bar(value: float, peak: float, width: int = 24) -> str:
    if peak <= 0:
        return ""
    n = int(round(width * value / peak))
    return "█" * n + "·" * (width - n)


def _table(header: list[str], rows: list[list[str]], align: list[str] | None = None) -> list[str]:
    align = align or ["l"] + ["r"] * (len(header) - 1)
    marks = {"l": ":---", "r": "---:", "c": ":---:"}
    lines = ["| " + " | ".join(header) + " |", "| " + " | ".join(marks[a] for a in align) + " |"]
    lines += ["| " + " | ".join(r) + " |" for r in rows]
    return lines


_BADGE = {"PASS": "✅ PASS", "FAIL": "❌ FAIL", "INFO": "ℹ️ info", "MISSING": "⚠️ no data"}


def findings(results: dict[str, Any]) -> list[str]:
    """Plain-language observations derived from the numbers."""
    out = []
    scaling = results.get("scaling") or []
    if scaling:
        top = max(int(r["clients"]) for r in scaling)
        base = _scaling_row(scaling, 1, top)
        three = _scaling_row(scaling, 3, top)
        if base and three:
            out.append(f"Replicating every write to a 3-node quorum delivers {fmt(float(three['writes_per_s']))} "
                       f"durable writes/s against {fmt(float(base['writes_per_s']))} on a single node at {top} "
                       f"concurrent clients, with p99 latency {fmt(float(three['p99_us']) / 1000, 2)} ms vs "
                       f"{fmt(float(base['p99_us']) / 1000, 2)} ms.")
        per = [float(r["wal_syncs"]) / (float(r["writes"]) * int(r["nodes"]))
               for r in scaling if float(r.get("writes", 0)) > 0 and r.get("wal") == "disk"]
        if per:
            avg = sum(per) / len(per)
            if avg >= 0.9:
                out.append(f"Each node issues {fmt(avg, 2)} WAL fsyncs per committed write: concurrent proposals "
                           "are not group-committed, so durable throughput is bounded by device flush latency. "
                           "Batching proposals per Ready (group commit) is the clearest throughput lever.")
            else:
                out.append(f"Group commit is effective: {fmt(avg, 2)} WAL fsyncs per committed write per node.")
    failover = results.get("failover") or []
    if failover:
        rtos = [float(t["write_rto_ms"]) for t in failover if t.get("recovered")]
        elections = [float(t["election_ms"]) for t in failover if t.get("recovered")]
        rejoins = [float(t["rejoin_ms"]) for t in failover if float(t.get("rejoin_ms", -1)) >= 0]
        out.append(f"Across {len(failover)} leader kills under load, a new leader was elected in "
                   f"{fmt(median(elections))} ms (median) and writes resumed {fmt(median(rtos))} ms after the "
                   f"kill; {sum(int(t['lost_acked_writes']) for t in failover)} acknowledged writes were lost. The "
                   f"killed node rejoined from its own WAL and caught up in {fmt(median(rejoins))} ms (median).")
    modes = {m.get("mode"): m for m in (results.get("streaming") or {}).get("modes") or []}
    if len(modes) == 4:
        s = modes["streamed"]
        r = modes["resident"]
        out.append(f"Streaming the {fmt((results.get('streaming') or {}).get('params_m', 0.0))}M-parameter model "
                   f"keeps {fmt(float(s['weights_in_memory_mb']))} MiB of weights in memory instead of "
                   f"{fmt(float(r['weights_in_memory_mb']))} MiB and decodes at {fmt(float(s['decode_tps']), 2)} "
                   f"tok/s ({fmt(float(r['decode_tps']), 2)} tok/s fully resident).")
    return out


def render(results: dict[str, Any]) -> str:
    outcomes = evaluate(results)
    scored = [o for o in outcomes if o.status in ("PASS", "FAIL", "MISSING")]
    passed = sum(1 for o in scored if o.status == "PASS")
    env = results.get("environment") or {}
    lines: list[str] = []
    w = lines.append

    w("# CloudCaisson Proof-of-Value Benchmark Report")
    w("")
    w("<!-- Generated by `make pov-benchmark` (python -m pov). Do not edit by hand: re-render with "
      "`python -m pov report`. -->")
    w("")
    verdict = "ALL CRITERIA MET" if passed == len(scored) and not results.get("errors") else \
        f"{len(scored) - passed} CRITERIA NOT MET"
    w(f"**Verdict: {verdict}** - {passed}/{len(scored)} acceptance criteria passed - profile `{results.get('profile')}` "
      f"- run {results.get('started_at', '?')} ({fmt(float(results.get('duration_s', 0)), 0)} s) on "
      f"{env.get('cpu', '?')}, {env.get('logical_cpus', '?')} logical CPUs, {env.get('memory_gib', '?')} GiB RAM.")
    w("")
    w("## Executive summary")
    w("")
    w("This report measures three things a production deployment depends on: how the replicated control "
      "plane performs as it scales from one node to a quorum, how fast and how safely it recovers when "
      "nodes die (RTO / RPO), and how efficiently the inference runtime streams model weights from disk. "
      "Every number below comes from real CloudCaisson components (Raft over CloudCaisson-RPC with durable WALs, "
      "SWIM membership driving the scheduler, the deterministic fault-injection simulator and the bb-runtime "
      "inference engine) running on the machine described in section 4.")
    w("")
    for f in findings(results):
        w(f"- {f}")
    w("")
    w("### Acceptance criteria")
    w("")
    lines += _table(["ID", "Area", "Criterion", "Target", "Measured", "Result"],
                    [[o.id, o.area, o.criterion, o.target, o.measured, _BADGE[o.status]] for o in outcomes],
                    ["l", "l", "l", "l", "l", "c"])
    w("")
    if results.get("errors"):
        w("> **Run integrity:** some measurements failed to complete:")
        for e in results["errors"]:
            w(f"> - `{e}`")
        w("")

    # 1. Scaling.
    scaling = results.get("scaling") or []
    cfg = (results.get("config") or {}).get("scaling") or {}
    w("## 1. Scaling: single node vs replicated quorum")
    w("")
    w(f"Closed-loop clients each propose a unique {cfg.get('payload', '?')}-byte write to the Raft leader and wait "
      "until it is committed by a majority and applied (`RaftServer::propose`). Every node persists to its own "
      f"write-ahead log (`{cfg.get('wal', '?')}` WAL, synced before any acknowledgement leaves the node). "
      f"Each point runs {cfg.get('seconds', '?')} s after a 0.5 s warm-up. One node is the same code path with a "
      "single voter, so the difference is the cost of replication.")
    w("")
    if scaling:
        peak = max(float(r["writes_per_s"]) for r in scaling)
        rows = []
        for r in sorted(scaling, key=lambda r: (int(r["nodes"]), int(r["clients"]))):
            per = float(r["wal_syncs"]) / (float(r["writes"]) * int(r["nodes"])) if float(r["writes"]) else 0.0
            rows.append([str(r["nodes"]), str(r["clients"]), fmt(float(r["writes_per_s"])),
                         fmt(float(r["p50_us"]) / 1000, 2), fmt(float(r["p95_us"]) / 1000, 2),
                         fmt(float(r["p99_us"]) / 1000, 2), fmt(per, 2), str(r["errors"]),
                         "`" + _bar(float(r["writes_per_s"]), peak) + "`"])
        lines += _table(["Nodes", "Clients", "Writes/s", "p50 ms", "p95 ms", "p99 ms", "fsyncs/write/node",
                         "Errors", "Throughput"], rows, ["r"] * 8 + ["l"])
    else:
        w("_No scaling data._")
    w("")

    # 2. Recovery.
    w("## 2. Chaos recovery: RTO and RPO")
    w("")
    failover = results.get("failover") or []
    fcfg = (results.get("config") or {}).get("failover") or {}
    w("### 2.1 Raft leader failover under load")
    w("")
    w(f"A fresh {fcfg.get('nodes', '?')}-node cluster takes write load from {fcfg.get('clients', '?')} clients; the "
      "leader is then killed (its server stopped: sockets closed, nothing more sent). **Election** is the time "
      "until a survivor leads and has committed in its term; **write RTO** the time until the first write is "
      "acknowledged again; **rejoin** the time for the killed node, restarted on its own WAL, to catch up. "
      "**RPO** counts acknowledged writes missing from any replica after convergence.")
    w("")
    if failover:
        rows = [[str(t["trial"]), str(t["killed_leader"]), str(t["new_leader"]), fmt(float(t["election_ms"])),
                 fmt(float(t["write_rto_ms"])), fmt(float(t["rejoin_ms"])), f"{int(t['acked_writes']):,}",
                 str(t["lost_acked_writes"]), str(t["duplicate_applies"]), "yes" if t.get("converged") else "NO"]
                for t in failover]
        lines += _table(["Trial", "Killed", "New leader", "Election ms", "Write RTO ms", "Rejoin ms", "Acked writes",
                         "Lost (RPO)", "Duplicates", "Converged"], rows, ["r"] * 9 + ["c"])
        rtos = [float(t["write_rto_ms"]) for t in failover if t.get("recovered")]
        w("")
        w(f"Write RTO: min {fmt(min(rtos, default=0))} ms, median {fmt(median(rtos))} ms, p95 "
          f"{fmt(percentile(rtos, 95))} ms, max {fmt(max(rtos, default=0))} ms.")
    else:
        w("_No failover data._")
    w("")
    swim = results.get("swim") or []
    w("### 2.2 Scheduler failover (SWIM membership -> orchestrator)")
    w("")
    w("Five SWIM members exchange heartbeats over CloudCaisson-RPC; node 1 runs the orchestrator. A node hosting "
      "workloads is killed; RTO is the time until the orchestrator has committed a new placement without it.")
    w("")
    if swim:
        rows = [[str(t["trial"]), str(t["victim"]), fmt(float(t.get("rto_ms", -1))),
                 fmt(float(t.get("decision_us", 0)), 1), str(t.get("displaced", "-")), str(t.get("lost", "-")),
                 "yes" if t.get("recovered") else "NO"] for t in swim]
        lines += _table(["Trial", "Killed node", "RTO ms", "Decision us", "Displaced", "Unplaced", "Recovered"], rows,
                        ["r"] * 6 + ["c"])
    else:
        w("_No SWIM data._")
    w("")
    chaos = results.get("chaos") or {}
    w("### 2.3 Deterministic fault-injection sweep (bb-chaos)")
    w("")
    w("The simulator drives the production Raft node, WAL and saga engine through generated fault plans "
      "(partitions, crashes, torn writes and power loss, lying fsync, saga worker crashes, storms). Each run is "
      "judged twice - by the C++ simulator and by independent Python checkers - for safety (no acknowledged entry "
      "lost, no split decisions, money conserved) and liveness (the system settles once faults stop). "
      "**Settle ticks** is the simulated recovery time after the last fault.")
    w("")
    profiles = chaos.get("profiles") or {}
    if profiles:
        rows = []
        for name in sorted(profiles):
            p = profiles[name]
            ticks = p["settle_ticks"]
            rows.append([name, str(p["runs"]), str(len(p["failing_seeds"])), str(len(p["disagreements"])),
                         f"{p['settled']}/{p['runs']}", fmt(median(ticks), 0), fmt(max(ticks, default=0), 0),
                         f"{p['node_crashes']:,}", f"{p['power_losses']:,}", f"{p['proposals']:,}"])
        lines += _table(["Profile", "Runs", "Failing", "Checker disagreements", "Settled", "Median settle ticks",
                         "Max settle ticks", "Crashes", "Power losses", "Proposals"], rows)
        det = chaos.get("determinism") or []
        if det:
            w("")
            w("Replay determinism (each plan run twice, trace digests compared): " +
              ", ".join(f"{d['profile']}#{d['seed']} {'identical' if d['identical'] else 'DIFFERENT'}" for d in det)
              + ".")
    else:
        w("_No chaos data._")
    w("")

    # 3. Streaming.
    streaming = results.get("streaming") or {}
    scfg = streaming.get("config") or {}
    w("## 3. bb-runtime weight streaming")
    w("")
    w(f"A synthetic Llama-shaped checkpoint ({fmt(float(streaming.get('params_m', 0)))}M parameters, "
      f"{fmt(float(streaming.get('checkpoint_mib', 0)))} MiB BF16; dim {scfg.get('dim', '?')}, "
      f"{scfg.get('layers', '?')} layers) generates {scfg.get('generate', '?')} tokens after a "
      f"{scfg.get('prompt', '?')}-token prompt in four engines, each in its own process so peak memory is "
      "isolated: the naive sequential loader (reads every tensor per token), streamed weights (double-buffered "
      "direct I/O, ~2 layers in memory), resident weights (memory-mapped) and resident without SIMD.")
    w("")
    modes = streaming.get("modes") or []
    if modes:
        naive = next((float(m["decode_tps"]) for m in modes if m.get("mode") == "naive"), 0.0)
        rows = []
        for m in modes:
            speed = float(m["decode_tps"]) / naive if naive else 0.0
            overlap = f"{fmt(100 * float(m.get('overlap', 0)))}%" if m.get("mode") == "streamed" else "-"
            pipe = pipeline(m, scfg) if m.get("mode") == "streamed" else None
            overlap = f"{fmt(pipe['hidden_pct'])}% ({overlap} of I/O)" if pipe else overlap
            rows.append([str(m["mode"]), fmt(float(m["prefill_tps"]), 2), fmt(float(m["decode_tps"]), 2),
                         f"{fmt(speed)}x", fmt(float(m["peak_ws_mb"])), fmt(float(m["weights_in_memory_mb"])),
                         fmt(float(m.get("read_gb", 0)), 2), overlap, str(m.get("isa", "-"))])
        lines += _table(["Engine", "Prefill tok/s", "Decode tok/s", "vs naive", "Peak RSS MiB", "Weights in RAM MiB",
                         "Read GB", "Pipeline overlap", "ISA"], rows, ["l"] + ["r"] * 7 + ["l"])
        w("")
        w(f"Greedy generations identical across engines: **{'yes' if streaming.get('identical_tokens') else 'NO'}**.")
        streamed = next((m for m in modes if m.get("mode") == "streamed"), None)
        pipe = pipeline(streamed, scfg) if streamed else None
        if pipe:
            w("")
            w(f"Pipeline: the stream read {fmt(float(streamed.get('read_gb', 0)), 2)} GB in "
              f"{fmt(pipe['io_ms'], 0)} ms of I/O ({fmt(pipe['disk_gbps'], 2)} GB/s sustained) against "
              f"{fmt(pipe['compute_ms'], 0)} ms of compute, in {fmt(pipe['wall_ms'], 0)} ms of wall time: the run is "
              f"{pipe['bound']}-bound and {fmt(pipe['hidden_pct'])}% of the {'compute' if pipe['bound'] == 'I/O' else 'I/O'} "
              "is hidden behind it. Decode re-reads every layer per token, so streamed decode speed is set by disk "
              "bandwidth; resident weights trade that memory for speed.")
    else:
        w("_No streaming data._")
    w("")

    # 4. Environment & reproducibility.
    w("## 4. Environment and reproducibility")
    w("")
    san = env.get("sanitizers") or {}
    lines += _table(["Item", "Value"], [
        ["Operating system", str(env.get("os", "?"))],
        ["CPU", f"{env.get('cpu', '?')} ({env.get('logical_cpus', '?')} logical)"],
        ["Memory", f"{env.get('memory_gib', '?')} GiB"],
        ["Compiler", str(env.get("compiler", "?"))],
        ["Build", f"{env.get('build_type', '?')} ({env.get('generator', '?')}); sanitizers "
                  f"ASan={san.get('BLACKBOX_ENABLE_ASAN', '?')} UBSan={san.get('BLACKBOX_ENABLE_UBSAN', '?')}"],
        ["Python", str(env.get("python", "?"))],
        ["Profile / seed", f"`{results.get('profile')}` / {(results.get('config') or {}).get('seed', '?')}"],
        ["Source fingerprint", f"`{(results.get('source') or {}).get('sha256', '?')}` "
                               f"({(results.get('source') or {}).get('files', '?')} files)"],
        ["Results file", f"`docs/benchmarks/pov-results.json` (canonical SHA-256 `{canonical_sha256(results)}`)"],
    ], ["l", "l"])
    w("")
    w("Binaries:")
    w("")
    for name, digest in sorted((results.get("binaries") or {}).items()):
        w(f"- `{name}` sha256 `{digest}`")
    w("")
    w("To reproduce:")
    w("")
    w("```sh")
    w(f"make pov-benchmark{' POV_PROFILE=' + str(results.get('profile')) if results.get('profile') != 'full' else ''}"
      "      # Linux / macOS")
    w(f"mingw32-make pov-benchmark{' POV_PROFILE=' + str(results.get('profile')) if results.get('profile') != 'full' else ''}"
      "   # Windows (LLVM-MinGW)")
    w("python -m pov report --check       # verify this file against the results JSON")
    w("```")
    w("")
    w("Every seed and setting is in the results file. Timings vary from run to run and machine to machine; "
      "counts that must not vary (lost writes, duplicates, checker verdicts, simulator digests, generated "
      "tokens) are identical on every run with the same seeds.")
    w("")
    w("## 5. Methodology notes and limits")
    w("")
    w("- All cluster nodes run on one host over loopback TCP, so network latency is near zero and every node "
      "shares the same CPU and disk: absolute multi-node numbers understate what separate machines achieve, while "
      "the relative cost of replication and the recovery behaviour are representative.")
    w("- Raft timing: 10 ms ticks, election timeout 10-20 ticks, heartbeat every tick; SWIM: 5 ms ticks, "
      "4-tick protocol period. Windows rounds timers to ~15.6 ms, which shows up directly in RTO.")
    w("- \"Killed\" means the node's server is stopped: all its connections close and it sends nothing more. "
      "Process-level crashes, torn writes and power loss are covered by the bb-chaos simulator (2.3).")
    w("- Benchmark processes opt out of Windows power throttling (EcoQoS) so background runs are not moved to "
      "efficiency cores mid-measurement.")
    w("")
    return "\n".join(lines) + "\n"
