"""Download the last N trading days of the NSE Capital Market bhavcopy (UDiFF) into data/nse/.

NSE market data is licensed by NSE Data & Analytics. These files are for a private, local demo
only: data/nse/ is git-ignored, and nothing here serves them on a network interface.

Sources (checked 2026-12-08):
  bhavcopy      https://nsearchives.nseindia.com/content/cm/BhavCopy_NSE_CM_0_0_0_<YYYYMMDD>_F_0000.csv.zip
                (one zipped CSV per trading day; 404 on weekends and exchange holidays)
  constituents  https://nsearchives.nseindia.com/content/indices/ind_nifty500list.csv
                (NIFTY 500: Company Name, Industry, Symbol, Series, ISIN Code), with
                https://www.niftyindices.com/IndexConstituent/ind_nifty500list.csv as a fallback

Walks back from --end (default: today in India) one calendar day at a time, skipping weekends;
a day whose file does not exist (a holiday, or today before publication) is skipped and the
walk moves to the previous day. Requests are spaced by --delay seconds and retried with
backoff on network errors and 5xx/429 answers. Each CSV is unzipped and its header checked
before it is kept; days already on disk are not downloaded again.

usage: python scripts/fetch_nse.py [--days 5] [--end YYYY-MM-DD] [--out data/nse] [--delay 1.5]
Exit status: 0 when all requested days and the constituents list are present, 1 otherwise.
"""

from __future__ import annotations

import argparse
import datetime as dt
import io
import pathlib
import sys
import time
import urllib.error
import urllib.request
import zipfile

BHAVCOPY_URL = "https://nsearchives.nseindia.com/content/cm/BhavCopy_NSE_CM_0_0_0_{ymd}_F_0000.csv.zip"
CONSTITUENT_URLS = (
    "https://nsearchives.nseindia.com/content/indices/ind_nifty500list.csv",
    "https://www.niftyindices.com/IndexConstituent/ind_nifty500list.csv",
)
CONSTITUENTS_FILE = "ind_nifty500list.csv"
HEADERS = {
    "User-Agent": ("Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
                   "(KHTML, like Gecko) Chrome/131.0 Safari/537.36"),
    "Accept": "*/*",
    "Accept-Language": "en-US,en;q=0.9",
    "Referer": "https://www.nseindia.com/",
}
# The columns src/adapters/nse/bhavcopy.cpp needs from a UDiFF CM file.
UDIFF_REQUIRED = ("TradDt", "TckrSymb", "SctySrs", "ISIN", "OpnPric", "HghPric", "LwPric", "ClsPric",
                  "LastPric", "PrvsClsgPric", "TtlTradgVol", "TtlTrfVal", "TtlNbOfTxsExctd")
CONSTITUENTS_REQUIRED = ("Company Name", "Industry", "Symbol", "Series", "ISIN Code")
IST = dt.timezone(dt.timedelta(hours=5, minutes=30))
MAX_LOOKBACK_DAYS = 30


class NotFound(Exception):
    pass


def fetch(url: str, delay: float, attempts: int = 4) -> bytes:
    """GET with retries; NotFound for a 404 (no file for that day)."""
    last: Exception | None = None
    for attempt in range(attempts):
        time.sleep(delay * (2 ** attempt) if attempt else delay)
        try:
            with urllib.request.urlopen(urllib.request.Request(url, headers=HEADERS), timeout=60) as r:
                return r.read()
        except urllib.error.HTTPError as e:
            if e.code == 404:
                raise NotFound(url) from e
            if e.code in (403, 401):
                raise RuntimeError(f"{url}: HTTP {e.code} (NSE refused the automated download)") from e
            last = e
        except (urllib.error.URLError, TimeoutError, ConnectionError) as e:
            last = e
    raise RuntimeError(f"{url}: giving up after {attempts} attempts ({last})")


def header_of(text: str) -> list[str]:
    first = text.lstrip("﻿").split("\n", 1)[0].rstrip("\r")
    return [c.strip() for c in first.split(",")]


def check_header(name: str, text: str, required: tuple[str, ...]) -> None:
    missing = [c for c in required if c not in header_of(text)]
    if missing:
        raise RuntimeError(f"{name}: unexpected layout, missing columns {', '.join(missing)}")


