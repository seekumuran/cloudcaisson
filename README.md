# CloudCaisson

CloudCaisson is a governed enterprise AI and data platform written from first principles in
strict C++20 (with Python tooling for model training, chaos exploration and benchmarking). It
combines a replicated control plane, a transactional SQL storage engine, a policy-enforced data
plane, a governed agentic runtime for language models and the inference engine that runs them,
with no runtime dependencies: storage layouts, wire framing, consensus, cryptography and
numerical kernels are implemented directly.


## Security and supply-chain assurance

CloudCaisson maintains a security engineering programme covering repository posture, secure
development, and release integrity.

- [Security policy](SECURITY.md) — private vulnerability reporting and coordinated disclosure.
- [Security assurance](docs/security/ASSURANCE.md) — implemented controls, verification evidence,
  known gaps, and release assurance criteria.
- [OpenSSF Scorecard workflow](.github/workflows/scorecard.yml) — scheduled and default-branch
  repository security posture analysis.
- [Dependabot configuration](.github/dependabot.yml) — automated GitHub Actions and Python
  dependency update pull requests.

The Scorecard workflow and repository controls are intended to provide measurable evidence of
security practices; they are not a certification or a claim that the project is vulnerability-free.
Release signing, SBOM generation, and build-provenance generation are implemented in the
tag-triggered release workflow. Do not describe a particular release as verified until a successful
tagged run has produced the assets and their signatures and attestations have been independently
verified. These controls are not a certification or a claim that the project is vulnerability-free.

## Release integrity

Version-tagged releases target **Windows 11 x86-64**, the supported CloudCaisson product
platform. [The release workflow](.github/workflows/release.yml) runs the Windows sanitizer test
suite, builds and smoke-tests a Windows CLI ZIP, generates an SPDX JSON source SBOM and SHA-256
checksums, signs the ZIP, SBOM, and checksum manifest with keyless Sigstore, and creates GitHub
build-provenance attestations for the ZIP and SBOM. Releases are created as drafts for maintainer
verification before publication.

The signing and provenance workflow is tag-triggered. Its end-to-end operation must be confirmed
by a successful tagged run; implementation in the workflow alone is not evidence that a release
has already been signed, attested, or published.

See [Release Verification](docs/security/RELEASE-VERIFICATION.md) for checksum, signature,
and provenance verification instructions and the current platform/assurance limitations.

## Components

| Area | Module | What it does |
| :--- | :--- | :--- |
| Contracts & CLI | `contracts`, `cli` | Strict JSON/YAML deployment contracts, topology planning, the `blackbox` control client |
| Wire | `wire` | CloudCaisson-RPC: framed, CRC32C-checked multiplexed streams over TCP |
| Control plane | `control`, `sched` | Raft (durable WAL, snapshots, membership changes) and SWIM membership; a constraint-based scheduler / orchestrator with failover |
| Storage | `storage` | Buffer pool, B+tree, MVCC transactions, WAL and recovery, LSM tree, SQL engine (parser, optimizer, executor), CDC, Parquet and Iceberg writers |
| Workflows | `saga`, `workflow` | Durable sagas with idempotency keys and deterministic replay; `ComputedMetricWorkflow` (ingest → validate → compute → store → audit), generic over any `Adapter` |
| Integration | `adapters` | Canonical data model and SAP / Oracle / Workday / Salesforce adapters; a generic `Adapter`/`Record` interface (`source.hpp`) that NSE and a from-scratch sensor-telemetry adapter both conform to, unmodified |
| Governance | `policy`, `nl2sql`, `hitl`, `ledger` | RBAC + ABAC on every RPC and SQL row; deterministic NL-to-SQL with row-level security and masking; Ed25519 human-in-the-loop approval gates; RFC 9162 Merkle audit ledger |
| AI runtime | `runtime`, `python/bb_lm` | safetensors, heterogeneous memory manager, double-buffered weight streaming, AVX2 kernels, paged KV cache, Llama-style transformer; byte-level BPE tokenizer, PyTorch model and trainer |
| Agents | `agent` | Governed agentic bridge: every model tool call mediated by identity, schema, policy, spend caps and signed approvals |
| Assurance | `chaos`, `redteam` | Deterministic partition / crash / power-loss simulator with independent checkers; adversarial red-team suite (prompt injection, NL-to-SQL exfiltration, unapproved transactions) |
| FinOps | `finops` | Exact CPU time, I/O bytes and token cost per enterprise transaction, priced to 10^-21 with unit-economics reports |

