"""Builds the release binaries, captures the environment and runs every suite into one results
dict (see ``SCHEMA``). Nothing here formats prose: that is report.py's job."""

from __future__ import annotations

import ctypes
import datetime as _dt
import hashlib
import json
import os
import platform
import re
import subprocess
import sys
import tempfile
from pathlib import Path
from typing import Any, Callable

from . import SCHEMA
from .profiles import profile as load_profile

REPO = Path(__file__).resolve().parents[2]
EXE = ".exe" if os.name == "nt" else ""

Log = Callable[[str], None]


def _default_log(message: str) -> None:
    print(f"[pov] {message}", flush=True)


# ---------------------------------------------------------------------------------- parsing

def parse_pov_lines(text: str) -> list[dict[str, Any]]:
    """Every ``POV {json}`` line of a pov_bench run."""
    out = []
    for line in text.splitlines():
        if line.startswith("POV "):
            out.append(json.loads(line[4:]))
    return out


_NUMBER = re.compile(r"^-?\d+(\.\d+)?$")


def parse_result_lines(text: str) -> list[dict[str, Any]]:
    """Every ``RESULT key=value ...`` line of the inference benchmark, numbers converted."""
    out = []
    for line in text.splitlines():
        if not line.startswith("RESULT "):
            continue
        row: dict[str, Any] = {}
        for field in line[7:].split():
            key, _, value = field.partition("=")
            row[key] = float(value) if _NUMBER.match(value) and key != "tokens" else value
        out.append(row)
    return out


# ---------------------------------------------------------------------------------- environment

def _cpu_name() -> str:
    if os.name == "nt":
        try:
            import winreg

            with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, r"HARDWARE\DESCRIPTION\System\CentralProcessor\0") as k:
                return str(winreg.QueryValueEx(k, "ProcessorNameString")[0]).strip()
        except OSError:
            pass
    try:
        for line in Path("/proc/cpuinfo").read_text().splitlines():
            if line.startswith("model name"):
                return line.split(":", 1)[1].strip()
    except OSError:
        pass
    if sys.platform == "darwin":
        try:
            return subprocess.run(["sysctl", "-n", "machdep.cpu.brand_string"], capture_output=True, text=True,
                                  check=True).stdout.strip()
        except (OSError, subprocess.CalledProcessError):
            pass
    return platform.processor() or "unknown"


def _memory_gib() -> float:
    if os.name == "nt":
        class Status(ctypes.Structure):
            _fields_ = [("dwLength", ctypes.c_ulong), ("dwMemoryLoad", ctypes.c_ulong),
                        ("ullTotalPhys", ctypes.c_ulonglong), ("ullAvailPhys", ctypes.c_ulonglong),
                        ("ullTotalPageFile", ctypes.c_ulonglong), ("ullAvailPageFile", ctypes.c_ulonglong),
                        ("ullTotalVirtual", ctypes.c_ulonglong), ("ullAvailVirtual", ctypes.c_ulonglong),
                        ("ullAvailExtendedVirtual", ctypes.c_ulonglong)]

        status = Status()
        status.dwLength = ctypes.sizeof(Status)
        if ctypes.windll.kernel32.GlobalMemoryStatusEx(ctypes.byref(status)):  # type: ignore[attr-defined]
            return round(status.ullTotalPhys / 2**30, 1)
    try:
        for line in Path("/proc/meminfo").read_text().splitlines():
            if line.startswith("MemTotal:"):
                return round(int(line.split()[1]) / 2**20, 1)
    except OSError:
        pass
    return 0.0


def _cmake_cache(build_dir: Path) -> dict[str, str]:
    cache: dict[str, str] = {}
    path = build_dir / "CMakeCache.txt"
    if path.is_file():
        for line in path.read_text(encoding="utf-8", errors="replace").splitlines():
            m = re.match(r"^([A-Za-z0-9_]+):[A-Z]+=(.*)$", line)
            if m:
                cache[m.group(1)] = m.group(2)
    return cache


