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

Requirements: CMake 3.25+, Ninja, a C++20 compiler (Clang or GCC; the project is developed with
LLVM-MinGW on Windows), Python 3.10+ (PyTorch only for the `bb_lm` model/training tests).

```sh
cmake --preset dev                 # Debug + AddressSanitizer + UndefinedBehaviorSanitizer -> ./build
cmake --build build -j
ctest --test-dir build -j 4 --output-on-failure

cmake --preset release             # Release, no sanitizers -> ./build-release (benchmarks)
cmake --build build-release -j
```

GoogleTest and Google Benchmark are fetched at configure time (build-time only).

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

See [CLAUDE.md.txt](CLAUDE.md.txt): no stubs, strict warnings as errors, sanitizers on every test,
verify (build + full test suite) before done, and no wrappers around third-party engines.