Details of every module are in [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md).

## Build and test

Requirements: CMake 3.25+, Ninja, a C++20 compiler and Python 3.10+ (PyTorch only for the
`bb_lm` model/training tests). **Windows 11 x86-64 is the supported product platform.**
The following CI matrix describes engineering/build-test environments; it does not expand the
supported product-platform commitment:

| Platform | Compiler | Presets run in CI |
| :--- | :--- | :--- |
| Windows | LLVM-MinGW (Clang, UCRT) | `dev` (ASan + UBSan) |
| Linux | Clang 21, GCC 14 | `dev` (ASan + UBSan); `tsan` (ThreadSanitizer, Clang) |
| macOS | Apple Clang | `dev` (ASan + UBSan) |

The presets are the same everywhere:

```sh
cmake --preset dev                 # Debug + AddressSanitizer + UndefinedBehaviorSanitizer -> ./build
cmake --build build -j
ctest --test-dir build -j 4 --output-on-failure

cmake --preset tsan                # Debug + ThreadSanitizer -> ./build-tsan (Linux / macOS only)
cmake --build build-tsan -j
ctest --test-dir build-tsan -j 4 --output-on-failure

cmake --preset release             # Release, no sanitizers -> ./build-release (benchmarks)
cmake --build build-release -j
```

**Linux** (Ubuntu 24.04 shown; any distribution with GCC 13+ or Clang 17+ works):

```sh
sudo apt-get install -y cmake ninja-build g++-14 python3
CXX=g++-14 cmake --preset dev      # or CXX=clang++ for Clang
cmake --build build -j && ctest --test-dir build -j "$(nproc)" --output-on-failure
```