def environment(build_dir: Path) -> dict[str, Any]:
    cache = _cmake_cache(build_dir)
    compiler = cache.get("CMAKE_CXX_COMPILER", "")
    compiler_version = ""
    if compiler:
        try:
            compiler_version = subprocess.run([compiler, "--version"], capture_output=True, text=True,
                                              timeout=30).stdout.splitlines()[0].strip()
        except (OSError, IndexError, subprocess.TimeoutExpired):
            compiler_version = compiler
    return {
        "os": platform.platform(),
        "cpu": _cpu_name(),
        "logical_cpus": os.cpu_count() or 0,
        "memory_gib": _memory_gib(),
        "python": platform.python_version(),
        "compiler": compiler_version,
        "build_type": cache.get("CMAKE_BUILD_TYPE", ""),
        "sanitizers": {k: cache.get(k, "") for k in ("BLACKBOX_ENABLE_ASAN", "BLACKBOX_ENABLE_UBSAN",
                                                       "BLACKBOX_ENABLE_TSAN")},
        "generator": cache.get("CMAKE_GENERATOR", ""),
    }


_SOURCE_ROOTS = ("src", "include", "bench", "python/pov", "python/chaos", "cmake")
_SOURCE_FILES = ("CMakeLists.txt", "CMakePresets.json", "Makefile")


def source_fingerprint(root: Path = REPO) -> dict[str, Any]:
    """SHA-256 over (relative path, content) of every source file that shapes the results."""
    files: list[Path] = []
    for rel in _SOURCE_ROOTS:
        base = root / rel
        if base.is_dir():
            files += [p for p in base.rglob("*") if p.is_file() and "__pycache__" not in p.parts]
    files += [root / f for f in _SOURCE_FILES if (root / f).is_file()]
    h = hashlib.sha256()
    for path in sorted(files, key=lambda p: p.relative_to(root).as_posix()):
        data = path.read_bytes()
        h.update(path.relative_to(root).as_posix().encode() + b"\0" + str(len(data)).encode() + b"\0" + data)
    return {"sha256": h.hexdigest(), "files": len(files)}


def file_sha256(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


# ---------------------------------------------------------------------------------- binaries

class Binaries:
    def __init__(self, build_dir: Path):
        self.build_dir = build_dir
        self.pov = Path(os.environ.get("BB_POV_BENCH") or build_dir / "bench" / f"blackbox_pov_bench{EXE}")
        self.inference = Path(os.environ.get("BB_INFERENCE_BENCH") or
                              build_dir / "bench" / f"blackbox_inference_bench{EXE}")
        self.chaos = Path(os.environ.get("BB_CHAOS") or build_dir / "src" / "chaos" / f"bb-chaos{EXE}")

    def missing(self) -> list[str]:
        return [str(p) for p in (self.pov, self.inference, self.chaos) if not p.is_file()]

    def hashes(self) -> dict[str, str]:
        return {p.name: file_sha256(p) for p in (self.pov, self.inference, self.chaos) if p.is_file()}


def build(build_dir: Path, log: Log) -> None:
    """Configures the release preset (when building ./build-release) and builds the drivers."""
    if build_dir.resolve() == (REPO / "build-release").resolve():
        log("configuring the release preset")
        subprocess.run(["cmake", "--preset", "release"], cwd=REPO, check=True, stdout=subprocess.DEVNULL)
    log(f"building benchmark drivers in {build_dir}")
    subprocess.run(["cmake", "--build", str(build_dir), "--target", "blackbox_pov_bench",
                    "blackbox_inference_bench", "blackbox_chaos_cli"], cwd=REPO, check=True)


# ---------------------------------------------------------------------------------- suites

def _run(cmd: list[str], timeout: float) -> subprocess.CompletedProcess:
    return subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=timeout)


