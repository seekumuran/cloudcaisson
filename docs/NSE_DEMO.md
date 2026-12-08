# NSE end-of-day demo

CloudCaisson running on real National Stock Exchange of India end-of-day data: the bhavcopy is
parsed into exact INR values, loaded through the SQL engine with change events and an audit
trail, and queried in plain English under row-level security, column masking and
human-in-the-loop approvals.

> **Licensing.** NSE market data is licensed by NSE Data & Analytics. Use it only locally for a
> private demo. Downloaded files (`data/nse/`), demo state (`data/nse-state/`), the demo
> secret (`data/demo-secret.hex`) and `recordings/` are git-ignored and must never be committed.
> Nothing here listens on a network port. Every screen and answer that shows NSE data carries
> "Source: NSE end-of-day bhavcopy".

## Run it

```sh
cmake --build build                      # or build-release for faster loads
python scripts/fetch_nse.py              # last 5 trading days + NIFTY 500 sectors -> data/nse/
python scripts/demo_reset.py             # wipe, create users, load every day (prints credentials)

blackbox nse ask --user analyst "Which sectors fell most last week?"
blackbox nse ask --user intern  "Total traded value by series"
```

`blackbox` is `build/src/cli/blackbox` (`.exe` on Windows). `--user` is a demo convenience that
looks up that user's credential in `data/nse-state/users.json`; `--token <credential>` presents
one explicitly. Either way the token's HMAC signature and validity window are verified before
anything runs.

### Downloads

`scripts/fetch_nse.py` uses the official archive locations (checked 2026-12-08):

| File | URL |
|---|---|
| CM bhavcopy, UDiFF (one per trading day, zipped) | `https://nsearchives.nseindia.com/content/cm/BhavCopy_NSE_CM_0_0_0_<YYYYMMDD>_F_0000.csv.zip` |
| NIFTY 500 constituents (Industry = sector) | `https://nsearchives.nseindia.com/content/indices/ind_nifty500list.csv` (fallback: `niftyindices.com/IndexConstituent/ind_nifty500list.csv`) |

It walks back from today (India time), skips weekends, treats a missing file as a holiday,
spaces requests (1.5 s), retries with backoff, unzips and checks each header. If NSE ever blocks
automated downloads, it prints which files to save by hand into `data/nse/`.

### Reproducible state

`demo_reset.py` runs `blackbox nse reset` and `blackbox nse load` with the clock fixed at the
latest trade date, 15:30 IST. All keys (credential HMAC key, ledger and approver Ed25519 seeds)
derive from `data/demo-secret.hex`, created once with random bytes. The same data and secret
therefore give byte-identical state on every run; the script prints its SHA-256 to show it.

## What is where

| Piece | Code |
|---|---|
| Bhavcopy parser (UDiFF + legacy `cm<DD><MON><YYYY>bhav.csv`, header-driven), sector join, validation | `src/adapters/nse/bhavcopy.cpp`, `include/blackbox/adapters/nse.hpp` |
| Loader, users, questions, approvals | `src/adapters/nse/platform.cpp`, `include/blackbox/adapters/nse_platform.hpp` |
| CLI `blackbox nse reset/load/ask/request-unmask/approve/audit/status/users` | `src/cli/nse.cpp` |
| Constant-valued row filters (`series = 'EQ'`) | `RowFilterSource::constant` in bb-nl2sql |
| Tests (synthetic fixtures only) | `tests/adapters/nse_test.cpp`, `tests/adapters/fixtures/nse/` |

### Tables

- `nse_eq` - one row per (trade_date, symbol, series): ISIN, sector, open/high/low/close/last/
  previous close as `DECIMAL(18,2)` rupees, volume, traded value, number of trades.
- `nse_daily_change` - close vs previous close per row: `price_change` and `change_pct`
  (`DECIMAL(18,4)`, computed exactly from paise, rounded half away from zero).
- `nse_loads` - one row per loaded day: source file, layout, row count, content digest.

### Loading

`blackbox nse load <file-or-folder>...` parses each file and validates every row (prices
non-negative and exact in paise, high >= low, close within [low, high], non-negative volume,
value and trades, one trade date per file, no duplicate symbol+series). A bad row becomes an
issue at `<file>:<line>:<column>` and is skipped. A day whose canonical content digest is
already loaded changes nothing; a changed day is replaced in one transaction. Each effective
load appends change events to `cdc.jsonl` (after commit, numbered) and the ledger entry
`bhavcopy loaded <date>`.

## Users and policy

| User | Sees | Can |
|---|---|---|
| analyst | every row and column | ask |
| intern | series EQ only (row-level security); `traded_value` and `trades` masked (`[masked]`) | ask, request an unmasked answer |
| approver | every row and column | sign HITL approvals (Ed25519) |

Masking and row filters are injected into the SQL itself (the secured derived table in the
generated SQL), and every answer states them. Unknown roles get the intern's view (fail closed).

**One-time unmask:** the intern files `blackbox nse request-unmask --user intern "<question>"`;
the approver signs with `blackbox nse approve --user approver <request-id>` (the intern cannot
approve their own request); the intern then runs `ask --approval <request-id>` with exactly that
question once. Replays, other questions and other users are refused.

## Questions

The demo's question shapes map onto structured nl2sql intents; anything else goes through the
general nl2sql grammar. Every answer returns the generated SQL and its parameters.

| Question | Meaning |
|---|---|
| Which sectors fell most last week? | average daily % change by sector over the 7 calendar days to the latest trade date, most negative first (`rose most` reverses it; `in the last N days` changes the window) |
| Top 5 gainers on 2026-12-04 | largest % change that day (`losers` reverses; no date = latest day) |
| Which stocks traded more than 1 crore shares? | rows with volume above 10,000,000 (`lakh`, `million`, `thousand` also work) |
| Show RELIANCE closing price for the last 5 days | the 5 most recent trading days' closes |
| Total traded value by series | sum of traded value per series (`turnover`, `volume`, `trades`; `by sector`) |

Mutations ("delete all stocks") are refused by bb-nl2sql. Every question, answered or refused,
is appended to the Merkle audit ledger as `query.run` with the decision, the roles, the
generated SQL and the signer (the credential key, plus the approver for an unmasked answer).
`blackbox nse audit` lists the entries and verifies the ledger.