On kernels with high mmap entropy (Ubuntu 24.04's 6.x kernels), sanitizer runtimes can fail at
start-up with "unexpected memory mapping"; `sudo sysctl vm.mmap_rnd_bits=28` fixes it.
On Linux, `SystemTelemetrySampler` reports NVIDIA VRAM when the driver's `libnvidia-ml.so.1`
is present (loaded at run time; nothing extra is needed to build).

**macOS** (Xcode command-line tools provide Apple Clang):

```sh
brew install cmake ninja python
cmake --preset dev
cmake --build build -j && ctest --test-dir build -j "$(sysctl -n hw.ncpu)" --output-on-failure
```

**Windows 11 x86-64 (supported product platform)**: install LLVM-MinGW (UCRT), CMake and Ninja
(e.g. with `winget`), then run the same preset commands from a shell with LLVM-MinGW's `bin`
on `PATH`. ThreadSanitizer is not available on Windows targets.

Linux and macOS instructions and CI jobs are retained as engineering/test environments only;
they are not supported CloudCaisson product deployment platforms. See
[Platform Support](docs/PLATFORM-SUPPORT.md) for the authoritative support policy.

GoogleTest and Google Benchmark are fetched at configure time (build-time only). Set
`BLACKBOX_DEPS_CACHE=<dir>` to keep their SHA-256-verified archives across clean builds.

**Python tooling** (`python/`): the tokenizer, chaos harness and PoV orchestrator need only the
standard library. Install the pinned extras for model training or a pytest runner:

```sh
pip install -e "python[train]"     # torch, numpy (bb_lm.model / bb_lm.train)
pip install -e "python[test]"      # pytest (the suites are unittest-based; CTest runs them too)
```

## NSE end-of-day demo

```sh
python scripts/fetch_nse.py        # last 5 trading days of the NSE CM bhavcopy -> data/nse/ (git-ignored)
python scripts/demo_reset.py       # reproducible state: users, load, audit ledger
blackbox nse ask --user intern "Total traded value by series"
```

Real NSE end-of-day data loaded through the SQL engine with CDC and the Merkle audit ledger,
asked in plain English under row-level security, masking and Ed25519-signed approvals. NSE data
is licensed by NSE Data & Analytics: local, private use only. See
[docs/NSE_DEMO.md](docs/NSE_DEMO.md).

## Two-source metrics demo

```sh
blackbox metrics demo \
  --bhavcopy examples/metrics-demo/bhavcopy.csv --dividends examples/metrics-demo/dividends.csv --symbol TCS \
  --sensor examples/metrics-demo/sensors.csv --sensor-metric temperature_c --lower 50 --upper 90
```

The same generic `ComputedMetricWorkflow` computes a dividend-yield metric from NSE bhavcopy
rows and an anomaly-count metric from an unrelated sensor-telemetry CSV, through one adapter
interface, one saga engine and one audit ledger — the concrete evidence that the "any kind of
data" pitch above isn't just marketing copy. `examples/metrics-demo/*` is sample data
(placeholder prices and dividends), not real NSE figures; see
[docs/ARCHITECTURE.md](docs/ARCHITECTURE.md#generic-ingestion-day-1-2026-12-09) for the design
and what's still domain-specific.

## Benchmarks

```sh
make pov-benchmark                 # Linux / macOS
mingw32-make pov-benchmark         # Windows (LLVM-MinGW)
```

One command builds the release binaries and runs single-node vs multi-node scaling, leader and
node failover (RTO / RPO), the chaos-simulator sweep and the weight-streaming benchmark, then
writes [docs/BENCHMARKS.md](docs/BENCHMARKS.md) and the raw
[docs/benchmarks/pov-results.json](docs/benchmarks/pov-results.json).

## Naming

The product is CloudCaisson. Internal identifiers keep their original short forms for source and
data compatibility: the C++ namespace `blackbox` and include prefix `blackbox/`, CMake targets
`blackbox::*` and options `BLACKBOX_*`, module and binary names `bb-*`, and the versioned
cryptographic domain-separation strings (`BLACKBOX-HITL-*-v1`, `BLACKBOX-LEDGER-STH-v1`), which
are part of every signature and hash already issued.

## Status

Every module below was exercised with a real command and real captured output, not just
`ctest` passing — the per-module detail (exact commands, exact output) is in
[docs/ARCHITECTURE.md](docs/ARCHITECTURE.md#whole-system-verification-2026-12-10).

| Module | Verified how | Result |
| :--- | :--- | :--- |
| Adapters / generic ingestion | NSE + sensor-telemetry adapters, both through one `Adapter` interface | ✅ real output, no gaps |
| Governance (policy/nl2sql/hitl/ledger) | Full NSE flow: role-based masking, HITL unmask round trip, audit ledger | ✅ real output, no gaps |
| Workflows (`ComputedMetricWorkflow`) | Dividend-yield + anomaly-count metrics, same pipeline, two data sources | ✅ real output, no gaps |
| Control plane (Raft/SWIM/scheduler) | `make pov-benchmark`, diffed against the 2026-12-06 run | ✅ correctness identical (0 writes lost over 10 failovers); timing noisy run-to-run but same ballpark |
| Assurance (chaos) | `bb-chaos` on real fault plans, plus a negative control (`--bug lying_fsync`) that the checker correctly catches | ✅ real output, including proof the safety checker isn't a rubber stamp |
| Assurance (red-team) | `bb-redteam` against the full adversarial corpus | ✅ 147/147 attacks rejected, 12/12 controls permitted |
| Contracts & CLI | `blackbox plan/inspect/validate` against `examples/deployment/`, including deliberately broken input | ✅ real output, correct failure modes |
| FinOps | `bb-finops prices/price/demo`; demo rerun on the Release build | ✅ release build, 6 turns × 2 tenants: ≈ 0.0019 USD/turn, 0.00395 USD total, ~17 s wall (the earlier ASan/UBSan debug figures, ~3× higher and 7 min, are not representative) |
| Agents | Searched for a standalone entry point | No demo exists; only exercised indirectly (synthetic model via FinOps, real adversarial traffic via red-team) and otherwise unit-tested only — stated plainly rather than padded |
| AI runtime (inference engine) | Exercised indirectly via FinOps/red-team against a synthetic checkpoint | Plumbing verified; no standalone real-model inference run yet |


## Engineering rules

See the [Principles](docs/ARCHITECTURE.md#principles): no stubs, strict warnings as errors, sanitizers on every test,
verify (build + full test suite) before done, and no wrappers around third-party engines.

## License

CloudCaisson is licensed under the [Apache License, Version 2.0](LICENSE). See [NOTICE](NOTICE).