def run_scaling(bins: Binaries, cfg: dict[str, Any], seed: int, workdir: Path, log: Log,
                errors: list[str]) -> list[dict[str, Any]]:
    rows = []
    for nodes in cfg["nodes"]:
        for clients in cfg["clients"]:
            log(f"scaling: {nodes} node(s), {clients} client(s), {cfg['seconds']} s, WAL {cfg['wal']}")
            proc = _run([str(bins.pov), "--suite", "scaling", "--nodes", str(nodes), "--clients", str(clients),
                         "--seconds", str(cfg["seconds"]), "--payload", str(cfg["payload"]), "--wal", cfg["wal"],
                         "--seed", str(seed), "--workdir", str(workdir)], timeout=120 + 4 * cfg["seconds"])
            found = parse_pov_lines(proc.stdout)
            if proc.returncode != 0 or not found:
                errors.append(f"scaling {nodes}x{clients}: exit {proc.returncode}: {proc.stderr.strip()[:300]}")
            rows += found
    return rows


def run_failover(bins: Binaries, cfg: dict[str, Any], seed: int, workdir: Path, log: Log,
                 errors: list[str]) -> list[dict[str, Any]]:
    log(f"recovery: {cfg['trials']} leader-kill trials on {cfg['nodes']} nodes, WAL {cfg['wal']}")
    proc = _run([str(bins.pov), "--suite", "failover", "--nodes", str(cfg["nodes"]), "--clients",
                 str(cfg["clients"]), "--trials", str(cfg["trials"]), "--seconds", str(cfg["seconds"]),
                 "--payload", str(cfg["payload"]), "--wal", cfg["wal"], "--seed", str(seed), "--workdir",
                 str(workdir)], timeout=120 + cfg["trials"] * (60 + 2 * cfg["seconds"]))
    rows = parse_pov_lines(proc.stdout)
    if proc.returncode not in (0, 2) or len(rows) != cfg["trials"]:
        errors.append(f"failover: exit {proc.returncode}, {len(rows)} trial(s): {proc.stderr.strip()[:300]}")
    return rows


def run_swim(bins: Binaries, cfg: dict[str, Any], seed: int, log: Log, errors: list[str]) -> list[dict[str, Any]]:
    log(f"recovery: {cfg['trials']} SWIM scheduler-failover trials")
    proc = _run([str(bins.pov), "--suite", "swim", "--trials", str(cfg["trials"]), "--seed", str(seed)],
                timeout=120 + 30 * cfg["trials"])
    rows = parse_pov_lines(proc.stdout)
    if proc.returncode not in (0, 2) or len(rows) != cfg["trials"]:
        errors.append(f"swim: exit {proc.returncode}, {len(rows)} trial(s): {proc.stderr.strip()[:300]}")
    return rows


def run_chaos(bins: Binaries, cfg: dict[str, Any], seed: int, log: Log, errors: list[str]) -> dict[str, Any]:
    from chaos.explore import check_determinism, sweep_profile
    from chaos.plan import generate
    from chaos.runner import Runner

    runner = Runner(binary=bins.chaos, timeout=600)
    out: dict[str, Any] = {"profiles": {}, "determinism": []}
    seeds = list(range(seed, seed + cfg["seeds"]))
    for name in cfg["profiles"]:
        log(f"recovery: bb-chaos '{name}' profile, {len(seeds)} seeds")
        try:
            report = sweep_profile(runner, name, seeds)
        except (RuntimeError, OSError, subprocess.TimeoutExpired) as e:
            errors.append(f"chaos {name}: {e}")
            continue
        stats = [v.result.stats for v in report.verdicts.values()]
        out["profiles"][name] = {
            "runs": len(report.verdicts),
            "failing_seeds": report.failing_seeds,
            "disagreements": report.disagreements,
            "violation_codes": sorted(set().union(*(v.cpp_codes | v.python_codes for v in report.verdicts.values()))),
            "settled": sum(1 for s in stats if s.get("settled")),
            "settle_ticks": [int(s.get("settle_ticks", 0)) for s in stats],
            "node_crashes": sum(int(s.get("node_crashes", 0)) for s in stats),
            "power_losses": sum(int(s.get("power_losses", 0)) for s in stats),
            "leaders_elected": sum(int(s.get("leaders_elected", 0)) for s in stats),
            "proposals": sum(int(s.get("proposals", 0)) for s in stats),
            "sagas_completed": sum(int(s.get("sagas_completed", 0)) for s in stats),
            "sagas_compensated": sum(int(s.get("sagas_compensated", 0)) for s in stats),
            "late_forwards_fenced": sum(int(s.get("late_forwards_fenced", 0)) for s in stats),
            "digests": {str(s): v.result.digest for s, v in report.verdicts.items()},
        }
        for s in seeds[: cfg["determinism_seeds"]]:
            d = check_determinism(runner, generate(s, name), runs=2)
            out["determinism"].append({"profile": name, "seed": s, "identical": d.identical, "digest": d.digests[0]})
    return out


