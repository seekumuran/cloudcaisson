# CloudCaisson

CloudCaisson is a governed enterprise AI and data platform written from first principles in
strict C++20 (with Python tooling for model training, chaos exploration and benchmarking). It
combines a replicated control plane, a transactional SQL storage engine, a policy-enforced data
plane, a governed agentic runtime for language models and the inference engine that runs them,
with no runtime dependencies: storage layouts, wire framing, consensus, cryptography and
numerical kernels are implemented directly.

## Components

| Area | Module | What it does |
| :--- | :--- | :--- |
| Contracts & CLI | `contracts`, `cli` | Strict JSON/YAML deployment contracts, topology planning, the `blackbox` control client |
| Wire | `wire` | CloudCaisson-RPC: framed, CRC32C-checked multiplexed streams over TCP |
| Control plane | `control`, `sched` | Raft (durable WAL, snapshots, membership changes) and SWIM membership; a constraint-based scheduler / orchestrator with failover |
| Storage | `storage` | Buffer pool, B+tree, MVCC transactions, WAL and recovery, LSM tree, SQL engine (parser, optimizer, executor), CDC, Parquet and Iceberg writers |
| Workflows | `saga` | Durable sagas with idempotency keys and deterministic replay |
| Integration | `adapters` | Canonical data model and SAP / Oracle / Workday / Salesforce adapters |
| Governance | `policy`, `nl2sql`, `hitl`, `ledger` | RBAC + ABAC on every RPC and SQL row; deterministic NL-to-SQL with row-level security and masking; Ed25519 human-in-the-loop approval gates; RFC 9162 Merkle audit ledger |
| AI runtime | `runtime`, `python/bb_lm` | safetensors, heterogeneous memory manager, double-buffered weight streaming, AVX2 kernels, paged KV cache, Llama-style transformer; byte-level BPE tokenizer, PyTorch model and trainer |
| Agents | `agent` | Governed agentic bridge: every model tool call mediated by identity, schema, policy, spend caps and signed approvals |
| Assurance | `chaos`, `redteam` | Deterministic partition / crash / power-loss simulator with independent checkers; adversarial red-team suite (prompt injection, NL-to-SQL exfiltration, unapproved transactions) |
| FinOps | `finops` | Exact CPU time, I/O bytes and token cost per enterprise transaction, priced to 10^-21 with unit-economics reports |

Details of every module are in [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md).

## Build and test

Requirements: CMake 3.25+, Ninja, a C++20 compiler and Python 3.10+ (PyTorch only for the
`bb_lm` model/training tests). Supported and tested in CI on every push:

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

**Windows**: install LLVM-MinGW (UCRT), CMake and Ninja (e.g. with `winget`), then run the same
preset commands from any shell with LLVM-MinGW's `bin` on `PATH`. ThreadSanitizer is not
available on Windows targets.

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

## Engineering rules

See [CLAUDE.md](CLAUDE.md): no stubs, strict warnings as errors, sanitizers on every test,
verify (build + full test suite) before done, and no wrappers around third-party engines.

## License

CloudCaisson is licensed under the [Apache License, Version 2.0](LICENSE). See [NOTICE](NOTICE).
