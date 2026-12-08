"""Reset the NSE demo to its starting state: wipe, load every day in data/nse/, create the users.

  1. blackbox nse reset   wipes data/nse-state/ and derives the demo keys and the three users
                          (analyst, intern, approver) from data/demo-secret.hex, which is created
                          once with random bytes and then reused - so credentials are never in git,
                          yet every reset reproduces the same ones
  2. blackbox nse load    loads every bhavcopy in data/nse/ with sectors from the NIFTY 500 list
  3. blackbox nse status  shows what was loaded

Both steps run on a fixed clock (the latest trade date, 15:30 IST), so ledger timestamps,
signed tree heads and credentials do not depend on when the reset runs: every run with the same
data and secret produces byte-identical state, and the script prints its SHA-256 to show it.

usage: python scripts/demo_reset.py [--blackbox PATH] [--data data/nse] [--state data/nse-state]
"""

from __future__ import annotations

import argparse
import hashlib
import pathlib
import re
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parents[1]
DAY = re.compile(r"BhavCopy_NSE_CM_0_0_0_(\d{4})(\d{2})(\d{2})_F_0000\.csv$|cm(\d{2})([A-Z]{3})(\d{4})bhav\.csv$")
MONTHS = {m: i + 1 for i, m in enumerate("JAN FEB MAR APR MAY JUN JUL AUG SEP OCT NOV DEC".split())}


def find_blackbox() -> pathlib.Path:
    """The release CLI if it is built and current (knows `nse`), else the dev build's."""
    for build in ("build-release", "build"):
        for name in ("blackbox.exe", "blackbox"):
            path = ROOT / build / "src" / "cli" / name
            if path.exists() and subprocess.run([str(path), "help", "nse"], capture_output=True).returncode == 0:
                return path
    sys.exit("no blackbox CLI with the 'nse' command; build it first (cmake --build build) or pass --blackbox")


def trade_dates(data: pathlib.Path) -> list[str]:
    dates = []
    for f in sorted(data.iterdir()):
        m = DAY.match(f.name)
        if not m:
            continue
        if m.group(1):
            dates.append(f"{m.group(1)}-{m.group(2)}-{m.group(3)}")
        else:
            dates.append(f"{m.group(6)}-{MONTHS[m.group(5)]:02d}-{m.group(4)}")
    return sorted(dates)


def run(cmd: list[str]) -> str:
    p = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace", cwd=ROOT)
    if p.returncode != 0:
        sys.stdout.write(p.stdout)
        sys.stderr.write(p.stderr)
        sys.exit(f"failed: {' '.join(cmd[:3])} ... (exit {p.returncode})")
    if p.stderr.strip():
        sys.stderr.write(p.stderr)
    return p.stdout


def state_digest(state: pathlib.Path) -> str:
    h = hashlib.sha256()
    for f in sorted(p for p in state.rglob("*") if p.is_file()):
        h.update(f.relative_to(state).as_posix().encode() + b"\0")
        h.update(f.read_bytes())
        h.update(b"\0")
    return h.hexdigest()


def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n", 1)[0])
    ap.add_argument("--blackbox", type=pathlib.Path)
    ap.add_argument("--data", type=pathlib.Path, default=ROOT / "data" / "nse")
    ap.add_argument("--state", type=pathlib.Path, default=ROOT / "data" / "nse-state")
    ap.add_argument("--secret-file", type=pathlib.Path, default=ROOT / "data" / "demo-secret.hex")
    args = ap.parse_args(argv)
    blackbox = str(args.blackbox or find_blackbox())

    if not args.data.is_dir():
        sys.exit(f"{args.data} does not exist; run scripts/fetch_nse.py first")
    dates = trade_dates(args.data)
    if not dates:
        sys.exit(f"no bhavcopy files in {args.data}; run scripts/fetch_nse.py first")
    as_of = f"{dates[-1]}T15:30:00+05:30"
    common = ["--state", str(args.state), "--at", as_of]

    print(f"NSE demo reset: {len(dates)} trading days {dates[0]}..{dates[-1]}, clock fixed at {as_of}")
    print(run([blackbox, "nse", "reset", *common, "--secret-file", str(args.secret_file)]), end="")
    print(run([blackbox, "nse", "load", *common, str(args.data)]), end="")
    print(run([blackbox, "nse", "status", "--state", str(args.state)]), end="")
    print(f"\nState digest (identical on every reset with the same data and secret):\n  sha256:{state_digest(args.state)}")
    print("\nTry:")
    print('  blackbox nse ask --user analyst "Which sectors fell most last week?"')
    print('  blackbox nse ask --user intern  "Total traded value by series"')
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