def run_streaming(bins: Binaries, cfg: dict[str, Any], workdir: Path, log: Log, errors: list[str]) -> dict[str, Any]:
    log(f"streaming: dim {cfg['dim']} x {cfg['layers']} layers, {cfg['prompt']}+{cfg['generate']} tokens "
        "(naive / streamed / resident / resident-scalar)")
    model = workdir / f"pov-model-{cfg['dim']}x{cfg['layers']}.safetensors"
    cmd = [str(bins.inference), "--model", str(model)]
    for key in ("dim", "layers", "heads", "kv_heads", "ffn", "vocab", "context", "prompt", "generate"):
        cmd += ["--" + key.replace("_", "-"), str(cfg[key])]
    proc = _run(cmd, timeout=3600)
    modes = parse_result_lines(proc.stdout)
    if proc.returncode != 0 or len(modes) != 4:
        errors.append(f"streaming: exit {proc.returncode}, {len(modes)} mode(s): {proc.stderr.strip()[:300]}")
    params = re.search(r"([\d.]+)M params", proc.stdout)
    checkpoint = re.search(r"checkpoint: ([\d.]+) MiB", proc.stdout)
    return {
        "config": cfg,
        "params_m": float(params.group(1)) if params else 0.0,
        "checkpoint_mib": float(checkpoint.group(1)) if checkpoint else 0.0,
        "modes": modes,
        "identical_tokens": "greedy generations identical across modes: yes" in proc.stdout,
    }


def run_all(profile_name: str, build_dir: Path, *, skip_build: bool = False, log: Log = _default_log,
            command: str = "") -> dict[str, Any]:
    prof = load_profile(profile_name)
    if not skip_build:
        build(build_dir, log)
    bins = Binaries(build_dir)
    missing = bins.missing()
    if missing:
        raise FileNotFoundError("benchmark binaries not found: " + ", ".join(missing))
    seed = int(prof["seed"])
    started = _dt.datetime.now(_dt.timezone.utc)
    errors: list[str] = []
    results: dict[str, Any] = {
        "schema": SCHEMA,
        "profile": profile_name,
        "config": prof,
        "command": command,
        "started_at": started.replace(microsecond=0).isoformat(),
        "environment": environment(build_dir),
        "source": source_fingerprint(),
        "binaries": bins.hashes(),
    }
    with tempfile.TemporaryDirectory(prefix="bb-pov-") as tmp:
        work = Path(tmp)
        results["scaling"] = run_scaling(bins, prof["scaling"], seed, work, log, errors)
        results["failover"] = run_failover(bins, prof["failover"], seed, work, log, errors)
        results["swim"] = run_swim(bins, prof["swim"], seed, log, errors)
        results["chaos"] = run_chaos(bins, prof["chaos"], seed, log, errors)
        results["streaming"] = run_streaming(bins, prof["streaming"], work, log, errors)
    finished = _dt.datetime.now(_dt.timezone.utc)
    results["finished_at"] = finished.replace(microsecond=0).isoformat()
    results["duration_s"] = round((finished - started).total_seconds(), 1)
    results["errors"] = errors
    return results


def write_json(results: dict[str, Any], path: Path) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(results, indent=2, sort_keys=True) + "\n", encoding="utf-8", newline="\n")