def fetch_day(day: dt.date, out: pathlib.Path, delay: float) -> pathlib.Path | None:
    name = f"BhavCopy_NSE_CM_0_0_0_{day:%Y%m%d}_F_0000.csv"
    target = out / name
    if target.exists():
        check_header(name, target.read_text(encoding="utf-8"), UDIFF_REQUIRED)
        print(f"  {day}  already present")
        return target
    try:
        blob = fetch(BHAVCOPY_URL.format(ymd=f"{day:%Y%m%d}"), delay)
    except NotFound:
        print(f"  {day}  no file (holiday or not yet published)")
        return None
    with zipfile.ZipFile(io.BytesIO(blob)) as z:
        members = [m for m in z.namelist() if m.lower().endswith(".csv")]
        if len(members) != 1:
            raise RuntimeError(f"{day}: expected one CSV in the archive, found {members}")
        text = z.read(members[0]).decode("utf-8")
    check_header(name, text, UDIFF_REQUIRED)
    tmp = target.with_suffix(".part")
    tmp.write_text(text, encoding="utf-8", newline="")
    tmp.replace(target)
    print(f"  {day}  {target.name} ({text.count(chr(10)) - 1} rows)")
    return target


def fetch_constituents(out: pathlib.Path, delay: float) -> pathlib.Path:
    target = out / CONSTITUENTS_FILE
    if target.exists():
        check_header(CONSTITUENTS_FILE, target.read_text(encoding="utf-8-sig"), CONSTITUENTS_REQUIRED)
        print(f"  constituents already present ({CONSTITUENTS_FILE})")
        return target
    errors = []
    for url in CONSTITUENT_URLS:
        try:
            text = fetch(url, delay).decode("utf-8-sig")
            check_header(CONSTITUENTS_FILE, text, CONSTITUENTS_REQUIRED)
        except (NotFound, RuntimeError, UnicodeDecodeError) as e:
            errors.append(f"{url}: {e}")
            continue
        target.write_text(text, encoding="utf-8", newline="")
        print(f"  constituents {CONSTITUENTS_FILE} ({text.count(chr(10)) - 1} rows) from {url}")
        return target
    raise RuntimeError("constituents list unavailable:\n    " + "\n    ".join(errors))


def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n", 1)[0])
    ap.add_argument("--days", type=int, default=5)
    ap.add_argument("--end", type=dt.date.fromisoformat, default=dt.datetime.now(IST).date())
    ap.add_argument("--out", type=pathlib.Path, default=pathlib.Path(__file__).resolve().parents[1] / "data" / "nse")
    ap.add_argument("--delay", type=float, default=1.5, help="seconds between requests")
    args = ap.parse_args(argv)
    args.out.mkdir(parents=True, exist_ok=True)

    print(f"NSE CM bhavcopy -> {args.out}  (Source: NSE end-of-day bhavcopy; local demo use only)")
    got: list[pathlib.Path] = []
    failures: list[str] = []
    day = args.end
    for _ in range(MAX_LOOKBACK_DAYS):
        if len(got) == args.days:
            break
        if day.weekday() < 5:
            try:
                path = fetch_day(day, args.out, args.delay)
                if path is not None:
                    got.append(path)
            except RuntimeError as e:
                failures.append(str(e))
                print(f"  {day}  FAILED: {e}")
        day -= dt.timedelta(days=1)
    try:
        fetch_constituents(args.out, args.delay)
    except RuntimeError as e:
        failures.append(str(e))
        print(f"  FAILED: {e}")

    if len(got) < args.days or failures:
        print(f"\nGot {len(got)} of {args.days} trading days.")
        print("If NSE blocks automated downloads, fetch these by hand in a browser and save them,")
        print(f"unzipped, into {args.out}:")
        print("  https://www.nseindia.com/all-reports  ->  CM - Bhavcopy (UDiFF), one file per day")
        print("    (" + BHAVCOPY_URL.format(ymd="YYYYMMDD") + ")")
        print("  " + CONSTITUENT_URLS[1])
        return 1
    print(f"\nOK: {len(got)} trading days ({got[-1].name[22:30]}..{got[0].name[22:30]}) and the constituents list.")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
