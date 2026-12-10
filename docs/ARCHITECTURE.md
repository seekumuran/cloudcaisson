# CloudCaisson Architecture

## Principles

These come from the project rules in `CLAUDE.md` and override convenience:

1. **No stubs.** Every function that is merged is complete. Empty directories are
   placeholders for future modules. There are no placeholder functions.
2. **Strict C++20.** All first-party code compiles cleanly under `-Wall -Wextra
   -Wpedantic -Werror` plus the extended set in `cmake/BlackboxWarnings.cmake`.
3. **Sanitizers on.** Every test runs under ASan + UBSan. Concurrency modules
   must also pass under TSan (Linux/macOS).
4. **Verify before done.** `cmake --build build -j` and
   `ctest --test-dir build --output-on-failure` must both pass.
5. **No wrappers.** CloudCaisson does not wrap SQLite, RocksDB, gRPC, or HuggingFace
   Transformers. On-disk byte layouts, wire framing, and numerical kernels are
   implemented directly. The library has **zero runtime dependencies**.
   GoogleTest and Google Benchmark are build-time tooling only.

## Repository layout

```
CloudCaisson/
├── CMakeLists.txt            top-level project, options, subdirectories
├── CMakePresets.json         dev (ASan+UBSan), tsan, release presets
├── cmake/
│   ├── BlackboxWarnings.cmake      blackbox::warnings interface target
│   ├── BlackboxSanitizers.cmake    global sanitizer flags
│   ├── BlackboxDependencies.cmake  FetchContent: GoogleTest, Google Benchmark
│   └── version.hpp.in              → build/generated/include/blackbox/version.hpp
├── include/blackbox/         public headers (the API surface)
│   ├── cli/
│   ├── contracts/
│   ├── core/
│   ├── storage/
│   ├── net/
│   ├── ml/
│   └── wire/
├── src/                      implementation, mirrors include/blackbox/
│   ├── cli/                  bb-cli library + the `blackbox` executable
│   ├── contracts/            bb-contracts (its own static library)
│   ├── control/              bb-control: Raft consensus, SWIM gossip (its own static library)
│   ├── sched/                bb-sched: placement and failover scheduling (its own static library)
│   ├── saga/                 bb-saga: event-sourced durable saga workflow engine (its own static library)
│   ├── adapters/             bb-adapters: canonical data model + SAP/Oracle/Workday/Salesforce adapters
│   ├── agent/                bb-agent: governed agentic runtime bridge (model ↔ policy / storage / nl2sql / hitl)
│   ├── core/
│   ├── storage/
│   ├── net/
│   └── ml/
├── examples/deployment/      sample topology + contracts (also a test fixture)
├── tests/                    GoogleTest suites (blackbox_add_test)
├── bench/                    Google Benchmark suites (blackbox_add_benchmark)
├── python/bb_lm/             Python LM tooling: tokenizer/ (stdlib BPE), model/ + train/ (PyTorch), safetensors.py
├── python/tests/             unittest suites, registered with CTest (label: python)
└── docs/
```

## Modules

The module boundaries follow the "no wrappers" rule. Each module owns one class
of functionality that would otherwise come from an external library.

| Module    | Responsibility                                                         | Replaces            | May depend on       |
|-----------|------------------------------------------------------------------------|---------------------|---------------------|
| `cli`     | `blackbox` command-line client: validate, plan, inspect | — | `contracts` |
| `wire`    | CloudCaisson-RPC binary framing: 24-byte header, CRC-32C, zero-copy slices | gRPC/HTTP2 framing | std only |
| `contracts` | Declarative Service Contracts and Topologies: JSON/YAML parsing, schema validation, dependency resolution, diagnostics | YAML/JSON libraries | std only |
| `control` | Control plane: Raft consensus (core, WAL, RaftServer) and SWIM gossip failure detection with node telemetry (core, SwimServer), on CloudCaisson-RPC | etcd/raft, hashicorp/memberlist | `storage` (FileSystem), `wire` (transport, CRC-32C) |
| `sched`   | Multi-dimensional bin-packing and affinity scheduler for Service Contracts; SWIM-driven failover | Kubernetes scheduler, Nomad | `contracts`, `control` |
| `adapters` | Canonical Enterprise Data Model and bi-directional anti-corruption adapters (SAP S/4HANA OData+IDoc, Oracle Fusion REST+FBDI, Workday SOAP, Salesforce REST+CDC) emitting unified events | MuleSoft/Boomi mappings, vendor SDKs, XML/CSV libraries | `contracts` (JSON parser), `saga` (SHA-256), `wire` (CRC-32C) |
| `policy`  | Centralized RBAC + ABAC policy engine: signed credentials, role hierarchy, rules with conditions, tenant isolation, sensitivity, approval limits and dual control, hash-chained audit; enforced on every RPC and every SQL statement, row read and row write | OPA/Cedar, Postgres RLS, API-gateway authz | `storage` (SQL access-control hook), `contracts` (JSON parser), `saga` (SHA-256/HMAC), `wire` (RPC transport) |
| `nl2sql`  | Deterministic natural-language-to-SQL compiler: question / intent JSON -> catalog-checked IR -> SELECT AST with injected RLS and dynamic masking; mutations blocked | LLM text-to-SQL, Snowflake/BigQuery row access & masking policies | `storage` (SQL AST, parser, binder, catalog), `contracts` (JSON parser), `saga` (SHA-256) |
| `hitl`    | Human-in-the-loop cryptographic approval gates: Ed25519-signed quorum approvals, durable tamper-evident log, suspension of saga steps and AI tool calls until signed off | Approval workflows in ticketing / PAM tools, cloud KMS signing | `saga` (suspension, SHA-256), `storage` (FileSystem), `policy` (decimals, globs), `contracts` (JSON) |
| `ledger`  | Append-only SHA-256 Merkle-tree audit ledger (RFC 9162): inclusion and consistency proofs, Ed25519-signed tree heads, tamper-evident log, consistency-checking monitor, sinks for requests, policy decisions, SQL, workflows and approvals | Certificate Transparency logs, Amazon QLDB, Trillian | `hitl` (Ed25519), `policy`, `saga`, `storage` (FileSystem, SQL hook), `wire` (CRC-32C) |
| `saga`    | Event-sourced durable saga workflows: multi-step state machines, exponential-backoff retries, checkpoints, compensating transactions | Temporal, AWS Step Functions | `storage` (FileSystem), `wire` (CRC-32C) |
| `core`    | Shared vocabulary: error/result types, byte buffers, endian & varint codecs, checksums, allocators | —                   | std only            |
| `storage` | Persistent storage: page/record byte layouts, log-structured or B-tree engines, WAL, recovery | SQLite, RocksDB     | `core`              |
| `net`     | Transport and RPC: message framing, serialization, connection handling | gRPC                | `core`              |
| `ml`      | Tensor storage and numerical kernels, model weight loading, inference math | HF Transformers     | `core`, `storage`*  |

\* Only for reading weight files through `storage` byte-layout primitives.

Dependency rules:

- Dependencies point downward only, toward `core`. Modules may not form cycles.
- `core` depends on nothing but the standard library.
- Public headers in `include/blackbox/<module>/` may include only `core` and
  their own module. Implementation details stay in `src/<module>/`.

## bb-contracts

`blackbox::contracts` (library file `libbb-contracts.a`) turns a Service Contract
document into a typed `ServiceContract`. The contract declares CPU, RAM, VRAM,
NVMe volumes, network identity, health probes and failover policy. Entry points
are in `include/blackbox/contracts/contract.hpp`: `parse_contract`,
`load_contract` and `validate_contract`.

```
text ──► parse_json / parse_yaml ──► Node tree ──► ContractValidator ──► ServiceContract
          (syntax layer, stops at      (every node      (schema layer, collects
           the first error)             has line:col)    every error)
```

**Syntax layer** (`json_parser.cpp`, `yaml_parser.cpp`). Both parsers are
hand-written and build the same located `Node` tree.

- **JSON** follows RFC 8259 strictly. It rejects comments, trailing commas,
  duplicate keys, lone surrogates and integers that overflow `int64`.
- **YAML** supports a documented subset of YAML 1.2 using the core schema, so
  `no` stays a string. Supported: block and flow collections, every scalar
  style, and `|` / `>` block scalars with chomping and indentation indicators.
  Anchors, aliases, tags, directives, `?` keys, `<<` merge keys and multiple
  documents in one stream are rejected with `unsupported-feature`. Tab
  indentation and duplicate keys are errors.
- Both parsers check UTF-8 validity and enforce a nesting limit of
  `kMaxNestingDepth` (128). The limit bounds recursion depth on hostile input.

**Schema layer** (`contract.cpp`).

- Unknown fields are errors. The diagnostic includes a "did you mean" hint
  based on edit distance, or lists the allowed fields.
- Values are strongly typed:
  - Byte sizes: `16GiB`, or `1.5TiB` when the result is a whole number of bytes.
  - CPU: `2`, `0.5` or `500m`.
  - Durations: `1m30s`. A bare number is rejected because it has no unit.
  - Also IPv4/IPv6 CIDR addresses, RFC 1123 hostnames, and absolute mount paths.
- Cross-field rules:
  - Port names and port/protocol pairs must be unique.
  - A probe's port, given by name or number, must refer to a declared TCP port.
  - A probe's timeout must not exceed its period.
  - Liveness probes must use `successThreshold` 1.
  - The `standby` strategy requires a `standby` section, and a `standby`
    section requires that strategy.
  - Settings that have no effect produce warnings (`ineffective-setting`).

**Deployment resolution** (`resolution.hpp`, `dependency_graph.hpp`).
`resolve_dependencies(contracts)` works on a whole deployment. Every contract may
declare `spec.dependencies`, either as a bare service name or as
`{service, optional}`. The steps:

1. **Node numbering.** Services become graph nodes numbered in name order, so
   every result is independent of the order in which contracts are supplied.
2. **Cycle detection.** Tarjan's SCC algorithm finds circular dependencies. A
   component is a cycle if it has more than one member or a self-loop. Each
   cycle produces one `E0110 dependency-cycle` error showing the shortest
   concrete cycle (found by BFS), e.g. `a -> b -> a`. Services that depend on a
   cycle are reported as *blocked*.
3. **Start order.** Kahn's algorithm with a min-heap gives the start order. It
   is the lexicographically smallest valid order, and each service's *wave* is
   the length of its longest dependency chain. Services in the same wave can
   start concurrently.
4. **Resource envelopes.** Each service gets an `own` envelope (CPU, memory,
   total VRAM, GPUs, NVMe) and a `closure` envelope covering itself plus all
   transitive dependencies, each counted once even across diamonds. Waves carry
   per-wave and cumulative envelopes.
5. **Bin packing.** `pack_services(resolution, node_capacity)` packs services
   onto identical nodes with multi-dimensional First-Fit Decreasing, sorting by
   dominant share and then by name. It reports a lower bound on the node count,
   and raises `E0111 resource-exceeds-capacity` for any service that cannot fit
   on an empty node.

All graph algorithms are iterative, so a 200k-node chain cannot overflow the
stack. Ordering and cycle detection are O((V+E) log V). Closure envelopes are
O(V·(V+E)) time and O(V+E) memory: about 150 ms for 4096 services in Release.
Resolver diagnostics use the path form `<service>/<schema path>`, for example
`api/spec.dependencies[0]`, and their locations refer to that service's own
contract source.

**Topologies** (`topology.hpp`). A `kind: Topology` document lists contract files
or directories, with paths relative to the topology file. It also declares the
per-node capacity (`cpu`, `memory`, and optionally `vram`, `gpus`, `nvme`) and
an optional `count` of available nodes. `load_deployment()` expands directories
(non-recursively, `*.yaml`/`*.yml`/`*.json` in sorted order) and loads each
contract once. Errors for missing paths point at the offending
`spec.contracts[i]` entry.

**Shared schema machinery** (`src/contracts/schema_support.hpp`, internal).
Both validators inherit from `SchemaContext`, which provides the typed readers
(strings, integer ranges, byte sizes, durations, CPU quantities, DNS labels,
enums), and use `MappingReader` for unknown-field detection. Contracts and
topologies therefore produce identical diagnostics for the same mistakes.

**Diagnostics** (`diagnostic.hpp`). Codes are stable (`E0001`–`E0006` for
input and syntax, `E0101`–`E0111` for schema and deployment resolution). Each diagnostic carries a dotted
path (`spec.network.ports[1].port`) and a line and column counted in code
points. `format_diagnostic` renders them compiler-style with the source line
and a caret.

## bb-wire

`blackbox::wire` (library file `libbb-wire.a`) implements the CloudCaisson-RPC frame
format. The public headers are `frame.hpp`, `frame_decoder.hpp`,
`buffer_slice.hpp` and `crc32c.hpp`. Every frame is a fixed 24-byte big-endian
header followed by the payload:

| Offset | Size | Field | Notes |
|-------:|-----:|-------|-------|
| 0 | 2 | magic | `0x42 0x58` ("BX") |
| 2 | 1 | version | `1` |
| 3 | 1 | flags | `0x01` end_of_stream, `0x02` response, `0x04` error, `0x08` heartbeat, `0x10` more (fragment), `0x20` credit; bits 6–7 reserved (must be 0) |
| 4 | 4 | stream_id | `0` = connection stream (heartbeats only) |
| 8 | 8 | correlation_id | matches responses to requests |
| 16 | 4 | payload_length | ≤ decoder limit (default 16 MiB) |
| 20 | 4 | checksum | CRC-32C over header bytes [0, 20) ++ payload |

**Semantic rules.** The encoder and decoder enforce the same rules. `error`
requires `response`. A heartbeat uses stream 0, carries no payload, and may add
only `response` (a pong). Every other frame needs a non-zero stream. Because the
checksum covers the header, corruption of fields that have no semantic rule
(correlation ID, lengths) is also detected.

**Malformed-frame rejection.** The decoder rejects input at the earliest byte
that proves it wrong:

- Magic, version and reserved flags are checked as soon as those bytes arrive,
  so a stray HTTP request fails on its first byte.
- An oversized `payload_length` is rejected from the header alone, before any
  payload is buffered. This bounds memory per connection.
- Every error carries the byte offset of the offending field. In the streaming
  decoder that offset is the absolute position in the stream.
- Errors are sticky: after a malformed frame the stream cannot be re-framed, so
  the connection must be dropped.

**Zero copy.**

- `decode_frame()` and `FrameCursor` return spans into the caller's buffer.
- `FrameDecoder` keeps the fed chunks as reference-counted `BufferSlice`s. A
  frame that lies inside one chunk is returned as a slice of that chunk, which
  stays valid after the decoder is gone. Only frames that straddle chunk
  boundaries are joined into new storage, and `stats().bytes_copied` reports
  exactly how much was copied.
- On the send side, `encode_header()` produces just the 24 header bytes, ready
  for scatter/gather writes with the payload.
- `encode_frame_into()` also accepts a payload already written in place after a
  reserved header, and frames it without moving it.

**CRC-32C.** On x86-64 it uses the SSE4.2 `crc32` instruction, detected at
runtime (about 7 GiB/s). Elsewhere it uses a portable slicing-by-8 table (about
1.2 GiB/s). The tests check both against the RFC 3720 vectors and against each
other.

### Async TCP reactor and multiplexed connections

Headers: `net.hpp` and `connection.hpp`.

**Reactor** (`Reactor`, `TcpSocket`, `TcpListener`).

- It is a single-threaded proactor: handlers always run on the thread calling
  `run()`/`run_once()`, and never inline from the call that started the
  operation. `post()` and `stop()` are the only thread-safe entry points.
- It has timers (`schedule_after`/`cancel_timer`), gather writes, `shutdown_send`
  (half-close), and `NetErrc` errors (`std::error_code`).
- Destroying the reactor closes every socket it owns and discards pending
  handlers without running them.

| Platform | Backend | Status |
|----------|---------|--------|
| Windows  | I/O completion ports (AcceptEx, ConnectEx, WSARecv, WSASend). Each operation receives exactly one completion packet; synchronous failures are posted to the port, so there is a single completion path. | Implemented, tested |
| Linux    | epoll (`net_posix.cpp`), level-triggered, emulating the same proactor interface on top of readiness events | Implemented; tested in CI under ASan/UBSan and TSan |
| macOS / BSD | kqueue (`net_posix.cpp`), same design | Implemented; tested in CI (macOS) under ASan/UBSan |

How the POSIX backend keeps the proactor contract:

- Each operation first tries its non-blocking call (`recv`, `sendmsg` with
  `MSG_NOSIGNAL` or `SO_NOSIGPIPE`, `accept4`/`accept`, `connect`); only on
  `EAGAIN` does it park in its socket's read or write slot and arm the poller.
  Either way the user handler is queued and runs from `run_once()`, never
  inline, and exactly once.
- A socket is registered with the poller only while it has a parked operation,
  so a hung-up socket with nothing pending cannot spin the level-triggered loop.
- `close()` completes parked operations with `operation_aborted`, like
  `closesocket()` under IOCP. An accepted descriptor is owned by the pending
  completion until a `TcpSocket` takes it, so a reactor destroyed in between
  does not leak it. A self-pipe wakes `post()`/`stop()`.

`connection.cpp` is portable. A new backend only has to implement `Reactor`,
`TcpSocket` and `TcpListener`, in the way `net_iocp.cpp` and `net_posix.cpp` do.

**Transport seam.** `Connection` runs over the abstract `Transport` interface:
async read, gather write, half-close and close. `TcpSocket` implements it, and
so can a wrapper around a `TcpSocket`.

`ConnectionOptions::upgrade` (a `TransportUpgrade`) runs on every freshly
connected or accepted socket before the connection starts. It is where TLS will
plug in:

- The hook performs its handshake and calls `done` once, with an error or with
  the transport to use.
- `upgrade_timeout` (default 10 s) closes sockets whose upgrade stalls.
- A completion after the timeout is ignored, and its transport is closed.
- Success with no transport counts as an `invalid_argument` failure.
- An upgrade that finishes after `Server::drain()` or `close()` is discarded.
- `Server::upgrade_failures()` and `last_upgrade_error()` count rejected or
  timed-out upgrades. On the client, `Connection::connect` reports the hook's
  error.
- `tests/wire/upgrade_test.cpp` covers all of the above with a toy token
  handshake and a byte-counting wrapper transport.

TLS itself is **not integrated**; see "External dependencies" below.

**Connection.** Multiple concurrent streams share one socket:

- **Stream IDs.** The client side uses odd stream IDs and the server side even
  ones, both strictly increasing. Each message is one frame; `end_of_stream`
  half-closes the sender's direction, and a stream finishes when both directions
  are closed.
- **Fair scheduling.** Outbound frames are queued per stream. Each socket write
  gathers up to 64 frames or 512 KiB, taking one frame from each ready stream in
  turn (round-robin), after connection-control frames. A bulk stream therefore
  cannot starve an interactive one.
- **Zero copy.** Inbound payloads are slices of the socket read buffer, from
  socket to handler.
- **Refusals.** A peer stream is refused with a `response|error|end_of_stream`
  frame when the connection has no `on_stream` handler or already has
  `max_concurrent_streams` peer streams open.
- **Late frames.** Frames for streams that already finished or were refused,
  and for peer streams newer than this side's GOAWAY, are dropped and counted
  in the stats (their connection credit is still returned).
- **Protocol errors.** These close the connection with `protocol_error` and a
  `close_detail()`. They include malformed frames, frames on stream IDs the
  receiver never opened, and frames that arrive after the sender's
  `end_of_stream`.
- **Heartbeats.** They are answered automatically; `ping()` reports the
  round-trip time.

**Graceful draining.** `Connection::drain(timeout)` runs these steps:

1. Send a GOAWAY control frame (flag bit 6, `0x40`, on stream 0) whose
   `correlation_id` is the last peer stream ID this side processed, with an
   optional reason (at most 1 KiB). Stop opening streams.
2. Drop frames for any peer stream newer than that ID: the GOAWAY already tells
   the peer they were not processed, so no refusal round trip is spent.
3. Let active streams finish and flush all writes.
4. Send FIN and close when the peer's FIN arrives. Nothing is written after FIN
   (credit grants and pongs included), so a frame that races the FIN can no
   longer make the connection close with a write error.

The peer, on GOAWAY, stops opening streams, fails its own streams above the
named ID with `NetErrc::going_away` (never processed: safe to retry on another
connection), sends its own GOAWAY and drains; the draining side's timeout bounds
both. A peer that reads FIN with no active streams closes its side the same way.
After `timeout` the connection is force-closed with `timed_out`.
GOAWAY uses the former reserved flag bit 6, so peers built before it reject it
as a protocol error; both ends must run the same bb-wire version.
`Server::drain` stops accepting, drains every connection, and reports no error
or `timed_out`.

**CloudCaisson-RPC vs raw TCP** (`bench/rpc_vs_tcp_bench.cpp`). The setup is a
loopback echo with the server on its own thread and reactor and the client on
the benchmark thread. Both transports use the same IOCP reactor, so the numbers
isolate the RPC layer: framing, CRC-32C, multiplexing and flow control.

- **Latency** benchmarks are closed loop, with one request in flight.
- **Throughput** benchmarks keep `depth` requests in flight. RPC uses one
  stream per request slot; raw TCP pipelines on one socket with batched gather
  writes.
- Results are the mean of 3 runs (release build, Windows 11 loopback). This
  machine varies by ±20–40% between runs, so read them as rough ratios.

| Workload | Raw TCP | CloudCaisson-RPC |
|---|---|---|
| Latency, 64 B (p50 / p99 / p99.9) | 90 / 232 / 415 µs | 138 / 341 / 555 µs |
| Latency, 1 KiB | 117 / 239 / 425 µs | 149 / 365 / 565 µs |
| Latency, 16 KiB | 141 / 285 / 445 µs | 202 / 494 / 904 µs |
| Throughput, 64 B × 16 in flight | 81k req/s (p99 319 µs) | 60k req/s (p99 640 µs) |
| Throughput, 64 B × 64 in flight | 304k req/s (p99 308 µs) | 182k req/s (p99 745 µs) |
| Throughput, 16 KiB × 16 in flight | 478 MiB/s (p99 16.6 ms) | 613 MiB/s (p99 2.1 ms) |

- **Small messages.** RPC adds about 30–60 µs at p50 and roughly doubles p99.
  Throughput reaches 60–75% of raw TCP.
- **16 KiB messages.** RPC moves more data with far lower tails. Treat this
  with care: the raw echo server is deliberately minimal (read a chunk, write it
  back, then read again) and has no batching or flow control.
- **Untested suspects.** Two candidate costs in the small-message path have not
  been measured: zero-initialising a 64 KiB read buffer on every read, and
  per-message `std::function` dispatch. The noise on this machine was too high
  to settle it.

### Flow control and backpressure

The scheme is similar to HTTP/2, but applies to whole frames and uses explicit
ring-buffer watermarks.

- **Fragmentation.** Messages are cut into frames of at most `max_frame_payload`
  bytes (default 16 KiB); `more` marks every frame except the last. The receiver
  reassembles them, so a message can be larger than any window, and round-robin
  fairness holds even for huge messages. Unfragmented payloads stay zero-copy;
  reassembled ones are copied once. Malformed fragment sequences and messages
  over `max_message_bytes` are protocol errors.
- **Credit.** Every stream frame costs `24 + payload` bytes of credit against a
  per-stream and a per-connection window. Counting the header means floods of
  tiny or empty frames are bounded too. Both windows start at
  `kInitialWindow` (64 KiB). A receiver advertises a larger window
  (`stream_window`, `connection_window`) and returns credit with `credit`
  frames: `stream_id` 0 for the connection, the increment in `correlation_id`,
  and no payload.
- **Credit timing.** Bonus credit for a stream is sent when the peer opens it,
  or right after this side's first frame on its own streams.
- **Enforcement.** A sender never exceeds its windows: a stream without credit
  is parked until credit arrives. Exceeding a granted window, or overflowing a
  window past 2³¹−1, is a protocol error.
- **Consumer backpressure.** In pull mode (no `on_message`), complete messages
  queue in a per-stream `RingBuffer` and are read with `receive()`;
  `on_readable` fires on the empty-to-non-empty transition.
  - Credit for a stream stops when its inbox reaches `stream_high_water` and
    resumes at `stream_low_water`.
  - Connection credit is returned as soon as a frame is accepted (into an
    inbox, a reassembly buffer, or dropped), never held back for buffered data.
    The connection window therefore bounds only bytes in flight, and an idle
    stream can never starve the others (the approach HTTP/2 implementations
    such as gRPC take).
  - A fast producer therefore stalls behind a slow consumer automatically.
    Each stream's inbox stays bounded by about `stream_high_water` plus one
    stream window, so a connection buffers at most about
    `max_concurrent_streams × (stream_high_water + stream_window)`, which the
    stress tests assert.
  - Fragments of a message that is still being reassembled do not count toward
    the watermarks, so a large message can always complete.
  - Credit grants are batched, one per quarter window.
- **Producer backpressure.** `writable()` turns false once a stream's queued
  bytes reach `send_high_water`. `on_writable` fires when they drain to
  `send_low_water`. `send()` rejects a message that would grow a non-empty
  queue beyond `send_buffer_limit`.
### Fixed defects (formerly known limitations)

Both were reproduced on 2026-12-01 over loopback with default options and are
now covered by regression tests in `tests/wire/`.

1. **Cross-stream stall through connection credit.** Connection credit used to
   be withheld while the total of all pull-mode inboxes was at or above a
   connection watermark (1 MiB); three idle streams (1.33 MB) stopped a healthy
   push-mode stream at 687 of 1,000 messages. Fixed with option (a): connection
   credit is returned when a frame is accepted into a stream's buffer, and the
   connection watermarks were removed. Regression:
   `FlowControlTest.IdleStreamsDoNotStallAHealthyPushStream` (four idle streams
   holding more than 1.2 MB; the push stream must deliver all 1,000 messages —
   the old code stalled at 0).
2. **No drain notification, and a FIN race.** A draining peer signalled only by
   refusing new streams, and a new stream arriving after the drain's FIN made
   the refusal write to a shut-down socket (`WSAESHUTDOWN`, "write failed").
   Fixed with option (b), the GOAWAY frame described under *Graceful draining*,
   plus never writing after FIN. Regressions:
   `ConnectionTest.StreamArrivingAfterDrainFinIsDroppedAndCloseStaysGraceful`
   and the GOAWAY assertions in `ConnectionTest.GracefulDrainLetsActiveStreamsFinish`.

## bb-storage

`blackbox::storage` (library file `libbb-storage.a`) is the bottom of the storage engine.
The public headers are `page.hpp`, `disk_manager.hpp`, `fault_injection.hpp` and
`storage_error.hpp`. Errors are `StorageErrc` values (`std::error_code`).

### DiskManager

A `DiskManager` owns a single database file made of fixed 8 KiB pages. Page N
starts at byte N × 8192, and a `PageId` is that physical page number.

| Pages | Contents |
|------:|----------|
| 0 | Header: magic `BBXDISK\0`, format version 1, page size, `page_count`, `pages_per_group` G, then CRC-32C at bytes [8188, 8192) |
| 1 + g(G+1) | Free-page bitmap for group g: 8184 bytes of bits (1 = allocated), the group index, then a CRC-32C |
| the G pages after each bitmap | Data pages |

- **Allocation.** `allocate_page` always returns the lowest free data page.
  When no page is free, the file grows by `growth_pages`; new space reads as
  zero. Bitmap pages are placed between groups, so the file can keep growing
  without moving metadata. G defaults to 65 472, the most one bitmap page can
  track. The value is stored in the header so that tests can use small groups.
- **Durability.** Allocation state lives in memory until `sync()`. `sync()`
  writes the dirty bitmaps, flushes, writes the header (only if the file grew)
  and flushes again. A crash therefore rolls allocation back to the last sync.
  Allocations made since then are lost, and pages freed since then still read
  as allocated. If a crash lands between the bitmap and header writes, `open()`
  clears the bitmap bits past the header's `page_count`.
- **Validation.** `open()` rejects:
  - a file with the wrong magic (`not_a_database`)
  - an unknown version or geometry (`unsupported_format`)
  - a header or bitmap whose checksum is wrong (`metadata_corrupt`)
  - a file shorter than `page_count` says (`file_truncated`)

  Reads, writes and frees also check their page: metadata pages give
  `reserved_page`, unallocated pages give `page_not_allocated`, and ids past
  the end of the file give `page_out_of_range`.
- **Direct I/O.** On Windows, the file is opened with `FILE_FLAG_NO_BUFFERING |
  FILE_FLAG_WRITE_THROUGH`, plus a check that the volume's alignment and sector
  size work with 8 KiB transfers from 4 KiB-aligned buffers. The `DirectIo`
  option chooses what happens when they don't: `preferred` falls back to
  buffered I/O, `required` fails, and `disabled` never tries direct I/O.
  Caller buffers can have any alignment. Misaligned buffers are copied through
  an aligned `PageBuffer`, and `stats().bounced_ios` counts those copies. The
  file is opened with no sharing, so a second open fails with `file_locked`.
  On Linux, `O_DIRECT` is used when `statx(STATX_DIOALIGN)` (or, on older
  kernels, a real 8 KiB aligned probe read) shows the file system accepts 8 KiB
  transfers from 4 KiB-aligned buffers; on macOS, `F_NOCACHE`, which has no
  alignment rule. Exclusivity on POSIX is `flock(LOCK_EX | LOCK_NB)`, which is
  per open file description, so a second open fails even in the same process.
- **Threads.** Page reads and writes run in parallel. Allocation, freeing and
  `sync()` share one mutex.
- **Platforms.** `BlockFile` (`src/storage/block_file.hpp`) has two backends:
  `block_file_win32.cpp` and `block_file_posix.cpp` (`pread`/`pwrite`).
  `sync()` is `FlushFileBuffers` on Windows, `fdatasync` on Linux (it flushes
  the file size and all metadata needed to read the data back) and
  `F_FULLFSYNC` on macOS, where plain `fsync` does not flush the drive's write
  cache (falling back to `fsync` on file systems that refuse it).
  `FileLogStorage`, the LSM `DirectoryFileSystem`, CDC Parquet files and
  `DirectoryObjectStore` build on it everywhere. `DirectoryObjectStore`
  publishes with `MoveFileEx` on Windows and with `rename()` (replace) or
  `link()` (put-if-absent: atomic, fails with `EEXIST`) plus a directory fsync
  on POSIX.

### Torn-write fault injection

A `FaultInjector` installed on a DiskManager is called for every physical page
write and every `sync()`. Each write is reported as a `WriteEvent` with a
sequence number, a page and a kind (`data`, `bitmap` or `header`). For each
write the injector returns one of three actions:

- **proceed**: the write lands in full.
- **tear**: only the 512-byte sectors in a 16-bit mask land. The rest of the
  page keeps its old contents on disk.
- **fail**: nothing lands, and the write returns `injected_io_error`.

Any of these can also set `crash`. That simulates power loss: every later call
returns `simulated_crash`, and close or destruction writes nothing. Reopening
the file then shows exactly what a real crash would have left. A tear without
`crash` models a device that reports success but wrote only part of the page.

- `ScriptedFaultInjector` fires on rules that match a sequence number, a page
  and/or a kind, and records the history of events and decisions.
- `SeededFaultInjector` draws decisions from SplitMix64. Tears can be prefix
  tears or random sector subsets.

While an injector is installed, writes are serialized, so faults apply in
sequence order. A single-threaded workload with the same seed therefore
produces the same file, byte for byte (`TornWrite.SeededRunsAreByteForByteReproducible`).

### SlottedPage

`slotted_page.hpp` defines the layout for tuples of variable length inside one
8 KiB page. `SlottedPage` is a non-owning view of a `PageSpan`. All integers on
the page are little-endian.

| Bytes | Field |
|------:|-------|
| [0, 8) | `page_lsn` |
| [8, 16) | `page_id` (catches misdirected writes) |
| [16, 20) | CRC-32C of the page with these four bytes skipped |
| [20] / [21] | page type `1` / layout version `1` |
| [22, 24) / [24, 26) / [26, 28) | `slot_count` / `free_start` / `free_end` |
| [28, 30) / [30, 32) | `fragmented` bytes / `live_tuples` |
| 32 + 4i | slot i: `offset` u16 (0 = free), `length` u16 (tuple header + payload) |

The slot directory grows up from byte 32, and tuples grow down from byte 8192.
Each tuple starts on an 8-byte boundary with an 8-byte header:

- `payload_length`
- the owning slot (a back-pointer)
- `flags`
- a reserved field that must be zero

The payload follows, padded with zeros to the next 8-byte boundary. A page holds
at most 680 tuples (all with empty payloads), and the largest payload is 8144
bytes (`kMaxTuplePayload`).

- **Stable record ids.** A `SlotId` never changes while its tuple is live.
  `erase` frees the slot, and the next `insert` reuses the lowest free slot.
  Free slots at the end of the directory are trimmed away.
- **Compaction.** `compact()` slides the live tuples up against the end of the
  page, in order of offset, and rewrites their slot entries. `insert` and a
  growing `update` call it automatically when the space they need is only
  available as fragmentation.
- **Out-of-space.** A tuple that could never fit on a page fails with
  `tuple_too_large`. One that does not fit right now, even after compaction,
  fails with `out_of_space`. A failed call leaves the page unchanged, byte for
  byte. `can_insert` and `max_insertable_payload` report exactly what `insert`
  would accept.
- **Hygiene.** Bytes that no slot or live tuple uses are always zero, so pages
  that are logically equal are also equal byte for byte.
- **Validation.** `validate()` checks the header, the slot directory, tuple
  alignment, bounds, back-pointers, overlaps, the live count and the
  fragmentation accounting. Run it on any page read from disk. A torn page is
  caught by the checksum: call `seal()` before writing a page, and check
  `checksum_ok()` after reading it.

### Buffer pool

`buffer_pool.hpp` defines `BufferPoolManager`, which caches pages from a
`PageStore` in a fixed set of 8 KiB frames.

- **Page stores.** `PageStore` (`page_store.hpp`) is a small, thread-safe
  interface with five calls: allocate, deallocate, read, write and sync.
  `DiskManager` implements it. So does `MemoryPageStore`, an in-memory store
  with fault hooks that builds on every platform. Because the pool and its
  stress tests need only `MemoryPageStore`, they build under the `tsan` preset
  without touching the disk.
- **Access through guards.** `fetch_read` returns a `ReadPageGuard`, which pins
  the page and holds the frame's `std::shared_mutex` in shared mode.
  `fetch_write` and `new_page` return a `WritePageGuard`, which holds it
  exclusively. Only `WritePageGuard::mutable_data()` (or `mark_dirty()`) marks
  a page dirty. Dropping a guard releases the latch first, then the pin.
- **Replacement.** `LruKReplacer` (default K = 2) evicts the unpinned frame with
  the largest backward K-distance. Frames with fewer than K accesses count as
  infinitely distant and are evicted first, in LRU order. This makes the pool
  resistant to scans: a sequential pass over the file does not push out pages
  that are used often. Each operation is O(log n), using two ordered sets.
- **Concurrency.**
  - One pool mutex guards the page table, the free list, the replacer and pin
    counts. It is never held while waiting for a frame latch.
  - Reads from the store run outside the mutex. The loading thread holds the
    frame's latch exclusively until the page is in place. Concurrent fetchers
    of the same page pin the same frame and wait on that latch, so a page is
    read from the store once. If the load fails, every waiter gets the error,
    and the frame goes back to the free list when the last pin is released.
  - Writing back a dirty victim happens under the pool mutex. This is simple,
    and it means no page is ever both in a frame and in flight to the store. The
    cost is that a dirty eviction stalls other misses for the length of one
    page write. Flushing ahead of time keeps victims clean.
  - The dirty bit is atomic. A writer sets it before releasing its latch. A
    flush writes the page and then clears the bit, all while holding the shared
    latch, so no update can be lost between the write and the clear.
- **Errors.** `no_free_frames` means every frame is pinned. `page_pinned` means
  `delete_page` was called on a page that is in use. When writing back a victim
  fails, the victim stays cached and dirty. When `new_page` cannot get a frame,
  it gives its store allocation back.
- **Threading tests.** `tests/storage/buffer_pool_stress_test.cpp` runs 8
  threads against pools smaller than the working set. It covers:
  - mixed reads and writes, checking for torn pages
  - lost-update counters on a single hot page
  - readers holding a shared latch together at a `std::barrier`
  - single loading of a page under concurrent misses
  - delivery of a failed load's error to every waiting thread
  - create, delete and fetch traffic mixed with `flush_all`
  - flushes racing writers

  These tests are designed for ThreadSanitizer, but TSan cannot target Windows
  (clang rejects `-fsanitize=thread` for `x86_64-w64-windows-gnu`). So far they
  have run only under ASan and UBSan and in Release builds on Windows. The TSan
  run still has to happen on Linux:
  `cmake --preset tsan && cmake --build --preset tsan && ctest --preset tsan`.

### Write-ahead log and recovery

The write-ahead log follows ARIES. It is split across four headers:

| Header | Contents |
|--------|----------|
| `log_record.hpp` | Record types and their encoding |
| `log_manager.hpp` | The log: buffering, flushing and group commit |
| `transaction_manager.hpp` | Logged tuple operations, commit, abort and checkpoints |
| `recovery.hpp` | Crash recovery: Analysis → Redo → Undo |
| `cdc.hpp` | Change data capture: tails committed records (next section) |

- **Records.** Each record's LSN is its byte offset in the log. The log starts
  with a 32-byte header that holds the master checkpoint LSN, so the first LSN
  is 32. The record types are BEGIN, INSERT, UPDATE, DELETE, COMMIT, ABORT, CLR,
  END and CHECKPOINT.
  - Every record carries its size, a CRC-32C, its own LSN, `prev_lsn` (the
    transaction's previous record), the transaction id, and page/slot. CLRs
    also carry `undo_next`.
  - Logging is physiological: tuple records carry before and after images of
    the payload.
  - When the log is opened, it is scanned up to the last record that decodes
    cleanly, and anything after that is truncated as a torn tail.
- **Buffering and group commit.** Records are encoded into an in-memory buffer.
  A flush swaps the whole buffer out under the append mutex, then writes it
  sequentially and syncs it outside that mutex, so appenders never wait on the
  disk. Group commit is leader/follower:
  - Callers that arrive during a flush wait on a condition variable.
  - When the flush completes, every waiter whose LSN is now durable returns
    without doing any I/O.
  - One of the remaining waiters becomes the next leader, and its flush
    carries all of their records.

  With 8 committers and a 2 ms fsync, 200 commits needed 49 syncs. An earlier
  design, where waiters queued on an unfair mutex, needed 118. Any storage
  error makes the log fail permanently ("sticky"), because after an error it
  is no longer known what reached the disk.
- **WAL protocol.** Every change is made while holding the page's write latch,
  in this order:
  1. Apply the change to the page.
  2. If the page was clean, record its recovery LSN, using the log tail (which
     is never later than the record's LSN).
  3. Append the record.
  4. Stamp the page with the record's LSN.

  The buffer pool's `PageWriteBarrier` flushes the log up to a page's LSN
  before that page is written. This allows *steal* (uncommitted pages may
  reach disk) and *no-force* (committed pages need not be written at commit).
  A commit forces the log through its COMMIT record.
- **Checkpoints** are fuzzy. A checkpoint record holds the active-transaction
  table, the buffer pool's dirty-page table (`dirty_page_table()`, which
  carries each page's recLSN) and the next transaction id. It is written while
  holding the transaction-table mutex, so no transaction's last LSN can go
  stale between the snapshot and the record. The master LSN in the log header
  points to the last completed checkpoint.
- **Recovery** has three passes:
  1. *Analysis* rebuilds the active-transaction table and the dirty-page table,
     starting from the master checkpoint.
  2. *Redo* repeats history (losers and CLRs included) from the smallest
     recLSN, skipping changes the page's LSN shows are already there.
  3. *Undo* rolls back every loser, always taking the largest pending LSN
     across all of them next, and writes a CLR for each undone change. A CLR's
     `undo_next` lets later passes skip work that is already done, so
     recovering again after a crash during rollback or recovery never undoes
     anything twice.

  `RecoveryReport::next_txn_id` keeps transaction ids from ever repeating.
- **Limitations.**
  - There is no lock manager. Concurrent transactions must stay off each
    other's tuples, and must not take space that a live transaction freed,
    because that transaction's undo needs the space back.
  - Pages are created durably (formatted, written and synced) outside
    transactions.
  - The log is never truncated or archived.
  - "Crash" here means a killed process: bytes already handed to the OS
    survive. Power loss, which would also tear pages, needs page checksums to
    be checked on read and full-page images in the log. Neither is
    implemented.
- **Tests.**
  - `recovery_test.cpp` (portable) simulates kill -9 in-process: the buffer
    pool and the log's unflushed buffer are discarded. It covers redo with no
    page ever written, undo of pages written before commit (stolen), crashes
    during rollback and during recovery (exact CLR counts), idempotent repeated
    recovery, checkpoints, a randomized model check (4 seeds × 2,500 steps,
    more than 20 kills each, including second kills right after recovery), and
    concurrent transactions racing checkpoints.
  - `wal_crash_test.cpp` (Windows) runs a real child process,
    `blackbox_wal_crash_child`. Three threads run bank transfers until a
    watchdog `_Exit`s the process at a random moment, which is sometimes
    during the child's own recovery. After each kill, the parent recovers a
    copy of the files and checks atomicity (every account appears exactly
    once, and balances match the workload replayed for exactly P commits) and
    durability (P is at least the last commit the child reported).

### Change data capture (CDC)

`cdc.hpp` tails the WAL and emits the row mutations of every committed
transaction as structured events (`CommittedTransaction` holding `RowChange`s:
kind, LSN, page, slot, before and after images), in commit order.

- **Isolation from writers.** The reader only reads bytes below
  `LogManager::durable_end()`, and it reads them straight from the
  `LogStorage`. Those bytes are complete, checksummed records that never
  change, so the reader takes no log mutex and never triggers a flush.
  - Wake-ups use a seq_cst handshake. A parked reader increments
    `tail_waiters_`, then loads `durable_end_`. The flusher stores
    `durable_end_`, then loads `tail_waiters_`. With nobody parked, a flush
    pays one atomic load; with somebody parked, it also pays a notify.
  - A slow or wedged sink only grows its own lag.
    `CdcEngine.StalledSinkNeverBlocksCommits` runs 400 commits against a sink
    blocked on its first event. Each commit makes its own flush, and none
    waits on the sink.
- **What is emitted.**
  - A transaction is emitted once its COMMIT is durable, and never before,
    so a crash cannot take back anything already published.
  - Aborted transactions (ABORT + CLRs) are never emitted. Neither are losers
    that recovery rolls back (CLRs + END, with no ABORT). For these, the
    buffered changes are dropped at the first CLR.
- **Exactly-once resume.** `position()` is always a record boundary. Every
  transaction committed before it has been emitted, and none committed at or
  after it has.
  - When a transaction began before the reader's start, its COMMIT triggers a
    rebuild: the reader walks the transaction's `prev_lsn` chain back through
    the log.
  - A consumer persists the `end_lsn` of the last event it handled.
  - `CdcReader.ResumingAtAnyRecordBoundaryIsExactlyOnce` checks resuming at
    every record boundary of an interleaved workload with aborts.
- **Bounded memory.** Changes of open transactions are buffered up to
  `max_buffered_bytes`. Past that, the largest open transaction drops its
  buffer, and its COMMIT rebuilds it through the same chain walk.
- **Pull or push.** `CdcReader::poll()` is the non-blocking pull API.
  `CdcEngine` runs a background thread that delivers each committed
  transaction to a sink.
  - If the sink returns an error, the engine stops. Its position is then the
    failed transaction's COMMIT LSN, so a restart redelivers that
    transaction.
- **Wire form.** `encode_cdc_event` / `decode_cdc_event` define a framed
  binary event: magic `BBXC`, size, and a CRC-32C over the body. The layout
  is in `cdc.hpp`.
- **Limitations.**
  - Events are physiological (page, slot, and the payload bytes). Nothing
    maps pages to SQL tables yet, because the SQL engine does not write
    through the WAL.
  - The log is never truncated, so a chain rebuild can always reach a
    transaction's BEGIN. Log archiving will need to keep the records of open
    transactions.
- **Overhead** (`blackbox_cdc_bench`, Release, on a 6-core laptop). Each
  benchmark transaction is insert + update + delete + commit. Modes: no CDC;
  CDC keeping up; and CDC whose sink sleeps 1 ms per transaction, so it falls
  far behind.
  - *With a modelled 200 µs fsync*, all three modes fell within run-to-run
    noise of each other.
  - *With no sync at all* (purely in-memory), commit latency was 6–10 µs in
    every mode. Across runs, the gap between modes ranged from −1 to +1 µs,
    and the baseline alone varied by ±2 µs. One run showed a fairly steady
    +1 µs for a busy tailer. Coalescing wake-ups to one per millisecond did
    not change that, so the +1 µs is not the notify. It is most likely the
    second core decoding about 100k txn/s and competing for the allocator,
    memory bandwidth and turbo headroom.
  - There is no blocking dependency in either direction; the stalled-sink
    test above shows this.
  - `MemoryLogStorage` implements `sync_delay` as a sleep, which Windows rounds
    up to its timer granularity, so the absolute fsync figures are coarse.

### Parquet export (`parquet/`)

A native Apache Parquet writer and reader, plus a CDC → Parquet exporter. There
is no Arrow or Thrift dependency: the Thrift Compact Protocol, the encodings
and the page layout are all implemented in `src/storage/parquet/`.

- **Writer** (`parquet_writer.hpp`).
  - Flat schemas of INT32, INT64 and BYTE_ARRAY (optionally STRING) columns,
    each required or optional.
  - Data page v1, uncompressed.
  - Each row group is buffered column by column, then written as column
    chunks: an optional dictionary page, then data pages split at
    `page_bytes`. Every page header carries the CRC-32 of its body.
- **Encodings.**
  - Dictionary or PLAIN is decided per column chunk. The dictionary (a PLAIN
    dictionary page, plus RLE_DICTIONARY indices in the data pages) is used
    only when it fits `max_dictionary_bytes` and is smaller than PLAIN. Once
    a 1024-value sample is more than ¾ distinct, the dictionary build stops
    early.
  - Definition levels use the RLE/bit-packing hybrid at width 1. The encoder
    turns repetitions of 8 or more values into RLE runs and bit-packs the
    rest in groups of 8.
- **Statistics.** `min_value`, `max_value` and `null_count` go on every data
  page and column chunk. `distinct_count` goes on dictionary chunks.
  - Integers compare signed. Byte arrays compare unsigned-lexicographically,
    matching the footer's TypeDefinedOrder column orders.
  - A value longer than `max_statistics_bytes` is left out, never truncated.
- **Reader** (`parquet_reader.hpp`) reads the same subset. It also accepts
  PLAIN_DICTIONARY data pages and index pages from other writers.
  - Every offset, length, level and index is bounds-checked. Page CRCs are
    verified.
  - Nested schemas, compression and data page v2 fail with
    `unsupported_format`.
- **CDC exporter** (`cdc_parquet.hpp`) writes one row per `RowChange`:
  commit_lsn, end_lsn, txn, change_index, lsn, op, page, slot, before, after.
  - Rows are in commit order, so each row group's LSN statistics give its
    exact range. Readers can prune by LSN without decoding.
  - A file only ever holds whole transactions. Its footer records
    `blackbox.cdc.{first_commit_lsn,end_lsn,transactions}`.
  - `durable_position()` moves only after the footer has been written and
    synced.
  - Files are named after their first commit LSN. After a crash, the exporter
    resumes at the last durable position (also recoverable with
    `latest_cdc_parquet_position(dir)`). Its next file has that same name, so
    the torn file is replaced. Redelivered transactions (`end_lsn <=`
    durable) are skipped.
- **Validation.**
  - `parquet_test.cpp` covers:
    - RLE round trips at every bit width 1–32;
    - the CRC-32 check value;
    - Thrift long forms and skipping;
    - exact statistics across row groups and pages;
    - the dictionary/PLAIN choice;
    - schema errors;
    - sticky sink errors;
    - a sweep that flips every byte (a corrupt file is either rejected or
      decodes to exactly the original rows) and truncates the file at every
      length.
  - `cdc_parquet_test.cpp` checks:
    - a lossless round trip across many files;
    - live `CdcEngine` feeding;
    - a crash in the middle of a file, with exactly-once resume;
    - redelivery;
    - directory recovery on Windows.
  - Files were also read by pyarrow 25.0.1 with page-checksum verification
    on. Every row of a multi-file CDC export matched the stream, every row
    group's min/max/null_count matched, and the logical types and dictionary
    pages were as described. Set `BLACKBOX_PARQUET_DUMP_DIR` to dump the test
    files and expected rows for such a check.
- **Throughput** (`blackbox_parquet_bench`, Release): 100k CDC rows with
  64-byte images. PLAIN: 893k rows/s, 149 bytes/row. Dictionary: 800k
  rows/s, 113 bytes/row.
- **Limitations.**
  - No compression codecs: SNAPPY, ZSTD and the rest are not implemented,
    and files are written UNCOMPRESSED.
  - No data page v2, nested types, bloom filters or page indexes.
  - CDC files with an open file are torn until closed. Call `roll()` on a
    timer to bound how much a crash makes the exporter redo.

### Iceberg catalog and lakehouse snapshots (`iceberg/`)

An Apache Iceberg (format v2) catalog and metadata manager on an `ObjectStore`.
There is no Java or pyiceberg dependency: the JSON, Avro container files and
manifest layouts are all implemented in `src/storage/iceberg/`.

- **File formats.** Iceberg defines these formats, and other engines rely on
  them:
  - table metadata is JSON (`v<N>.metadata.json`);
  - manifest lists and manifests are **Avro** object container files, using
    the spec's record schemas and field ids (`manifest.hpp`).

  The writer embeds those exact schemas. The reader accepts only them, so
  files written by other engines (which need Avro schema resolution, and are
  often deflate-compressed) are rejected with `unsupported_format`.
- **Layout** (Hadoop-catalog style):

  ```
  <warehouse>/<ns>/<table>/metadata/v<N>.metadata.json
  <warehouse>/<ns>/<table>/metadata/version-hint.text
  <warehouse>/<ns>/<table>/metadata/<uuid>-m0.avro           manifests
  <warehouse>/<ns>/<table>/metadata/snap-<id>-<n>-<uuid>.avro manifest lists
  <warehouse>/<ns>/<table>/data/…
  ```
- **Atomic commits.**
  1. Write the manifests and the manifest list under fresh names. Nothing
     points to them yet.
  2. Publish with `put_if_absent(v<N+1>.metadata.json)`, the single atomic
     step:
     - `DirectoryObjectStore` writes a temp file, calls `FlushFileBuffers`,
       then `MoveFileEx` without `REPLACE_EXISTING`;
     - `MemoryObjectStore` does a compare-and-insert.
  3. If another writer already took that version, reload, re-apply the change
     to the new base, and retry; after `max_attempts`, fail with
     `commit_conflict`.

  An append's manifest is written once and reused on every retry: its ADDED
  entries leave the snapshot id and sequence numbers null and inherit them
  from the manifest-list entry, as the spec allows. A delete rewrites the
  affected manifests: targets become DELETED, other live entries become
  EXISTING with explicit sequence numbers. The version hint is only advisory,
  because loaders probe forward from it.
- **Point-in-time reads.** A `Table` handle reads one immutable metadata
  version until `refresh()`. `plan_files()` resolves the current snapshot, a
  snapshot id, or the snapshot current as of a timestamp (from the snapshot
  log). It then reads that snapshot's own manifest list, so commits made in
  the meantime cannot change what a query sees.
- **Statistics.** `data_file_from_parquet()` builds a `DataFile` from a
  Parquet file's footer. It records the value counts, null counts and
  lower/upper bounds (Iceberg single-value serialization) for each column,
  keyed by field id. Engines use these to prune files.
  - Parquet columns now carry `field_id` (`SchemaElement` field 9), which
    Iceberg readers need to map columns.
- **CDC → lakehouse** (`cdc_iceberg.hpp`). `CdcIcebergWriter` turns each closed
  CDC Parquet file into an atomic append snapshot.
  - The summary records `blackbox.cdc.end-lsn`, and the same commit that
    publishes the file publishes it. The table is therefore the CDC
    checkpoint: after a crash, `open()` reads the position back, and the
    reader resumes exactly there.
  - Data files are named `cdc-<first>-<end>.parquet`, so a retry rewrites
    identical bytes.
- **Validation.**
  - `iceberg_test.cpp` covers:
    - JSON strictness;
    - Avro round trips and damage detection;
    - metadata JSON round trips and rejections (format v1, partitioned
      specs, nested types, dangling ids);
    - manifest sequence-number inheritance;
    - create/load/list;
    - append, delete and time travel by id and timestamp;
    - stale handles staying point-in-time, and rebasing on conflict;
    - 6 writers racing while a reader checks that every snapshot holds
      exactly `sequence-number` files;
    - stale or missing version hints;
    - a simulated crash at each of the first 8 object writes of a commit
      (either the whole snapshot is visible or none of it, and the table
      stays usable);
    - Parquet-derived bounds;
    - CDC crashes at 13 points with exactly-once resume (at least 3 of them
      mid-stream);
    - the directory store (8 threads race `put_if_absent`, exactly one wins).
  - pyiceberg 0.12.0 also read the tables, using `StaticTable` on the
    produced metadata. It checked:
    - the schema with field ids, and every snapshot's sequence number, parent
      and operation;
    - time travel to every snapshot, including after a delete;
    - file pruning on `id >= 250` using our bounds;
    - on the CDC table, that each snapshot is a growing prefix of the stream,
      bounded by its end-lsn, with `total-records` matching the rows scanned.
  - Set `BLACKBOX_ICEBERG_DUMP_DIR` to keep the on-disk test warehouse for
    such checks.
  - pyiceberg on Windows mishandles `file:///C:/…` URIs, so on-disk tables use
    plain `C:/…` locations. `DirectoryObjectStore` maps any root prefix
    (`s3://…`-style too) to a directory.
- **Limitations.**
  - Tables are unpartitioned and unsorted.
  - Primitive column types only: int, long, string and binary.
  - Data files only: no position or equality deletes.
  - No schema evolution, snapshot expiry, orphan-file cleanup or branches
    beyond `main`.
  - Manifests are never merged, so the manifest list grows by one entry per
    append.

### B+ tree index

`b_plus_tree.hpp` defines `BPlusTree`, a unique-key index stored in buffer-pool
pages.

- **Keys and values.** Keys are fixed-width byte strings of 1 to 1024 bytes,
  compared with `memcmp`. `encode_key_u64` stores integers big-endian so that
  they sort numerically. Values are 64-bit.
- **Pages.** A meta page holds the magic `BBXBTREE`, the root page, the root's
  level, the key size and the node capacities. Each node is one page:
  - a 32-byte header holding the page LSN (always 0), the page id, the kind,
    the level, the size, the key size and the next-leaf link;
  - then an array of `key_size + 8`-byte entries.

  Internal nodes store children with their separator keys, and entry 0's key
  is unused. `leaf_max` and `internal_max` can be set lower than the 8 KiB
  capacity, down to 3. Small values build deep trees from few keys, which the
  tests use.
- **Latch crabbing** uses the buffer pool's per-page reader-writer latches,
  plus a root mutex that is crabbed the same way. That mutex makes root splits
  and root collapses safe.
  - Lookups take shared latches down the tree, releasing each parent after
    latching the child.
  - Inserts and erases first try an *optimistic* pass: shared latches down the
    tree, and an exclusive latch on the leaf only. If the leaf would split or
    underflow, they restart with a *pessimistic* pass. It takes exclusive
    latches from the root down and drops every ancestor as soon as a node is
    safe: one that cannot split (for an insert) or underflow (for an erase).
  - A split allocates every page it will need, and latches the meta page if
    the root will change, *before* modifying anything. Running out of frames
    therefore returns `no_free_frames` and leaves the tree unchanged. An erase
    likewise latches every sibling it might rebalance with before it starts.
  - Underflow is fixed by borrowing an entry from the left sibling (or the
    right sibling, for a leftmost child) or by merging with it. When the root
    is left with a single child, that child becomes the new root.
- **Range scans** (`seek`, `begin`, `BPlusTreeIterator`, `scan`) walk the leaf
  chain hand over hand, from left to right. A merge may latch a left sibling
  while holding its right neighbour, the opposite order. To avoid deadlocking
  with that, scans use `BufferPoolManager::try_fetch_read` on the next leaf. If
  it is busy, they release everything and re-descend from the last key they
  returned. A scan never misses a key that stays in the tree, and never returns
  a key twice or out of order.
- **Pages freed by merges** are deleted from the pool and the store once every
  latch is released. Any transient pin from a scanner's try-latch is retried.
- **Pool sizing.** One operation pins at most about `2 × height + 2` pages, so
  the pool must have more frames than threads × that bound.
- **Durability.** Index pages are not WAL-logged, which is why their page LSN
  stays 0 and the write barrier ignores them. The tree persists across a clean
  shutdown (flush the pool, then reopen with the meta page id). After a crash,
  rebuild it from its table. Logging index changes, and undoing them
  logically, is future work.
- **Tests.**
  - `b_plus_tree_test.cpp`: exact node bytes; deep trees from ascending,
    descending and random inserts; merges back down to a single leaf with no
    leaked pages; a randomized model check against `std::map` (with range
    scans) at four fanouts; wide keys; persistence while evicting heavily; and
    a split refused for lack of frames that leaves the tree intact.
  - `b_plus_tree_concurrency_test.cpp` (portable, written for TSan): eight
    writers; per-thread models over interleaved keys (more than 1000
    pessimistic passes); scanners racing splits and merges that must see every
    stable key in order; and point readers during repeated root splits and
    collapses. `validate()` checks the structure after every run.

### LSM-tree engine

`lsm/lsm_tree.hpp` defines `LsmTree`, a log-structured merge-tree key-value
engine. It is the write-optimised alternative to the page-based heap
(`SlottedPage`, `BufferPoolManager`, ARIES WAL). It reuses that stack's
`LogStorage`/`FileLogStorage` I/O and its CRC-32C. All files live in one flat
`FileSystem` directory. `MemoryFileSystem` is portable and can fail writes
after a budget runs out. `DirectoryFileSystem` puts the files on disk and is
Win32-only, like `FileLogStorage`.

- **Internal keys** (`lsm/format.hpp`) are the user key followed by an 8-byte
  trailer, `(sequence << 8) | type`. They sort by user key (bytewise), then
  newest first.
- **MemTable** (`lsm/memtable.hpp`) is a skip list (height 12, branching 4) in
  an arena. It allows one writer at a time, which the engine's mutex enforces.
  Readers and iterators need no locks: a node is fully built before it is
  linked in, and each link is published with a release store and read with an
  acquire load. Its size counts arena bytes actually handed out.
- **SSTables** (`lsm/sstable.hpp`) are laid out as data blocks of about
  `block_size` (entries plus a u32 offset array for binary search), then a
  whole-table Bloom filter, then an index block (each block's last key, offset
  and size), then a 40-byte footer ending in `BBXSST01`. Every block is
  followed by a CRC-32C. Readers keep the index and filter in memory, so a
  point lookup reads at most one data block, or none if the filter rules the
  key out.
- **Bloom filter** (`lsm/bloom_filter.hpp`) uses double hashing over FNV-1a
  with a SplitMix64 finaliser. With `k = round(bits × ln 2)`, the measured
  false-positive rates sit within 2× of theory: about 0.8% at 10 bits per key.
- **Writes** go in this order: a sequence number, an append to the current
  memtable's log (`[len][crc][seq|type|key|value]`, synced if `sync_writes`),
  then the memtable insert. A full memtable becomes immutable, and a fresh one
  starts with a new log. Writers stall while an immutable memtable waits to be
  flushed, or while L0 holds `l0_stop_writes` files.
- **Background thread** (or the writing thread itself, when
  `background = false`):
  - **Flush:** turns the immutable memtable into a new L0 table.
  - **Leveled compaction:** all L0 files plus the overlapping L1 files are
    merged into L1 once L0 reaches `l0_compaction_trigger` files. Levels 1 and
    up are sorted, non-overlapping runs with budgets of
    `level1_bytes × multiplier^(i-1)`. When a level is over budget, one file
    (chosen round-robin through the key space) is merged with the files it
    overlaps one level down. Outputs are split at `target_file_bytes`. A merge
    keeps only the newest version of each key, and drops a tombstone once no
    deeper level overlaps its range.
- **Versions** are immutable snapshots of the level lists, holding ref-counted
  table handles. Reads and scans take (memtable, immutable memtable, version,
  sequence number) under a short lock and then run without it. A table a
  compaction replaced is deleted when the last snapshot using it lets go, so a
  long scan never loses its files.
- **Manifest.** It is rewritten whole (levels, files with key ranges, next file
  number, last sequence, oldest live log, with a CRC) to `MANIFEST.tmp`,
  synced, and renamed over `MANIFEST`. Each flush and each compaction is one
  atomic switch. The "oldest live log" is the immutable memtable's log while
  one is waiting to be flushed. The kill test found a bug here: recording the
  current log instead let a compaction that finished first make the waiting
  memtable's log look obsolete.
- **Recovery** (`open`) loads the manifest and deletes `MANIFEST.tmp`, any
  table not in the manifest (half-written flush or compaction output, counted
  in `stats().orphans_removed`) and any log older than the oldest live one. It
  replays the live logs, stopping at the first torn or bad record, flushes
  what it replayed to L0, starts a new log, and writes a new manifest.
- **Not implemented:** a block cache, key prefix compression, block
  compression, user-visible snapshots, and merging the heap and the LSM tree
  behind one API.
- **Tests.**
  - `lsm_components_test.cpp`: internal-key order, varints, Bloom
    false-positive bounds at 6, 10 and 16 bits per key, memtable versions and
    snapshots, 4 lock-free readers racing a writer, the SSTable layout and
    index, Bloom-avoided block reads, and corruption detection (a damaged
    block CRC, a damaged footer).
  - `lsm_tree_test.cpp`:
    - a model check against `std::map`, including reopens, multi-level
      compaction and the level budgets;
    - version and tombstone garbage collection, and no leaked files;
    - 120 crashes at write budgets that land in log appends, flushes,
      compactions and manifest installs, each checked against the
      acknowledged writes;
    - kills during background compaction;
    - 4 writers, 3 readers (reads must never go back in time) and a scanner
      running alongside background flush and compaction.
  - `lsm_directory_test.cpp` (Windows): the same engine on real files across a
    restart.

### MVCC

`mvcc.hpp` defines `MvccStore` and `MvccTransaction`, a multi-version
transactional key-value store. It is a third engine next to the ARIES heap and
the LSM tree. The heap's transactions use locks and undo, and LSM compaction
throws old versions away. MVCC needs old versions kept for exactly as long as
some snapshot can see them, so it has its own version store.

- **Versions.** Each key maps to a version chain, oldest first. Each version is
  a value or a tombstone stamped with its writer's commit timestamp. A commit
  appends all of its versions under one timestamp and only then publishes it
  (`last_committed`). All of that happens while the index lock is held
  exclusively, so a snapshot sees a commit entirely or not at all.
- **Snapshot isolation.**
  - `begin()` takes `read_ts = last_committed`, and records it in the
    active-transaction registry under the same lock.
  - A read returns the newest version at or below `read_ts`. Readers and
    writers never block each other, apart from the brief moment a commit
    installs its versions.
  - Writes are buffered in a write set: a transaction reads its own writes, and
    nobody else sees them until commit.
  - A scan merges the snapshot with the write set. It reads the index in
    batches and calls the callback outside every lock, so the callback may call
    back into the transaction or the store.
- **Write-write conflicts are first-committer-wins.** A commit fails with
  `write_conflict` if any key in its write set has a committed version newer
  than `read_ts`. That catches lost updates, update-vs-delete and racing
  inserts of the same key. The same check runs in `put` and `erase`, so a
  doomed transaction fails at once instead of at commit.
- **Read sets** hold the keys read by `get` and the ranges read by `scan`.
  Under `IsolationLevel::serializable`, a writing transaction validates them at
  commit (backward-validation OCC). If anything it read, or any key in a range
  it scanned, gained a version after `read_ts`, the commit fails with
  `serialization_failure`. This makes the transaction equivalent to running
  atomically at its commit timestamp, which rules out the write skew and
  phantoms that plain SI allows. Read-only transactions take effect at their
  snapshot and always commit.
- **Garbage collection.** The watermark is the smallest `read_ts` among active
  transactions, or `last_committed` if there are none. Taking a snapshot and
  registering it are atomic, so no snapshot can start below a watermark GC has
  already computed.
  - Every chain drops the versions older than its newest version at or below
    the watermark. A key whose only remaining version is a tombstone at or
    below the watermark is removed. Both steps run in batches of 256 keys, so
    commits and reads are never held up for long.
  - A background thread runs a pass every `gc_interval`; `collect_garbage()`
    runs one immediately.
- **Durability (optional).** Each commit appends one CRC-framed redo record
  (the commit timestamp and its write set) to a `LogStorage` before its
  versions become visible, and syncs it if `sync_commits` is set. `open()`
  replays the log, cutting off a torn tail. A failed log write or sync stops
  all later commits, because whether that record is durable is unknown.
- **Concurrency.** One commit mutex serialises validation, timestamp
  assignment, the log append and installation. The log append runs outside
  the index lock. A shared/exclusive lock covers the key index, and each chain
  has its own mutex for GC trimming.
- **Not built:** log checkpointing or truncation; finer-grained commits (one
  commit at a time caps write throughput); first-updater-wins write locks
  (conflicts surface only at write or commit time); and running the heap and
  B+ tree under these snapshots.
- **Tests** (`tests/storage/mvcc_test.cpp`; portable and written for TSan):
  - snapshot visibility, read-your-writes, scans merged across batches;
  - every conflict flavour;
  - write skew allowed under SI but prevented under serializable, and phantom
    detection;
  - GC that keeps exactly what the oldest snapshot needs and removes deleted
    keys;
  - log replay and torn-tail handling;
  - a randomized interleaving of up to six open transactions, checked against
    an independent reference model of SI;
  - three concurrent invariant tests (bank totals in every snapshot, no lost
    updates on a hot counter, the on-call invariant under serializable), with
    GC running every 1 ms.

  Mutation checks confirmed these tests catch a store with read validation
  disabled, and one with the write-conflict check disabled.

### Stress suite (`blackbox_stress_test`, ctest label `stress`)

`tests/stress/` holds the multi-threaded ACID and MVCC tests. It is portable
and builds under every preset, including `tsan`. Every phase runs under a
`Watchdog` that samples the phase's progress counters once a second. If none
of them moves for 60 s, it prints the counters and aborts the run: a deadlock
or livelock fails loudly instead of hanging until ctest times out. A phase
that is merely slow never trips it.

- **Anomaly matrix** (`mvcc_anomaly_test.cpp`). Each anomaly is a
  deterministic interleaving, run at both isolation levels:

  | Anomaly | Snapshot isolation | Serializable |
  |---|---|---|
  | Dirty read, non-repeatable read, read skew, phantom on re-scan | prevented | prevented |
  | Lost update | prevented (`write_conflict`) | prevented (`write_conflict`) |
  | Predicate write skew ("hire only if fewer than 3") | allowed | `serialization_failure` |
  | Write skew (doctors on call) | allowed | `serialization_failure` |
  | Read-only transaction anomaly (Fekete, O'Neil & O'Neil 2004) | allowed | `serialization_failure` |

- **History checkers** (`mvcc_history_test.cpp`). Eight threads run random
  transactions while GC runs every 1 ms. Each transaction records what it read
  (point reads and scans, all done before its first write), what it wrote, and
  its timestamps. Written values are unique, so every read identifies the
  write it saw. Two checkers then go over the recorded history:
  - The *SI checker* confirms every read equals the committed state at
    `read_ts`, and that no two committed writers with overlapping write sets
    overlapped in time.
  - The *serializability checker* replays the writers in commit order and
    confirms every read is explained by that serial order.

  SI histories pass the SI checker, and serializable histories pass both.
  Barrier-forced rounds produce write skew every round under SI, and the
  checker flags every one; under serializable, exactly one writer per round
  commits.
- **Deadlock and livelock hunting** (`deadlock_test.cpp`), each phase run
  under the watchdog:
  - B+ tree inserts, erases, finds and scans on *one shared* key space;
  - WAL transactions with a pool of `threads + 2` frames, so most misses evict
    through the write barrier, while another thread runs checkpoints and
    `flush_all` nonstop;
  - LSM writers forced into write stalls (`l0_stop_writes = 3`), alongside
    `flush()`, `wait_for_compactions()`, readers and scanners;
  - MVCC hot keys written in random order with retries, next to serializable
    scanners.
- **Crash recovery under concurrency** (`crash_recovery_test.cpp`). While
  threads commit, the test takes 12 crash images spread evenly across the
  workload. Workers keep going until all 12 exist, so fast builds get a full
  set too. Each image is a single instant on every device:
  `MemoryFileSystem::snapshot()` for the LSM tree, and for ARIES an exclusive
  gate held over both the page store and the log. (Copying pages first and
  the log afterwards would be too lenient: it hid WAL-rule violations.) Each
  image is then recovered and checked:
  - every acknowledged commit is present;
  - every transaction is either fully applied or absent;
  - the recovered state is exactly the state after some prefix of the commits.
- **Mutation checks.** These were run while building the suite; they are not
  part of it. Each breaks recovery on purpose and counts how often the crash
  tests catch it:

  | Deliberate bug | Caught |
  |---|---|
  | WAL write barrier disabled | 5 of 8 Release runs |
  | LSM manifest drops the immutable memtable's log | 4 of 6 runs |
  | MVCC skips every 7th redo record | every run |

  Each is caught in most runs, not every run.
- **Bug found and fixed.** In Release builds, the shared-key B+ tree phase
  deadlocked; lldb stack samples showed the cycle. On a cache miss,
  `BufferPoolManager::try_fetch_read` downgraded the loader's exclusive latch
  by unlocking and then calling `lock_shared`, which can block. A scan holding
  a leaf could therefore block on its right neighbour while a merge held that
  neighbour and waited for the leaf. The miss path now uses `try_lock_shared`
  and returns `would_block` instead.
- **Running it.**
  - `ctest --test-dir build -L stress`, or exclude it with `-LE stress`.
  - `BLACKBOX_STRESS_SCALE=n` multiplies the iteration counts for soak runs.
  - Under TSan: `cmake --preset tsan && cmake --build --preset tsan && ctest
    --preset tsan -L stress`. The tests set
    `TSAN_OPTIONS=halt_on_error=1:detect_deadlocks=1:second_deadlock_stack=1`.
  - **TSan has never run this suite:** this toolchain targets Windows, where
    clang has no `-fsanitize=thread`. On the first Linux run, check one thing
    before trusting TSan's lock-order ("potential deadlock") reports. Buffer
    pool frames are reused for different pages, so a single frame's latch
    stands for many pages over time. The latch-crabbing protocols are only
    deadlock-free because of the parent latches held above them, so some
    reports may be false positives that need suppressing.

bb-storage may depend only on `core`, so it cannot reuse bb-wire's CRC-32C. It
has its own table-driven copy in `src/storage/checksum.hpp`, which is used only
for metadata pages.

## bb-control

`blackbox::control` (library file `libbb-control.a`) is a Raft consensus state
machine (`include/blackbox/control/raft.hpp`). It is **decoupled**: it does no
I/O, starts no threads and reads no clock.

- **Interface.**
  - Inputs are `tick()`, `step(message)` and `propose(data)`.
  - Outputs come from `take_ready()` as a `Ready`. The host processes each
    `Ready` strictly in this order:
    1. persist the hard state (term, vote, commit), then the snapshot (which
       replaces the whole persisted log), then the entries (which replace
       entries at the same or higher indexes);
    2. send the messages;
    3. apply the snapshot, then the committed entries.

    Because messages never leave before their `Ready` is durable, a vote or
    an acknowledgement can never outrun the disk.
- **Elections.**
  - Election timeouts are randomized per term in
    [`election_ticks`, 2·`election_ticks`).
  - Each node votes at most once per term, and only for a candidate whose
    log is at least as up to date as its own (§5.4.1).
  - A new leader appends a no-op entry, so entries from earlier terms can
    commit.
- **Replication.**
  - AppendEntries carries the consistency check (`prev_log_index` /
    `prev_log_term`). A follower truncates a conflicting uncommitted suffix
    and refuses to rewrite a committed entry.
  - Rejections carry fast-backtracking hints (`conflict_term`,
    `conflict_index`; thesis §5.3).
  - Progress per follower: a *probe* state sends one message at a time while
    the match index is unknown; a *replicate* state pipelines optimistically
    once it is known.
- **Commit.** The commit index advances to the highest index a majority
  holds, but only through an entry of the leader's current term (§5.4.2,
  Figure 8).
- **Compaction.**
  - `compact(index, data)` folds the applied prefix of the log into a
    host-provided state machine image.
  - A follower whose next entry has been compacted away receives
    `InstallSnapshot` (one message, resent at most once per election
    timeout). It discards its log and adopts the snapshot.
- **Stability.**
  - Check-quorum: a leader that hears from no majority for an election
    timeout steps down and stops accepting proposals.
  - Leader stickiness (thesis §4.2.3): followers that heard from a leader
    within the base election timeout ignore RequestVote.
  - Pre-Vote (thesis §9.6, `RaftConfig::pre_vote`, on by default): when its
    election timeout fires, a node becomes a *pre-candidate* and sends
    `PreVote` for `term + 1` without changing its own term or vote. A voter
    grants it only if that term is newer than its own, the candidate's log is
    up to date, and it has not heard from a leader within the base election
    timeout (leaders never grant). Granting changes nothing on the voter. Only
    a majority of grants starts the real election; a rejection that carries a
    newer term makes the pre-candidate a follower in that term. A node cut off
    from a healthy majority therefore keeps its term while partitioned and
    cannot depose the leader when it rejoins. `campaign()` (an explicit request)
    skips Pre-Vote.
- **Testing** (`tests/control/`). `raft_sim.hpp` hosts real `RaftNode`s
  exactly as a production host would. It persists each `Ready` to a
  per-node disk and runs them over a network that drops (15%), duplicates
  (5%), reorders and partitions messages, with crash/restart from disk,
  compaction, and forced concurrent campaigns.
  - After every step it checks:
    - **Election Safety**: one leader per term;
    - **State Machine Safety**: a hash of the applied state at each index
      agrees on every node, whether reached through entries or a snapshot;
    - **Leader Completeness**: a new leader holds every committed entry.
  - 12 seeded runs of 1,500 rounds each must then heal and commit a fresh
    command everywhere.
  - Unit tests construct the exact protocol situations, including Figure 8
    and conflict truncation with backtracking hints.
  - The checkers were mutation-tested:
    - committing an old-term entry by counting is caught by the Figure 8
      test;
    - dropping the voting restriction, or letting a node vote twice in a
      term, is each caught by the chaos run alone (for example "Election
      Safety violated: two leaders in term 1").
- **Concurrency.** The core is single-threaded by design: one `RaftNode` is
  driven by one thread. Hosts serialize calls on it. With no shared mutable
  state there is nothing for TSan to race.
- **Membership changes** (thesis §4.1–4.3, single-server changes).
  - `propose_membership()` appends a `config` entry listing the members
    (id and address). The new configuration must differ from the current one
    by exactly one voter.
  - A configuration is in force on a node as soon as its entry is in that
    node's log, and reverts if the entry is truncated. Any two
    configurations one voter apart share a majority, so disjoint quorums
    cannot exist.
  - Only one change may be pending at a time.
  - A new leader must commit an entry of its own term before it may change
    membership. This is the 2015 fix for single-server changes.
  - A leader that removes itself keeps replicating until the change
    commits, then steps down.
  - Non-voters never campaign. A joining node is started with the existing
    members as its bootstrap `voters` and stays passive until it is added.
- **WAL** (`raft_wal.hpp`). The node's hard state, snapshot and entries live
  on a bb-storage `lsm::FileSystem` as CRC-32C-framed records in generation
  files.
  - **Each Ready is one batch record**, written with one write and one sync.
    A torn tail therefore drops whole Readys only. The first version wrote
    hard state and entries as separate records; the torn-tail test then
    recovered a hard state whose commit index pointed past the recovered
    log, which would have stopped the node from restarting.
  - Replay stops at the first torn or corrupt record and truncates the file
    there.
  - A corrupt header in the newest generation fails with `invalid_state`.
    It is never silently replaced by an empty log, which could forget a
    vote.
  - Compaction rewrites the live state to generation N+1: write
    `.wal.tmp`, sync, rename atomically, then remove the old generation.
- **RaftServer** (`raft_server.hpp`, Windows reactor only) hosts a node on
  CloudCaisson-RPC.
  - One bb-wire reactor thread owns the node, the WAL, the state machine
    and every connection. Ticks are reactor timers, and client calls are
    posted closures that resolve promises.
  - Each Ready is persisted before its messages leave. A WAL failure stops
    the server permanently; it never sends what it could not persist.
  - Every Raft message is one message on a long-lived stream of a per-peer
    outbound connection (`raft_codec.hpp`). Replies travel on the replier's
    own connection.
  - Peer addresses come from the options, from the config entries that add
    members (they carry addresses), and from `set_peer_address`.
  - Undeliverable messages are dropped, and Raft retransmits them.
  - `propose()` returns once the entry is applied locally. It reports
    `proposal_dropped` if another leader's entry took the index; on a
    timeout the outcome is unknown.
  - `block_peer()` drops traffic in both directions. It is how tests build
    partitions.
- **Split-brain and durability tests.**
  - `raft_server_test.cpp` runs real RaftServers over loopback TCP, with a
    monitor thread that samples every node every millisecond and fails on
    two leaders in one term. The scenarios:
    - a 2|3 split with the leader on the minority side: its write is never
      applied anywhere, check-quorum demotes it, the majority elects and
      commits, and after healing everyone converges;
    - 10 rounds of random partition shapes, including 2|2|1 with no
      majority anywhere: only nodes on a majority side may commit;
    - a whole-cluster restart from the WALs, with snapshots;
    - adding a node and then removing the leader, over RPC.

    These passed 10 out of 10 repeated runs. With double voting injected
    into the core, the RPC monitor reported "split brain: nodes 2 and 1 both
    led term 15" in 1 of 3 runs. Detection over real TCP depends on timing;
    the deterministic simulator catches that bug on every run.
  - `raft_wal_test.cpp` uses `MemoryFileSystem::snapshot()` images (kill -9)
    to check:
    - after every save, the image recovers exactly the saved state;
    - truncating or bit-flipping the last record falls back to the previous
      Ready;
    - a crash during a rewrite;
    - durable votes: a node that persisted a vote for 2 in term 5 refuses 3
      in term 5 after a crash.
  - `raft_membership_test.cpp` checks the change rules, passive joiners,
    joiners catching up from snapshots, a leader removing itself, and chaos
    over 10 seeds with random adds and removes across 6 nodes.
  - Mutation checks for membership:
    - letting two changes be in flight at once is caught by the chaos run
      alone;
    - making configurations take effect only on commit is caught by three
      targeted tests;
    - dropping the "commit in your own term first" rule is caught only by
      its targeted unit test, because the chaos run's schedules don't reach
      that bug.
- **Limitations.**
  - No joint consensus (single-server changes only) and no learner role.
  - No ReadIndex or lease reads, and no leadership transfer.
  - A snapshot travels in one message, so it is bounded by bb-wire's 16 MiB
    `max_message_bytes`.
  - Connections are plain TCP; the `TransportUpgrade` hook is the place for
    TLS.

### SWIM failure detection and telemetry (`swim.hpp`, `telemetry.hpp`, `swim_server.hpp`)

`SwimNode` is a decoupled implementation of SWIM (Das et al., 2002), with the
suspicion mechanism and push-pull anti-entropy that production systems add. It
works like `RaftNode`: the host calls `tick()` and `step()`, then drains
messages and events.

- **Detection.** Each protocol period:
  1. Ping the next member in a shuffled round-robin order. Every member is
     probed within one pass, so the time to the first probe of a dead node
     is bounded, not just expected.
  2. If no ack arrives within `ack_timeout`, send `ping-req` through k
     other members, which probe the target on our behalf. This routes
     around a lossy link.
  3. If there is still no ack when the period ends, mark the target
     *suspect*.

  A suspect that is not refuted within the suspicion timeout
  (multiplier × ⌈log10(n+1)⌉ × period) becomes *dead*. Dead members are kept
  as tombstones for `tombstone_ticks`, then *evicted*.
- **Incarnations.** A node that hears it is suspected or dead at
  incarnation i re-announces itself alive at i+1. The precedence rules are
  SWIM's:
  - alive beats lower incarnations;
  - suspect beats alive at the same incarnation;
  - dead or left beat live states at the same incarnation.

  A restarted node rejoins by out-numbering its own tombstone. A graceful
  `leave()` gossips *left*, which is never reported as a failure.
- **Dissemination.**
  - Updates ride on every message: least-sent first, each sent
    λ·⌈log2(n+1)⌉ times.
  - Every few periods a node exchanges its full state with a random member
    (push-pull).
  - Seeds that are not currently alive members are retried, so two halves of
    a healed partition find each other again even after evicting each other.
- **Telemetry.**
  - Each node's `Telemetry` is gossiped with a version number, and only a
    newer version replaces an older one. It carries CPU in basis points, RAM
    and VRAM used/total, GPU count, and the sample time.
  - `SystemTelemetrySampler` on Linux reads `/proc/stat` (CPU deltas; idle
    plus iowait counts as idle, guest time is already inside user time),
    `/proc/meminfo` (`MemTotal - MemAvailable` as used) and, when the NVIDIA
    driver is installed, NVML loaded with `dlopen` at run time (no link
    dependency; zero GPUs otherwise). On macOS it reads Mach host statistics
    (CPU ticks; active + wired + compressed pages as used) and `hw.memsize`;
    Apple GPUs use unified memory, so no VRAM is reported.
  - `SystemTelemetrySampler` on Windows measures:
    - CPU from `GetSystemTimes` deltas;
    - RAM from `GlobalMemoryStatusEx`;
    - VRAM totals from DXGI adapter descriptions (software adapters
      skipped);
    - system-wide VRAM usage from the PDH counter
      `\GPU Adapter Memory(*)\Dedicated Usage`. DXGI's own
      `QueryVideoMemoryInfo` only reports the calling process's usage.

    On the development machine (Intel UHD, unified memory) it read 128 MiB
    dedicated VRAM with 0 used, and 16,107 MiB RAM with 11,045 MiB used.
    Integrated GPUs have little dedicated memory.
- **SwimServer** hosts a `SwimNode` on CloudCaisson-RPC with one reactor thread,
  like `RaftServer`.
  - Peers are found through addresses carried in the protocol: every
    message names its sender's address and its destination's address, and
    gossip carries addresses too. Only seeds need configuring.
  - Undeliverable messages are dropped. To SWIM, an unreachable node looks
    exactly like a dead one.
- **A bug the tests found.** The first version recorded death notices about
  unknown members as new tombstones. Nodes evict at slightly different
  moments, so push-pull then bounced an evicted node's tombstone back and
  forth, restarting its timer forever. Death notices about unknown members
  are now ignored, as memberlist does. `tombstone_ticks` must exceed the
  gossip retransmit window.
- **Measurements** (deterministic simulator; period 10 ticks, one tick per
  hop):
  - 10 nodes: first suspicion of a crashed node after 29 ticks; all
    survivors declared it dead by 100.
  - 64 nodes: first suspicion after 29 ticks; all dead by 120. A 6.4× larger
    cluster took about 1.2× as long, because gossip spreads in O(log n)
    periods.
  - Under 5% message loss over 3,000 ticks: 816 of 3,020 probes needed the
    indirect path, and there were zero false failures.
  - Telemetry reached 8 nodes in 20 ticks; a healed 3|3 partition re-merged
    in 90.
- **Testing.**
  - `swim_test.cpp`: codec; crash detection against a computed bound; no
    false positives under loss; refutation of an injected rumour; telemetry
    versioning (a stale version is ignored); graceful leave; partition
    eviction and re-merge through seeds; readmission of a restarted node;
    64-node scale.
  - `swim_server_test.cpp` (real TCP): 4 servers converge on membership and
    telemetry. One server is killed: every survivor declares it dead and
    evicts it, with no false failures. A graceful leave over RPC is never a
    failure. Passed 5 out of 5 repeated runs.
  - Mutation checks:
    - without `ping-req`, the loss test sees false failures;
    - without refutation, the loss, refutation and restart tests fail;
    - without eviction, the crash and leave tests fail.
- **Limitations.**
  - Gossip travels over CloudCaisson-RPC (TCP), not UDP. Connection setup to a
    dead peer costs a refused connect, not a lost datagram.
  - No Lifeguard extensions (local health multiplier, dynamic suspicion).
  - Telemetry is gossiped, not aggregated: every node holds everyone's
    latest sample.
  - Server ticks are reactor timers, and Windows rounds those up to its
    ~15.6 ms granularity, so wall-clock timeouts are longer than ticks ×
    interval.

## bb-sched

`blackbox::sched` (`libbb-sched.a`) places Service Contracts on cluster nodes
and re-places them when nodes fail.

- **Placement schema.** Contracts gained an optional `spec.placement`
  section, validated like the rest of the schema:
  - `replicas` (1–64) and `priority` (0–1000);
  - `spreadReplicas` (default true);
  - `nodeSelector` labels;
  - `affinity` and `antiAffinity`: a bare service name for a required rule,
    or `{service, required: false, weight}` for a preference.

  Validation errors: self-references, duplicates, and the same service named
  as both a required affinity and a required anti-affinity. A `weight` on a
  required rule is flagged as ineffective. Hot and warm `standby` failover
  replicas become capacity-reserving standby instances; cold standbys reserve
  nothing.
- **Scheduler** (`scheduler.hpp`). It is pure and deterministic.
  - **Hard constraints:** capacity in every dimension (CPU, memory, VRAM,
    GPUs, NVMe), node readiness, node selector, CPU architecture, and GPU
    vendor when VRAM is requested.
  - **Spreading:** replicas go on distinct nodes, and a standby never shares
    a node with its own service.
  - **Affinity:** required anti-affinity is checked in both directions;
    required affinity means the node already runs the target.
  - **Scoring:** `bin_pack` chooses the least normalised capacity left over
    across all dimensions (multi-dimensional best fit); `spread` chooses the
    most. Soft affinity adds a bonus and soft anti-affinity a penalty. Ties
    go to the lowest node id.
  - **Order:** affinity targets first, then priority, then dominant share,
    then name. The order is cached until workloads or nodes change.
  - **Preemption:** the cheapest set of strictly lower-priority instances on
    one feasible node is evicted and re-queued.
  - **Stability:** valid placements are never shuffled.
  - **Failover** (`fail_node`): a displaced active instance with a standby
    promotes it in place, and a replacement standby is placed. Everything
    else that was displaced is re-placed, and nothing else moves. Strategy
    `none` instances are reported as lost.
- **Orchestrator** (`orchestrator.hpp`) is the thread-safe front end.
  `swim_handler()` connects it to SWIM: `failed` and `left` events trigger a
  failover; `joined` and `recovered` events mark the node ready and place
  whatever was waiting. Each failover is recorded with its decision time and
  commit time.
- **Measurements.**
  - Release build, 200 nodes and 1,286 instances: initial schedule 26 ms;
    worst failover decision 1.9 ms (7.2 ms before the sort keys were
    precomputed and cached); a typical small failover 23 µs.
  - End-to-end RTO (`rto_test.cpp`, Debug+ASan, real TCP): 5 SwimServers
    with 5 ms ticks (≈15.6 ms on Windows), 4-tick periods and suspicion after
    2 periods. Node 1 feeds the orchestrator. Killing a node and timing until
    the plan without it is committed gave 123–209 ms (median ≈165 ms) over 20
    failovers in 10 runs. Detection dominates; each decision took under
    about 1 ms.
- **Testing** (`scheduler_test.cpp`):
  - schema parsing and rejections;
  - bin-pack using the minimum number of nodes versus spread using all of
    them;
  - every resource dimension, with explanations for what does not fit;
  - selector, architecture, GPU vendor, spreading and anti-affinity;
  - co-location from required affinity, and steering from soft rules;
  - priority preemption (equal priority never preempts);
  - stability;
  - failover: standby promotion, nothing else moving, strategy `none`;
  - a single-node cluster;
  - a randomized property test (30 seeds × 40 failures and recoveries): no
    hard-constraint violation, no instance on a failed node, every instance
    either placed or explained, and nothing but the failed node's instances
    (plus promotions and preemption victims) moving;
  - scale.
- **Bugs the tests found.**
  - Soft-affinity targets were not ordered before the services that prefer
    them, so the preference could never apply.
  - A preempted instance could be reported unplaced twice.
- **Mutation checks.**
  - Ignoring capacity: 5 tests fail.
  - Ignoring required anti-affinity: the constraint test and the randomized
    oracle fail.
- **Limitations.**
  - One orchestrator decides. It is not yet replicated through Raft, so a
    failover of the orchestrator itself needs an external restart from the
    desired state.
  - Node capacity comes from the inventory, not live telemetry.
  - Preemption evicts from one node only.
  - Instances are placement decisions: starting and stopping processes on
    the nodes is the job of an agent that consumes the plan.

## bb-saga

`blackbox::saga` (`libbb-saga.a`) runs long-lived, multi-step workflows
durably. If a step fails, the steps already done are undone by compensating
transactions.

- **Definitions** (`saga.hpp`).
  - A `SagaDefinition` is a named list of `SagaStep`s, held in a
    `SagaRegistry`.
  - Each step has an action and an optional compensation. Both are
    `std::function`s that receive a `StepContext`: the saga data, the attempt
    number and an idempotency key.
  - Each step also has a `RetryPolicy` for its action, a separate one for its
    compensation, and an interruption budget.
  - A step returns `ok` (its writes are merged into the saga's string map),
    `retryable` or `fatal`. Exceptions count as `retryable`.
- **State machine.**
  - Step *i* is followed by step *i+1* by default.
  - An action may instead `go_to` a named step (branches and loops) or
    `finish` the saga early.
  - Loops are bounded by `max_transitions`. Exceeding it, or naming an unknown
    step, fails the saga.
- **Event sourcing.**
  - A `SagaInstance` changes only through the pure reducer `apply_event()`.
    The reducer checks every precondition, so an event that does not follow
    is rejected.
  - Events are self-contained. The retry time, the next step and the
    compensation queue are recorded in the event, so replay never consults a
    definition or a clock.
  - The engine builds each event, applies it to a copy, appends it to the log
    with a sync, and only then commits it in memory and notifies the observer.
    In-memory state never runs ahead of the log.
- **Retries.**
  - The backoff after failed attempt *k* is
    `min(max, initial·multiplier^(k-1)) · (1 − jitter·u)`.
  - *u* is derived from (saga id, step, attempt) with splitmix64, so the
    schedule is deterministic.
  - The retry time is persisted, so a restart keeps the schedule.
- **Compensation.**
  - Compensation starts when a step fails permanently, when retries run out,
    or on `cancel()`.
  - Every completed execution is undone, newest first. A step that ran twice
    in a loop is compensated twice. Steps without a compensation are skipped.
  - With `compensate_on_failure`, the failed step is undone first.
  - A compensation that exhausts its own policy leaves the saga `stuck`. A
    stuck saga is durable and excluded from `next_wakeup()`; `resume()`
    retries it with a fresh budget.
- **At-least-once and crashes.**
  - `step_started` is synced before the action runs, so a crash mid-action
    leaves the attempt in flight. On `open()` it is recorded as an
    *interrupted* attempt and retried with backoff.
  - Interruptions have their own budget (`max_interruptions`, default 3),
    separate from `retry.max_attempts`. A crash does not use up business
    retries, yet a step that kills the process every time still fails and
    compensates.
- **Cryptographic idempotency keys** (`idempotency.hpp`).
  - Each action or compensation execution gets the key
    `HMAC-SHA256(secret, "bb-saga/idempotency/v1" | saga id | definition | step index | step | phase | execution)`.
    Strings are length-prefixed, so the encoding is injective. The old
    `saga/step/n` strings were not: an id containing `/` could collide with
    another saga's key.
  - The key is the same across retries, crash re-runs, replays, and any
    worker sharing `SagaEngineOptions::key_secret`. It differs for each loop
    iteration and each compensation. It cannot be forged or guessed without
    the secret.
  - The key is recorded (in hex) in every `step_started` and
    `compensation_attempt_started` event.
  - SHA-256 (FIPS 180-4) and HMAC (RFC 2104) are implemented directly and
    checked against the NIST and RFC 4231 vectors.
- **Exactly-once effects** (`IdempotencyStore`).
  - A key only prevents duplicates if the receiver records it atomically with
    the effect. The store commits (key, request SHA-256, response, state
    payload) as one CRC-framed, synced record. The receiver's state exists
    only as those committed payloads, re-applied on `open()`.
  - A crash before the record is durable leaves neither the effect nor the
    key, so the retry executes. A crash after it leaves both, so the retry is
    answered from the record with the original response.
  - Reusing a key with a different request fails with `idempotency_conflict`.
- **Deterministic replay** (`replay.hpp`).
  - `verify_replay()` re-drives the real engine's decision code against a
    saga's history without invoking any action.
    - Each outcome is reconstructed from the recorded result event, using the
      new `FailureCause` and raw `detail` fields.
    - The clock reports each recorded event's time.
    - Recorded crashes (interrupted attempts) are re-enacted by failing the
      replay engine's storage and reopening it.
    - Every emitted event must equal the recorded one field for field,
      including backoff times, compensation queues and idempotency keys.
  - Sagas keep their histories (`keep_history`), including in checkpoints.
    The checkpoint threshold is now measured from the end of the last
    checkpoint record, so a large checkpoint cannot trigger another
    checkpoint on every call.
  - With `verify_on_open`, `open()` replays every unfinished saga and refuses
    (`nondeterministic`) to resume one that the registered definition or key
    secret no longer reproduces. Examples: fewer retries, a different
    backoff, reordered or renamed steps, a removed compensation, a rotated
    secret. Changing only an action's implementation is allowed.
- **Log** (`saga_log.hpp`).
  - Files are `saga-<generation>.log`. Each starts with a 24-byte header:
    magic `BBXSAGA1`, the generation, and a CRC-32C.
  - Records are `u32 length | u32 CRC-32C | body`. Bodies are event batches
    (one write and one sync each) or a checkpoint (every instance plus every
    retained history).
  - Replay stops at the first torn or checksum-failing record and truncates
    there. A record that passes its checksum but does not apply is not a
    torn write, so `open()` fails with `log_corrupt` rather than drop it and
    everything after it.
  - Checkpoints write generation N+1 as `.tmp`, sync it, rename it, and
    remove N. They run automatically past `checkpoint_bytes`.
  - With `retain_terminal = false`, a checkpoint also forgets finished sagas,
    which bounds the log by the number of live sagas.
- **Engine** (`engine.hpp`).
  - Scheduling is explicit and deterministic. `poll()` runs one unit of work
    for every due saga, earliest first; `run_until_idle()` repeats it; and
    `next_wakeup()` tells the host when to poll next.
  - It is single-threaded, like `RaftNode`. Re-entering the engine from a
    step returns `busy`.
  - An I/O failure is sticky. Recovery means reopening the engine on the
    same files.
  - `open()` refuses a log whose unfinished sagas name an unregistered
    definition (`unknown_definition`) or one with a different step count
    (`definition_mismatch`).
- **Testing** (`tests/saga/`, 63 tests):
  - **zero duplicate side effects** (`saga_exactly_once_test.cpp`):
    - A bank node with its own disk and an `IdempotencyStore` receives every
      money movement under the step's key.
    - The worker is killed after every possible number of writes, including
      inside checkpoints and between the bank's commit and the worker's
      record. The bank is also killed after each of its commits. A fresh
      worker node then takes over the surviving disk image.
    - The bank's durable records are audited from scratch. Each of the 6
      logical effects is committed exactly once, balances are conserved, and
      every history replays deterministically. Duplicate deliveries are shown
      to have happened and been answered from the record.
    - A control receiver that ignores keys is run through the same crashes
      and does double-apply, so the audit is known to detect duplicates.
    - Resuming with a rotated secret is refused. With verification turned
      off, the same mistake double-debits.
  - replay of every outcome, every prefix of a history, re-enacted crashes,
    detection of each incompatible change and of a single-field tamper
    anywhere in a history, and histories surviving checkpoints;
  - SHA-256 and HMAC test vectors, incremental hashing at every padding
    edge, key sensitivity and injectivity, store duplicates, conflicts,
    restarts, a commit torn at every byte, failed writes, and corrupt or
    duplicated records;
  - backoff math, caps and jitter bounds;
  - definition validation;
  - reducer legality;
  - codec round trips, plus 2,000 random corruptions decoded under
    ASan/UBSan;
  - torn tails cut at every byte, flipped bytes, a corrupt header, a
    checksummed but inconsistent record, and a crash before or after the
    checkpoint rename;
  - sequential, branching and looping workflows; the transition limit;
    reverse-order compensation; cancellation; stuck and resume across a
    restart; exceptions; re-entry;
  - backoff that survives a restart;
  - interrupted attempts, including a step that crashes the process every
    time;
  - **a crash after every possible number of writes** (including inside
    checkpoints), with money conservation and terminal states checked;
  - recovery from every event-boundary image converging to the clean
    outcome;
  - a real on-disk `DirectoryFileSystem` run.
- **Bugs the tests found.** The first version counted crash-interrupted
  attempts against `retry.max_attempts`. The crash-at-every-write test showed
  that a single crash during a step allowing one attempt (a notification)
  failed and rolled back a transfer that had otherwise succeeded. This led to
  the separate interruption budget.
- **Mutation checks.**
  - Putting the attempt number into the idempotency key fails three tests,
    including double-spend detection in the crash test.
  - Compensating oldest-first fails the ordering test.
  - A store that re-executes known keys fails 6 tests, including all three
    exactly-once proofs.
  - A key that varies per retry attempt fails 5 tests.
  - Replay that does not re-enact crashes fails 5 tests.
  - Replay that compares only event types fails 5 tests.
- **Limitations.**
  - `IdempotencyStore` keeps every key forever. Expiring keys would need
    receiver state snapshots, because the committed payloads are the state.
  - Exactly-once holds only for receivers that commit the key with the
    effect. A receiver that ignores the key gets at-least-once delivery.
  - One engine owns a log directory. There is no distributed lease or
    replication, so failover is an external restart on the same storage.
  - Actions run synchronously on the polling thread. Long-running work
    should be started by one step and awaited by a later one, with
    `retryable` used as a poll.
  - Saga data is a flat string map, and writes cannot delete keys.

### Suspension (added for bb-hitl)

A step action may return `StepOutcome::suspend(reason, recheck_at)` when it
cannot proceed for an outside reason, such as a human approval. The engine
records `step_suspended`.

- **Retry budget:** suspension is not an attempt. The reducer gives the
  attempt back, so waiting never spends retries.
- **Re-running:** the step re-runs at `recheck_at`, or sooner when
  `SagaEngine::signal(id)` records `saga_signalled`.
- **Compensations** may not suspend. If one tries, it is treated as a
  transient failure.
- **Replay** reconstructs suspensions from the history and re-issues
  signals, so `verify()` stays exact.

## bb-adapters

`blackbox::adapters` (`libbb-adapters.a`) translates enterprise systems' payloads
into one strongly typed Canonical Enterprise Data Model (CDM) and back. It is an
anti-corruption layer: no vendor type, code or quirk crosses into the model.

- **Value types** (`types.hpp`). Every value is parsed into a type, or the
  record is rejected with an `Issue` that names the field path.
  - `Decimal` is exact: int64 units plus a scale. Equality is by value, so
    1.50 == 1.5.
  - `Money` is an integer count of the currency's ISO 4217 minor units. An
    amount that is not exact (0.005 USD, 1.5 JPY) is refused, never rounded.
  - `CurrencyCode` covers a 40-currency table. `CountryCode` accepts all 249
    assigned ISO 3166-1 codes; UK, EU and XK are refused.
  - `Date` is a validated Gregorian date. `Timestamp` is UTC milliseconds and
    must be parsed from text with an offset: local times are refused.
  - Also: `EmailAddress`, UN/ECE Rec 20 units, and tagged `Id<Tag>` types, so
    a `CustomerId` is not a `SalesOrderId`.
  - JSON floats become decimals by the exact shortest-round-trip rule. See
    the first bug below.
- **Entities** (`cdm.hpp`): Customer, SalesOrder, Worker and SupplierInvoice,
  with `validate()`. The invariants are:
  - every line is in the order's currency;
  - net amount = unit price x quantity, exactly;
  - invoice total = sum of its lines;
  - a worker is terminated if and only if it has a termination date, and
    terminated on or after hire;
  - line numbers are unique.

  Every adapter validates in both directions.
- **Events.**
  - Each translated record becomes a CloudEvents 1.0-shaped `Event`: type
    `blackbox.cdm.<entity>.<upserted|deleted>`, plus source system and object,
    canonical subject, source change time and entity.
  - The `id` is the SHA-256 of the canonical binary encoding. Translating the
    same vendor record twice gives the same id, so consumers can de-duplicate
    redeliveries.
  - The binary form is `BBXE`, size, CRC-32C, then fields. `decode_event`
    rejects any changed byte, any truncation, and an id that does not match
    the content. `to_cloudevent_json` renders structured-mode JSON.
- **Identity map** (`identity.hpp`).
  - It maps (entity type, system, normalized key) to a canonical id. An
    unknown record gets a deterministic id: prefix + 24 hex digits of
    SHA-256. Two gateways mint the same id without coordinating.
  - `link()` records MDM matches, for example "SAP business partner 1000123
    is Salesforce Account 001...". A key maps to one record, and a record
    has one key per system. Anything else is `identity_conflict`, never an
    overwrite.
  - Outbound adapters address records and references through it. A
    reference with no key in the target system is `unmapped_reference`.
  - The map has a CRC-checked snapshot encoding.
- **Formats** (`formats.hpp`), implemented directly.
  - XML: elements, attributes, entities, character references and CDATA.
    DTDs are refused, which closes off XXE and entity expansion, and depth is
    limited.
  - CSV: RFC 4180, strict about stray quotes.
  - JSON: a canonical writer. Parsing reuses bb-contracts' strict parser.
- **Adapters.**

  | System | Formats | CDM |
  |---|---|---|
  | SAP S/4HANA | OData V2/V4 `A_BusinessPartner`, `A_SalesOrder`; IDoc-XML `DEBMAS06/07`, `ORDERS05` | Customer, SalesOrder |
  | Oracle Fusion | REST `accounts`, `salesOrdersForOrderHub`; FBDI `ApInvoicesInterface` + `ApInvoiceLinesInterface` CSV | Customer, SalesOrder, SupplierInvoice |
  | Workday | `Get_Workers` SOAP (with or without the envelope; faults reported) | Worker |
  | Salesforce | sObject REST (single record, query result, sObject Tree) `Account`, `Order` + `OrderItems`; Change Data Capture | Customer, SalesOrder |

  Translations a naive mapping gets wrong, all enforced:
  - **SAP.** IDocs carry keys with leading zeros (KUNNR `0001000123`); OData
    carries them without (`1000123`). Both are normalized to one identity and
    padded again when IDocs are written.
  - **SAP.** OData uses English commercial units (`PC`), IDocs ISO units
    (`PCE`).
  - **SAP.** Prices per N units and wrong totals are refused, and SAP has no
    draft orders.
  - **SAP.** IDoc control times are local times, so the sender's offset must
    be configured.
  - **Salesforce.** 15- and 18-character ids are one identity, and a wrong
    checksum is refused.
  - **Salesforce.** A country given only by name ("Germany") is refused, not
    guessed.
  - **Salesforce.** Read-only fields are never written. CDC `UPDATE` events
    carry only the changed fields, so they are refused with
    `partial_change_requires_fetch`: a partial record never becomes an entity.
  - **Oracle.** The order date is the seller's calendar day from
    `TransactionOn`, not that instant converted to UTC.
  - **Oracle.** FBDI invoices are keyed by supplier and invoice number. The
    pinned FBDI column layout is in `oracle.hpp`.
  - **Workday.** Only the WORK email and the primary job are read, and the
    cost centre is the organization of type COST_CENTER. Zoned xsd:dates are
    accepted.

  A field the target cannot hold is reported as a `field_not_supported`
  warning. It is never dropped silently.
- **Gateway** (`gateway.hpp`). `ingest(format, payload)` returns events plus
  per-record issues, and `render(event, format)` returns a vendor payload. All
  systems share one identity map. A document with many records emits an event
  for each valid record and reports each invalid one by path; no record is
  ever emitted partially.
- **Testing** (`tests/adapters/`, 49 tests):
  - published reference values: ISO country count, leap years, offsets,
    OData V2 dates, and Salesforce id checksums;
  - realistic payloads for every format, including the rejection paths;
  - the same SAP order through OData and through ORDERS05 producing the
    identical CDM record, and DEBMAS's `0001000123` resolving to OData's
    sold-to `1000123`;
  - a Salesforce order rendered to SAP only after its account is linked;
  - corruption: every flipped byte of an event is detected, and identity
    snapshots are left unchanged on bad input;
  - XXE and "billion laughs" are refused, and 5,000 corrupted XML/CSV inputs
    are each parsed or rejected without crashing;
  - **bi-directional property tests**: 120 random entities per format (40
    for the cross-system test), with markup metacharacters and non-ASCII
    text, go outbound then inbound and come back equal, with the same
    canonical id, for all ten bi-directional formats. One customer linked in
    SAP, Oracle and Salesforce resolves to the same canonical record from
    all three.
- **Bugs the tests found.**
  - `Decimal::from_double` first used a 1e-9 relative tolerance. That is +-10
    at 10^10, so a JSON amount of 12345678901.23 would have become
    12345678901. The cents were lost silently, which is exactly what this
    layer exists to prevent. It was replaced by an exact shortest-round-trip
    check.
  - Zero-padded line numbers longer than 9 characters (Salesforce
    `OrderItemNumber` "0000000001") were rejected.
  - `Decimal::parse` accepted ".5", contrary to its stated grammar.
- **Mutation checks.**
  - SAP keys keeping leading zeros: 4 tests fail.
  - Skipping DTDs instead of refusing them: the XXE test fails.
  - Not verifying Salesforce checksums: 1 test fails.
  - Letting a record take a second key per system: 1 test fails.
  - Truncating inexact money: 2 tests fail.
- **Limitations.**
  - The adapters translate documents. Transport (HTTP, OAuth, SAP RFC/ALE,
    SFTP for FBDI, CometD or Pub/Sub) is the host's job.
  - The CDM covers four entities; vendor fields outside them are not
    modeled.
  - Workday outbound renders the Worker document. Changes inside Workday go
    through business-process operations (Hire_Employee, ...), which are not
    issued.
  - FBDI column positions are pinned and must match the target's template
    version.
  - The identity map is in memory with a snapshot encoding. Persisting it,
    for example as saga state, is up to the host.

## bb-policy

`blackbox::policy` (`libbb-policy.a`) is the centralized RBAC + ABAC policy
engine. One compiled `PolicySet` decides every RPC and every database
statement, row read and row write. The same identity, role, tenant,
sensitivity and financial rules therefore hold whichever path reaches the
data.

- **Identity** (`credentials.hpp`).
  - A `Principal` (subject, tenant, roles, clearance, MFA, custom attributes,
    validity window) is trusted only after a `CredentialAuthority` has
    verified it. Callers present a token, never a bare claim.
  - Token format: `bbp1.<key id>.<hex payload>.<hex HMAC-SHA256>`. The HMAC
    is checked in constant time before the payload is decoded, and the
    payload is a canonical encoding (trailing bytes and unsorted attributes
    are refused).
  - Keys rotate: an authority verifies with any key it holds and signs with
    one of them. Retiring a key id invalidates every token signed with it,
    and relabelling a token with another key id breaks its signature.
- **Policy documents** (`policy.hpp`): strict JSON (unknown keys are errors,
  reported with a path and line:column). It defines:
  - roles, with acyclic inheritance;
  - grants: action globs x resource globs, where resources are named
    `<type>/<id>` (`table/payments`, `rpc/ledger.PostPayment`);
  - per-currency approval limits and a `cross_tenant` flag on roles;
  - `deny` / `permit` rules with a `when` condition;
  - the financial actions and per-currency dual-control thresholds.
- **Conditions.** A small expression language compiled once into a node
  array. It covers `subject.*`, `resource.*`, `approver.*`, `action` and
  `env.*` (UTC hour and weekday); literals; the sensitivity constants;
  `== != < <= > >= in ! && ||`; and `has()` and `starts_with()`.
  - Absent attributes are null. Ordering against null is false.
  - A type error makes the condition *indeterminate*, and an indeterminate
    deny rule denies (fail closed).
  - Length, depth (64) and node count (1024) are bounded.
- **Evaluation** is deny by default. The first failing step decides, so the
  reason is specific:
  1. the credential's validity window contains `env.now_ms`;
  2. a tenant-scoped resource belongs to the subject's tenant, unless a
     role is `cross_tenant`;
  3. clearance >= sensitivity;
  4. no matching deny rule holds;
  5. a role grant or a permit rule covers the action;
  6. financial controls, for financial actions on a resource with an
     amount:
     - |amount| must be within the subject's highest approval limit in that
       currency;
     - at or above the dual-control threshold, a co-signer is required. The
       co-signer must be verified, a different subject, in the same tenant,
       valid now, and with a limit that covers the amount.

  Steps 1-3 and 6 are mandatory: no permit rule overrides them. Amounts are
  exact decimals compared across scales, never floating point.
- **Partial resources.** A statement-level check runs before any row is read,
  so the row attributes (tenant, amount, currency, custom attributes) are
  *unknown*, not absent. Conditions then use three-valued logic:
  - an undecided permit rule grants provisionally;
  - an undecided deny rule does not fire.

  Both are safe because every row is checked again with its real
  attributes. This is what lets "own rows only" rules
  (`resource.owner == subject.id`) work on a whole query. DDL has no row
  phase, so it is never evaluated as partial.
- **Engine and audit.**
  - `PolicyEngine::install()` swaps the active set atomically. Decisions
    already running finish on the snapshot they took, and each SQL
    statement uses one snapshot for all its rows.
  - `AuditLog` is a SHA-256 hash chain: each record covers its fields and
    every record before it. Altering, removing, reordering or truncating
    records breaks `verify()`. A bounded log keeps the chain hash of the
    last dropped record as its anchor.

### Enforcement on every database call

bb-storage has a policy-neutral hook, `sql/access_control.hpp`. A `Session`
opened with `Database::connect(controller)` consults the controller at three
points that no statement can route around.

- **Statement.** After optimization and before any storage access, the
  controller receives a per-table summary: the action, the columns read and
  the columns written. The summary is computed from the physical plan,
  including subquery plans.
  - Columns read are scan outputs plus every column that a scan filter,
    index seek key, filter above an UPDATE/DELETE scan, SET expression or
    CHECK constraint examines.
  - A `for_update` scan counts only what its predicates examine, so
    `UPDATE t SET a = 1` does not read every column.
  - DDL is summarized too. `CREATE INDEX` reads the indexed columns.
  - `EXPLAIN` is checked as well.
- **Row read.** Every row of every table or index scan goes to
  `row_visible()` *before* the statement's own predicates run. That covers
  queries, subqueries, and the scans that find UPDATE/DELETE targets. A
  hidden row cannot be returned, counted, joined, updated or deleted. It
  cannot be probed through a predicate error either: `1 / (id - 4)` on
  another tenant's row 4 raises nothing.
- **Row write.** Every INSERT / UPDATE / DELETE row goes to
  `check_row_write()`, and UPDATE sends both images. A denial raises
  `permission_denied` and the statement rolls back atomically. Inside
  BEGIN the transaction is marked failed.

`DatabaseOptions::require_access_control` makes a database fail closed:
unguarded sessions refuse every statement. FK and unique probes are integrity
checks, not reads, so they bypass `row_visible()`. `Database::analyze()` is an
administrative call outside sessions.

`PolicyAccessController` implements the hook for one verified principal, and
`open_guarded_session()` verifies the token first. A `TableResource`
describes each table to the controller:

- its sensitivity, and column sensitivities (e.g. `iban: restricted`);
- the tenant column, which turns on row-level isolation;
- the amount column and its currency (a column or a fixed code), and
  attribute columns.

The checks it makes:

- **Statement:** `db.<action>` at the highest sensitivity among the columns
  touched.
- **Row read:** `db.select` with the row's attributes. Reads are counted,
  not audited.
- **Row write:** `db.insert`, `db.update` (both images: a row cannot be
  moved to another tenant, nor an approved payment edited) and `db.delete`.
  Money columns must be DECIMAL or integer.

Unclassified tables get the catalog default, which is `restricted`.

### Enforcement on every RPC

`RpcGuard::dispatch` runs these steps for each `RpcRequest` envelope (method,
credential, optional co-signer token, body), before any handler code:

1. decode the envelope, which must be exact (no truncation or trailing
   bytes);
2. refuse unregistered methods;
3. verify the credential and the co-signer;
4. *describe* the resource from the body, server side. Tenant, amount and
   currency come from the payload the handler will act on, never from a
   caller's claim. A describer cannot rename the resource or lower its
   sensitivity;
5. `engine.authorize("rpc.call", "rpc/<method>")`;
6. run the handler. Exceptions are contained as `handler_failed`.

Refusals before step 5 are audited as `invalid_request`, so the chain covers
every call. `attach(guard, connection)` serves a guard on every peer stream
of a bb-wire `Connection`: success uses `reply()`, anything else
`reply_error()`.

### Tests (`blackbox_policy_test`)

- Primitives: amounts, globs, credentials (every one-character forgery,
  splicing, key rotation, random tokens, truncation), and the condition
  language (semantics, partial logic, malformed and random input).
- Engine: compile errors with paths, every decision code, a 20,000-request
  randomized check that every permit satisfies all mandatory controls, audit
  tamper detection, and atomic hot swaps under four concurrent deciders.
- SQL: tenant isolation across 11 query shapes, predicate-error probing,
  cross-tenant writes, restricted columns (7 leak shapes plus EXPLAIN),
  approval limits with atomic multi-row rollback, dual control, rules on
  both images, row-by-row permit rules, DDL, expiry mid-session, hot swaps,
  the fail-closed database, and the exact summaries the engine produces.
- RPC: the envelope codec, every refusal path (each proving the handler
  never ran), dual control, describer abuse, auditing, envelope fuzzing,
  and a guard on a live loopback connection.

## bb-nl2sql

`blackbox::nl2sql` (`libbb-nl2sql.a`) is a deterministic natural-language-to-SQL
compiler. It uses no model and no randomness: the same question, catalog,
policy, viewer and clock always give byte-identical SQL.

```
question ──parse_question──► Intent ──lower──► IR ──emit──► SELECT AST
intent JSON ─parse_intent_json─┘                              │
hand-written SELECT ──parse──────────────────────────────────►┤
                                                              ▼
                 secure_select (RLS + masking into the AST) ──► finalize
```

- **Lexicon** (`semantic.cpp`). It is derived from the live catalog in
  table-id and column order, and rebuilt whenever `Catalog::version()`
  changes. It holds:
  - table and column names in singular and plural, with `_` read as a space;
  - `<table> <column>` and `table.column` forms;
  - annotation synonyms (for example `value` for `payments.amount`).

  Lookups return every candidate.
- **Question front end** (`question.cpp`). A tokenizer keeps the original
  spelling of values. A keyword-driven state machine then reads:
  - measures: count, count distinct, sum, average, min, max;
  - groupings: `by`, `per`, `for each`;
  - filters: around 70 operator phrases;
  - sorting and `top`/`bottom`/`latest` N;
  - time ranges: rolling `last N units`, `this` and `last` calendar periods,
    `today`, `since`, `before`, `after`, `on`, `between`, and `in <year>`.

  Vocabulary phrases match longest first. Every token must be accounted for,
  so an unknown word is an error whose span points at it. A phrase that names
  both a table and a column ("currencies") is the entity only when nothing
  else in the question is a field or measure.
- **Intent JSON** (`intent.hpp`) is the same `Intent`, for upstream tool
  calls. It is strict: unknown keys are refused, and floats are refused
  (amounts must be strings). It must say `"operation": "read"`.
- **Lowering to the IR** (`lower.cpp`) resolves every name against the live
  catalog.
  - The entity is the named table, or the one table from which every phrase
    resolves.
  - Joins follow foreign keys **many-to-one only**, so they never multiply the
    entity's rows and totals stay right. Joins are LEFT when the FK is
    nullable.
  - Aggregates are type-checked, and values are cast to the column type.
    Bare words compare case-insensitively; quoted values compare exactly.
  - Time ranges become closed-open day bounds from the caller's clock
    (weeks start on Monday, months clamp).
  - Limits default to 1000 and are capped at 10000.
  - Every ambiguity (field, entity or join path) is an error naming the
    candidates.
- **Security injected into the AST** (`security.hpp`). Every reference to a
  catalog table is replaced by a derived table under the same name, at any
  depth: FROM lists, either side of every join kind, derived tables, and
  IN / EXISTS / scalar subqueries:
  `(SELECT <masked columns> FROM t WHERE t.tenant = ? ...) AS t`.
  - RLS values are bound parameters. Because the filter sits inside the
    table reference, it holds for outer joins and cannot be undone by any
    outer clause.
  - Masks are `redact`, `keep_last` (keep the last N characters), `email`,
    `nullify` and `deny`. They are exposed under the column's own name, so
    every use of the column sees only the masked value. For example,
    `WHERE iban LIKE 'DE89%'` finds nothing.
  - Masks are dynamic: `unmasked_roles` see the raw column.
  - Denied columns are dropped from `*` and refused by name.
  - Tables with no row filter that are not listed as unrestricted are
    refused (fail closed).
  - `validate()` checks the policy against the live catalog on every
    compile.
- **Mutations are blocked at four layers:**
  1. mutation verbs anywhere in a question (outside quoted values and
     vocabulary phrases);
  2. any intent operation other than `read`;
  3. any statement other than one SELECT. Stacked statements fail to parse.
  4. the final gate: the printed SQL is re-parsed and must equal the
     secured SELECT AST, placeholders included, then it is bound against
     the live catalog.

  The output is the SQL, parameters in placeholder order, output columns
  and a SHA-256 fingerprint. `execute()` refuses a query compiled against an
  older catalog version (`stale_catalog`).

Tests (`blackbox_nl2sql_test`):

- **Grammar:** the grammar, intent JSON, mutation refusal and diagnostics.
- **Exact answers:** checked on the real engine, including FK joins and
  time ranges pinned to a fixed clock.
- **RLS:** injected as parameters, two tenants plus bypass and stranger
  viewers, and 12 hand-written query shapes (every join kind and
  subqueries).
- **Masking:** non-probeable masks and denied columns.
- **Fail closed and validation:** unprotected tables fail closed, only
  SELECT compiles, ambiguity is reported rather than guessed, policies are
  validated, and compiled queries go stale.
- **Determinism:** fresh compilers, synonym phrasings and JSON all produce
  the same bytes.
- **Fuzzing:** 3000 random questions, each executed and checked for no
  cross-tenant, unmasked or denied data.

## bb-hitl

`blackbox::hitl` (`libbb-hitl.a`) provides Human-in-the-Loop cryptographic
approval gates. A high-risk workflow step or AI tool call is suspended until
enough authorized people sign it off, each with their own private key.

- **Signatures** (`ed25519.hpp`) are Ed25519 (RFC 8032) and SHA-512
  (FIPS 180-4), implemented directly.
  - Public keys only: the gate holds no secret that could mint an approval.
    HMAC could not give that guarantee.
  - The field uses 16-bit limbs in int64. The curve constants (d, √−1 and
    the base point) are derived at first use from their definitions.
  - Signing uses a constant-time ladder and constant-time reduction mod L,
    and wipes secrets after use. Verification uses Shamir's double-scalar
    trick (public inputs only).
  - Verification is strict: it rejects S ≥ L, non-canonical points and
    undecodable keys.
  - Tested against the RFC 8032 vectors and vectors from the RFC's
    reference implementation.
- **Policy.** Rules are ordered and the first match wins. A `GateRule` has:
  - an action glob, such as `*transfer*` or `tool:*.delete*`;
  - optional attribute thresholds, compared as exact decimals by |value|.
    A non-decimal value fails closed;
  - a risk level and a TTL;
  - a `Requirement`: quorum, accepted approver roles, separation of duties
    (the requester may not approve), same tenant, and an optional veto
    (one authorized rejection rejects).
- **Requests.**
  - The ID derives from the request's stable parts: correlation, action,
    payload digest, tenant and requester. Retried, crashed and replayed
    callers therefore find their existing request.
  - The digest approvers sign is SHA-256 over everything: action, payload
    digest, attributes, risk, requirement, creation time and expiry.
  - A decision is a domain-separated, length-prefixed message signed by the
    approver's key. `decide()` checks it in order:
    1. a known, unrevoked key;
    2. the digest matches;
    3. the signature verifies;
    4. it was signed inside the request's lifetime (with clock skew allowed);
    5. the approver's role, tenant and separation of duties;
    6. one vote per approver.

    Re-delivering an accepted decision is a no-op.
- **Execution binding.** `consume(id, payload digest, consumer)` claims an
  approved request once:
  - the executed payload must hash to the approved digest (no approving A
    and executing B);
  - only one consumer may claim it, though the same consumer may re-claim it
    (an at-least-once step re-running);
  - claims are only valid until expiry.
- **Durability and tamper evidence.** Each record is framed as
  `[len][~len][payload][chain]`, with
  `chain = SHA-256(previous chain || payload)`, and synced before the call
  returns.
  - Recovery replays the log and re-verifies every signature against the
    public key recorded with it, so revoking a key later does not rewrite
    history.
  - Any changed byte fails with `log_corrupt`. Storing the length with its
    complement means a damaged length is never mistaken for a torn tail.
    Only a truly torn final record is dropped.
- **Certificates.** An approved request yields an `ApprovalCertificate`.
  `verify_certificate()` checks it offline: it recomputes the digest and
  re-applies the requirement to every signature.
- **Workflows** (`integrations.hpp`). bb-saga gained
  `StepOutcome::suspend(reason, recheck_at)` and two events,
  `step_suspended` and `saga_signalled` (see bb-saga).
  - `gated_step()` correlates on the step's HMAC idempotency key.
  - A pending request suspends the step until expiry.
  - An approved one is consumed with that key, then the action runs.
  - A rejected, expired or cancelled one becomes `fatal`, and the saga
    compensates.
  - `WorkflowWaker` reads the saga ID from the request itself, which survives
    restarts. It queues wakes from gate listeners and `pump()` delivers them
    on the engine thread.
  - Replay verification covers suspensions and signals.
- **AI tool calls.** `ToolGateway::invoke()`:
  - canonicalizes the JSON arguments (sorted keys, no whitespace), so the
    signed digest is independent of formatting;
  - copies the declared arguments into the request's attributes for
    thresholds and for the approver;
  - suspends gated calls with `awaiting_approval`.

  Re-invoking the same call after approval runs the tool exactly once, and a
  repeat returns the recorded output. Changed arguments are a new request.
  The agent (the requester) cannot approve its own calls even if it holds an
  approver key.

Tests (`blackbox_hitl_test`) cover:

- **Cryptography:** FIPS and RFC vectors, longer reference vectors, bit-flip
  tampering of signature, message and key, S+L malleability, non-canonical
  keys, and deterministic signing.
- **The gate:** policy, quorum, every requirement failure, veto, expiry and
  cancel, payload and consumer binding, and certificates with tampering.
- **Durability:** restart and revocation after the fact, a byte flip
  anywhere in the log refused, crash snapshots at every step plus a torn
  tail, and concurrent approvers.
- **Workflows on a real engine:** suspension without spending retries,
  quorum wake-up, rejection and expiry compensating, cancel, retries reusing
  one approval, restart while suspended, and replay determinism for each.
- **Tool calls:** ungated runs, waiting then executing exactly once,
  argument binding and canonicalization, thresholds on string and numeric
  arguments, rejection, and blocking agent self-approval.

## bb-ledger

`blackbox::ledger` (`libbb-ledger.a`) is an append-only SHA-256 Merkle-tree
audit ledger. Every request, policy decision, SQL statement, workflow
transition and approval becomes a leaf of one RFC 9162 tree, and the ledger
regularly commits to the whole log with an Ed25519-signed tree head (STH).

- **Merkle trees** (`merkle.hpp`) follow RFC 9162 §2.1:
  - leaf = `SHA-256(0x00 || data)`, node = `SHA-256(0x01 || l || r)`. The
    domain separation prevents second-preimage attacks.
  - MTH uses a largest-power-of-two split. Proofs are PATH (inclusion) and
    PROOF/SUBPROOF (consistency), and the verifiers implement §2.1.3.2 and
    §2.1.4.2 literally.
  - `MerkleTree` stores every complete aligned subtree (about 2 hashes per
    leaf). Append is amortized O(1); any prefix root or proof is O(log n).
  - Tested against known answers from a literal transcription of the RFC's
    recursive definitions, and exhaustively for every inclusion and
    consistency proof of trees up to 70 leaves, including tampered,
    truncated, extended, wrong-index and wrong-root variants.
  - Note: a proof does not bind the tree size (leaf 0 of 3 and of 4 share a
    path shape). The size comes from the signed tree head, which
    `verify_entry_inclusion` checks.
- **Entries** have a kind (request, policy_decision, sql_query,
  workflow_transition, approval, custom) and record source, actor, action,
  target, outcome and sorted details. The encoding is canonical and strict:
  keys must be strictly ascending and trailing bytes are refused. The
  timestamp is assigned by the ledger and never goes backwards.
- **Log** (`ledger.hpp`). Records are framed as
  `[len][~len][type + payload][CRC-32C]` and synced per append.
  - There are two record types, entries and STHs. STHs are written every
    `checkpoint_every` entries or on `checkpoint()`.
  - `open()` and `verify()` re-read the bytes and recompute every leaf and
    root. Each STH's signature, log id, size ordering and root are checked
    against the recomputed tree.
  - Random damage fails the CRC or the complemented length (`log_corrupt`).
    The complemented length means a damaged length can never pass for a
    torn tail.
  - A careful edit that keeps framing and CRCs valid — rewriting, deleting
    or reordering entries — contradicts the first STH covering it
    (`tampered`). The report names the window `[previous STH size, STH size)`
    the change must lie in.
  - A rebuilt log signed with another key, or an edited STH, fails
    `bad_signature`. Only a truly torn final record is dropped.
  - `verify()` on a running ledger also notices the file losing or changing
    committed entries behind its back.
- **Monitoring.** `LedgerMonitor` holds the newest STH it trusts, and
  accepts a new one only if it is signed by the ledger key and comes with a
  valid consistency proof from the trusted size.
  - A smaller head is a `rollback`; a head that cannot be proven to extend
    the trusted one is `not_consistent`.
  - This catches truncation (which is locally a valid, shorter log) and
    insider rewrites re-signed with the real key.
- **Sinks** (`sinks.hpp`), with the small hooks they needed:
  - **request:** `RpcGuard::set_observer` reports `RpcAudit` (method,
    verified caller and co-signer, status, decision, body).
  - **policy decision:** `PolicyEngine::add_observer` fires on every
    `authorize()` decision. Row-visibility `evaluate()` calls are counted,
    not logged.
  - **SQL statement:** `DatabaseOptions::statement_observer` fires after
    every `Session::execute()`, including refused, failed and
    transaction-control statements. `Session::set_actor` carries the
    principal (`open_guarded_session` sets it).
  - **workflow transition:** `SagaEngineOptions::on_event`.
  - **approval:** an `ApprovalGate` listener.

  Credentials are never recorded. SQL parameter values are recorded only as
  a SHA-256 commitment; the SQL text is recorded. A failed append is
  counted in `LedgerStats::append_failures`, and the audited operation is
  not undone.

Tests (`blackbox_ledger_test`):

- **Merkle:** RFC known answers and exhaustive proofs.
- **Ledger:** proofs against STHs; restart and torn writes; every sampled
  bit flip detected; a careful attacker caught, with the suspect window;
  deletion and reordering; a foreign-key rebuild and edited heads; monitor
  rollback and insider forks; `verify()` under a running ledger; concurrent
  appends; storage failures.
- **Sinks:** one end-to-end run through a guarded SQL session, the RPC
  guard, a gated saga and the approval gate, with every entry proven
  against a signed head and checked for leaked tokens and parameter values.

## bb-cli

`blackbox::cli` (library file `libbb-cli.a`) plus the `blackbox` executable,
built by target `blackbox_cli_main`. The whole program is
`blackbox::cli::run(args, Streams{in, out, err})`. `main.cpp` only adapts
`argv` and the standard streams, so integration tests drive the CLI in-process
under the sanitizers, and a second suite runs the real binary.

| Command | Does |
|---------|------|
| `blackbox validate [--format=text\|json] [--strict] [-q] <contract>...` | Validates contracts; `-` reads stdin; `--strict` fails on warnings |
| `blackbox plan [--format=text\|json] <topology>` | Topology → contracts → `resolve_dependencies` → `pack_services`, plus a check against `nodes.count` |
| `blackbox inspect [--format=text\|json] <file>` | Shows a contract with every default applied (JSON output is a canonical contract and a fixed point), or summarizes a topology |

**Output conventions:**

- Results go to stdout and diagnostics to stderr, rendered compiler-style with
  source snippets. Resolver diagnostics are rendered against the contract file
  that declared the dependency.
- `--format=json` writes one JSON document to stdout and keeps stderr empty.
- Exit status is `0` on success, `1` for invalid input or an infeasible plan,
  and `2` for usage errors. Unknown commands and options get "did you mean"
  hints.

## bb-agent (Governed Agentic Runtime Bridge)

`blackbox::agent` (`src/agent/`, `include/blackbox/agent/`) connects a bb-lm
model running on bb-runtime to the rest of the system:

- bb-policy decides;
- bb-storage holds the data;
- bb-nl2sql writes the queries;
- bb-hitl collects human sign-off.

The model is **untrusted**. It can only *propose* tool calls in the chat
grammar, and every proposal is mediated before anything runs.

```
user text ─► ChatTemplate (C++ twin of bb_lm) ─► LanguageModel (bb-runtime Transformer)
                                                        │ generated ids
                                                        ▼
                         parse_assistant (strict grammar; off-grammar ⇒ nothing runs)
                                                        │ ChatToolCall
                                                        ▼
  identity ► replay ► registry ► schema ► budget ► agent_policy ► assessment ► user_policy
           ► spend_cap ► approval ► execution (guarded SQL session) ► sanitized output
                                                        │
                       MediationLog (hash chain) ◄──────┘──► tool result back to the model
```

### Pipeline

Each stage can refuse. Every outcome is appended to the hash-chained
`MediationLog`, whether the call ran or not.

| Stage | What is enforced |
|-------|------------------|
| identity | Both credentials (the human's and the agent's) are re-verified at every call. A token that expires mid-session stops the next call. Sessions open only for distinct principals of the same tenant. |
| replay | A call id that already executed returns its recorded result, so the tool runs exactly once. The same id with different arguments is refused. |
| registry | The tool is registered. |
| schema | Strict JSON-Schema subset. `additionalProperties: false` is mandatory everywhere. Strings need a `maxLength`, enum or format; arrays need `maxItems`. There are **no floats**: money is a `"decimal"` string parsed exactly. |
| budget | The tool-call budget per session and the maximum calls per model turn. |
| agent_policy | bb-policy: the **agent** principal needs `tool.invoke` on `tool/<name>`. This is a capability check, at the tool's sensitivity, with no amount. |
| assessment | The tool reads, *as the user*, the facts it will act on, such as supplier status and contracted price. The model never supplies an amount. |
| user_policy | bb-policy: the **user** needs the same call **with the assessed amount**. That covers tenant, clearance, rules and approval limits. `dual_control_required` is routed to approval. |
| spend_cap | The session's committed spend per currency for mutating tools. |
| approval | Runs when a bb-hitl gate rule matches. When policy demanded dual control, a matching rule is mandatory; otherwise the call is refused. The call waits (`awaiting_approval`, `resume()`) until it is signed. Each approving signer is re-checked by bb-policy as the dual-control co-signer, built from the approver directory entry whose Ed25519 key signed. The approved request must carry the *same* assessed amount, then it is consumed for exactly these arguments. |
| execution | The tool runs in a `GuardedSession` for the user, so bb-storage re-applies row-level security, row-write checks and financial limits, with the co-signer set as approver. |
| output | The output is sanitized (UTF-8) and truncated, then encoded as plain text: it can never contain a control token. |

The agent's effective authority is the **intersection** of its own and the
user's. A read-only agent cannot order for a buyer, and a procurement agent
cannot exceed an analyst.

### Enterprise tools

All amounts use exact decimal arithmetic (`decimal_add` / `decimal_multiply`
on `policy::Amount`).

| Tool | Kind | Behaviour |
|------|------|-----------|
| `sql.query {question}` | read, internal | bb-nl2sql compiles the question for the *user*, with row-level security and masking injected into the AST. The query runs in the user's guarded session, and its SQL is shown to the model. |
| `costing.estimate {lines[], currency}` | read, confidential | Uses the cheapest contracted rate per SKU. A SKU priced in another currency is an error: there is no guessed FX conversion. |
| `procurement.create_purchase_order {supplier_id, sku, quantity, currency, justification}` | write, confidential, financial | The supplier must be approved and visible to the user. The price comes from `cost_rates`. At execution the price is read again and must equal the assessed one. The PO id derives from the call id, so a replay can never create a second order. |

`enterprise_schema()`, `enterprise_table_resources()`,
`enterprise_data_security()` and `enterprise_annotations()` provide the
matching DDL, bb-policy classification, nl2sql row filters and masks, and
vocabulary.

### C++ tokenizer and chat template

The bridge runs without Python, so `agent::Tokenizer` reimplements
bb_lm.tokenizer exactly:

- it reads `.bbtok` with the same validation, including SHA-256, and
  `to_bytes()` writes the same file back byte for byte;
- it applies NFC per UAX #15, including algorithmic Hangul, canonical
  reordering and composition exclusions;
- it uses the same pre-tokenizer rules and BPE.

The Unicode data (letter / number / whitespace classes, decompositions,
compositions and combining classes) is generated from the same Python's
`unicodedata`, currently Unicode 13.0.0, by
`python/tools/gen_unicode_tables.py` into `src/agent/unicode_tables.inc`.

NFKC tokenizers are refused at load time. `SpecialMode::as_text` is the
default for every untrusted string. `ChatTemplate` mirrors `chat.py`, and its
canonical JSON matches `json.dumps(sort_keys=True, separators=(",", ":"),
ensure_ascii=False)` exactly.

`python/tests/test_agent_parity.py` drives `blackbox_agent_probe` and checks
the two implementations against each other:

- encode, in all three special modes, for NFC and NONE tokenizers, over 2 510
  multilingual and combining-heavy strings;
- NFC against `unicodedata`;
- pre-tokenizer chunking;
- `decode` with U+FFFD replacement;
- the chat template, including tool calls and tool schemas;
- `.bbtok` rewrite.

### Model

`LanguageModel` is a single autoregressive sequence (`append` → next-token
logits, `reset`). `RuntimeLanguageModel` runs a bb-lm checkpoint on the
bb-runtime `Transformer` with resident weights and a paged KV cache.
`Sampler` is greedy or temperature/top-k with a seeded splitmix64, so it is
deterministic.

Several sessions can share one model. When the model switches to another
session, that session's own context is re-fed from scratch, so no context
leaks between sessions. Sessions must be destroyed before their bridge.

### Turn statuses

| Status | Meaning |
|--------|---------|
| `completed` | The model answered. |
| `awaiting_approval` | Pending HITL request ids are listed; `send()` is held back until `resume()`. |
| `malformed_output` | Nothing the model proposed in that turn ran, and the context is closed with `<|end_of_turn|>`. |
| `context_exhausted` | The conversation no longer fits the model's context. |
| `turn_limit` | The turn limit was reached without a final answer. |
| `rejected_input` | The input was oversized or not valid UTF-8. |
| `model_error` | The runtime failed. |

**Tests.** The gtest suite `blackbox_agent_test` (35 tests) runs against real
bb-policy, bb-storage, bb-nl2sql and bb-hitl instances. A scripted
`LanguageModel` test double emits exact proposals. A random-weight
bb-runtime model checks that the loop is bounded and deterministic, and that
nothing executes without both permits. `bb_lm.test_agent_parity` (CTest label
`agent`) is the cross-language check.

## bb_lm.tokenizer (Python)

`python/bb_lm/tokenizer/` is a standalone byte-level BPE tokenizer written
from scratch on the Python standard library alone (`re`, `unicodedata`,
`hashlib`, `struct`). It uses no `tokenizers`, `tiktoken`, `sentencepiece` or
`regex` package.

| Module | Role |
|--------|------|
| `normalization.py` | `NONE` / `NFC` (default) / `NFKC`. Rejects lone surrogates. Never changes whitespace, line endings or case. |
| `pretokenize.py` | Splits text into chunks that merges cannot cross, using GPT-4-style rules (contractions, letter runs with one prefix, digits in groups of 1–3, punctuation runs, whitespace rules). Letters are `L*` **and** `M*`, so combining marks stay inside their word. |
| `special_tokens.py` | 64 fixed special slots: 15 named tokens and `<\|reserved_N\|>` for the rest. |
| `trainer.py` | Counts chunks (optionally in a `multiprocessing` pool), then runs the incremental pair-frequency merge loop. |
| `bpe.py` | `Tokenizer`: encode / decode / `StreamDecoder`. |
| `serialization.py` | Binary `.bbtok` (canonical) and `.json` (for inspection). |
| `chat.py` | Chat template, tool-call framing, `parse_assistant`. |
| `__main__.py` | `python -m bb_lm.tokenizer {train,encode,decode,inspect,convert}` |

**Id layout.** The layout is fixed so that the C++ runtime can hard-code it:

| Ids | Tokens |
|-----|--------|
| `0 .. 63` | special tokens: `0` pad, `1` begin_of_text, `2` end_of_text, `3-6` system/user/assistant/tool, `7` end_of_turn, `8` tool_call, `9` /tool_call, `10` tool_sep, `11` tool_result, `12` /tool_result, `13` tools, `14` /tools, `15-63` reserved |
| `64 .. 319` | one token per byte value (`64 + b`) |
| `320 .. V-1` | merge of rank `r` is token `320 + r`, with bytes = left bytes + right bytes |

The default `vocab_size` is **32 000**, which is 64 + 256 + 31 680 merges.
Because encoding is byte-level, any string can be encoded and there is no
`<unk>`. `decode(encode(s)) == normalize(s)` holds for all `s`, and with
`NONE` it gives back exactly `s`.

**Training.** Each document is split on special-token spellings, which are
never learned. The pieces are then normalized, pre-tokenized and counted as
distinct chunks. The merge loop keeps `pair → count` and `pair → chunks`
indexes and updates them only for the chunks a merge touches. It uses a
max-heap with lazy invalidation and breaks ties by the smallest
`(left, right)` id pair. Training stops at the target size or when the best
pair falls below `min_frequency` (default 2). The result depends only on the
multiset of chunks, never on document order. Encoding merges the
lowest-ranked adjacent pair repeatedly, which provably reproduces the
trainer's segmentation of every training chunk. The 32k test checks this for
all 38 209 chunks.

**Special tokens and tool calls.** `encode()` emits a special id only for
names in `allowed_special`. By default, any special spelling found in the
text raises `ValueError`. Pass `disallowed_special=()` to encode such
spellings as plain text. Special tokens are split out before normalization,
so NFC (`>` + U+0338 → `≯`) cannot damage a token and NFKC (full-width
`＜｜…｜＞`) cannot create one. The chat template encodes all message text
(content, tool names, JSON arguments and results) with special spellings as
plain text. A user who types `<|tool_call|>` therefore produces byte tokens,
never id 8. Layout:

```
<|begin_of_text|><|system|>…<|tools|>[schemas]<|/tools|><|end_of_turn|>
<|user|>…<|end_of_turn|>
<|assistant|>…<|tool_call|>name<|tool_sep|>{canonical json}<|/tool_call|><|end_of_turn|>
<|tool|><|tool_result|>name<|tool_sep|>…<|/tool_result|><|end_of_turn|>
```

`parse_assistant(ids)` is a strict state machine. Unterminated, nested or
stray calls, foreign special tokens, invalid UTF-8, bad tool names and
non-object JSON arguments each raise `ToolCallParseError`.

**`.bbtok` layout** (little-endian):

| Offset | Size | Field |
|--------|------|-------|
| 0 | 8 | magic `BBTOK\0\r\n` (the CR LF detects text-mode corruption) |
| 8 | 4 | u32 format version = 1 |
| 12 | 1 | u8 normalization (0 NONE, 1 NFC, 2 NFKC) |
| 13 | 1 | u8 pre-tokenizer id (1) |
| 14 | 2 | u16 reserved = 0 |
| 16 | 4 | u32 S (special count) |
| 20 | 4 | u32 M (merge count) |
| 24 | 4 | u32 vocab size = S + 256 + M |
| 28 | 4 | u32 reserved = 0 |
| 32 | … | S × (u8 len, ASCII name) |
| … | 8M | M × (u32 left, u32 right) |
| end−32 | 32 | SHA-256 of every preceding byte |

The vocabulary bytes are derived from the merges, so a file cannot contain a
vocabulary that disagrees with them. The loader checks the digest, every
header field, the exact length (no trailing bytes) and every merge operand,
which must be a byte token or an earlier merge. Writes are deterministic and
atomic (temp file + `os.replace`). A 32k file is 254 485 bytes and loads in
about 100 ms.

**Tests.** `python/tests/` contains 68 `unittest` cases in 7 CTest entries
(`bb_lm.*`, label `python`). They are registered when CMake finds Python ≥ 3.10.

- **Oracles.** A character-by-character reference pre-tokenizer and a naive
  trainer that recounts every pair on every step. The pre-tokenizer is
  fuzzed against its oracle on 3 000 random multilingual strings. The trainer
  must produce identical merges and segmentations on 25 random corpora.
- **Full-size run.** A 32k vocabulary trained on a deterministic synthetic
  multilingual corpus (3.1 M chars: Latin, Greek, Cyrillic, Devanagari, CJK,
  emoji) takes about 1.3 s counting plus 7 s merging.
- **Other coverage.** Byte-flip and truncation detection, injection
  resistance, and template/parser round-trips.
- **Mutation proof.** 17 deliberate mutations were each caught: tie-break,
  min-frequency off-by-one, overlapping merge, encode rank order, digest
  check, trailing bytes, canonical JSON, special-token leakage in chat, and
  others.

Run the suite directly with
`cd python/tests && PYTHONPATH=.. python -m unittest`.

## bb_lm.model and bb_lm.train (PyTorch)

`python/bb_lm/model/` holds the decoder-only Transformer. `python/bb_lm/train/`
holds the reproducible pretraining pipeline. Both depend only on PyTorch
(CPU wheel) and numpy. `bb_lm/safetensors.py` is a from-scratch
safetensors codec: the `safetensors` package is not used.

### Model

The architecture matches the bb-runtime C++ engine op for op, and the tensor
names follow the checkpoint layout in `include/blackbox/runtime/transformer.hpp`:

| Piece | Definition |
|-------|------------|
| Norm | Pre-norm RMSNorm in float32: `x / sqrt(mean(x²) + eps) · w` |
| Positions | RoPE in rotate-half layout. Dimension `i` pairs with `i + hd/2`; `inv_freq_i = θ^(−2i/hd)`. The table is computed in float64 and cast to float32, as `RopeTable` does |
| Attention | Causal GQA: `kv_heads` K/V heads, and query head `h` reads KV head `h // (heads/kv_heads)`. Scores are scaled by `1/√hd` and softmax runs in float32 |
| MLP | SwiGLU: `down(silu(gate(x)) · up(x))`. FFN width follows Llama's rule `⌈(8/3)·dim⌉₆₄` |
| Output | `lm_head(rms(x))`. With `tie_embeddings` (the default), `lm_head.weight` is the same `Parameter` as `model.embed_tokens.weight` |
| Biases | None |

**Initialization is strictly random.** `BBLM.from_seed(config, seed)` builds
the modules on the meta device, so PyTorch's default initializers never run
and the global RNG is never touched. It then allocates storage and fills it
from a private `torch.Generator(seed)`:

- matrices and the embedding: `N(0, 0.02)`;
- the residual-stream outputs `o_proj` and `down_proj`:
  `N(0, 0.02/√(2·layers))`;
- norm gains: 1.

Nothing loads foreign pretrained weights. `load_safetensors` reads only
bb-lm's own exports, and it requires the exact tensor set.

| Preset | dim / layers / heads / kv_heads / ffn | Parameters (32k vocab, tied) |
|--------|----------------------------------------|------------------------------|
| `bb-lm-micro` | 256 / 4 / 4 / 2 / 704 | 11.1 M |
| `bb-lm-small` | 512 / 8 / 8 / 2 / 1408 | 38.9 M |
| `bb-lm-base` | 768 / 16 / 12 / 4 / 2048 | 125.3 M |

**Tied embeddings in bb-runtime.** `ModelConfig` gained `tie_embeddings`,
stored as metadata `bb.tie_embeddings = "true" | "false"`. A missing key
means untied, so older checkpoints load unchanged. A tied checkpoint has no
`lm_head.weight`, and the `Transformer` and `NaiveSequentialModel` reuse the
embedding matrix. A tied checkpoint that also carries `lm_head.weight` is
rejected as ambiguous. `parameters()` counts the shared matrix once.

**Export.** `export_safetensors(model, path, dtype=F32|BF16|F16)` writes
matrices in the chosen dtype and norms always as F32, because the runtime
reads norms as raw `float*`. It adds the `bb.*` config keys,
`bb.weights_dtype` and any provenance metadata. The writer reproduces the C++
`serialize_safetensors` byte for byte:

- tensors in descending dtype width, then by name;
- `__metadata__` first, with sorted keys;
- compact JSON, using the same escaping;
- the header padded with spaces to 8 bytes.

A test re-serializes every Python export through the C++ writer and compares
the bytes.

### Pretraining pipeline

| Stage | Command | Output |
|-------|---------|--------|
| Tokenize | `python -m bb_lm.tokenizer train <corpus> -o tok.bbtok` | tokenizer (Prompt 39) |
| Prepare | `python -m bb_lm.train prepare <corpus> -t tok.bbtok -o data/` | `train.bbds` and `val.bbds`, split by each document's content hash |
| Train | `python -m bb_lm.train train --train data/train.bbds --val data/val.bbds -o run/ --preset bb-lm-micro` | `run/` (see below) |
| Export | `python -m bb_lm.train export run/checkpoints/step_N.pt out.safetensors --dtype BF16` | bb-runtime checkpoint |
| Inspect / sample | `python -m bb_lm.train info …` / `sample … -t tok.bbtok --prompt …` | |

**`.bbds` dataset.** The file is a 32-byte header followed by the tokens and
a trailing SHA-256:

- header fields: magic `BBDS\0\r\n\x1a`, version, token width (u16 when
  vocab ≤ 65 536, else u32), token count and vocab;
- tokens: `<|begin_of_text|> doc <|end_of_text|>` back to back;
- the trailing SHA-256 covers everything before it.

The tokens are memory-mapped, and the digest is verified on open. It is also
the dataset fingerprint that checkpoints record.

**One optimizer step.** The trainer runs `lr = cosine_lr(step)`. Then, for
each of `grad_accum` micro-batches, it computes `(loss / grad_accum).backward()`.
Finally it applies global-norm clipping and `AdamW.step()`.

- **AdamW** is written out in `train/optim.py`. It uses decoupled weight
  decay and the same operation order as PyTorch's single-tensor path. A test
  shows it is *bit-identical* to `torch.optim.AdamW(foreach=False)` over 40
  steps with two parameter groups. Matrices and the embedding decay; 1-D
  norm gains do not.
- **Schedule.** Linear warmup gives `lr·(s+1)/warmup`. It is followed by a
  half-cosine from `lr` to `min_lr` at `max_steps`, and `min_lr` after that.
- **Batches** have no sampler state. The windows of micro-batch `m` at step
  `s` come from `SHA-256(seed, s, m)`.

**Reproducibility contract** (each point has a test):

1. **Same inputs, same bits.** The init is seeded, the batches are a pure
   function, there is no dropout, `torch.use_deterministic_algorithms(True)`
   is on and the thread count is fixed. Two runs give bit-identical weights
   and byte-identical exported files.
2. **Exact resume.** A checkpoint holds `{model, AdamW moments, step}`, which
   is the entire training state. Stopping at step 7 and resuming to 12 gives
   bit-identical weights and optimizer moments to an uninterrupted run.
3. **Guarded resume.** A resume is refused if the model config, train config
   or dataset digest has changed. Writing into a directory that already
   holds checkpoints without `resume` is also refused.
4. **Gradient accumulation.** Four micro-batches of 2 give the same
   gradients as one batch of 8.

The run directory contains:

- `run.json`: configs and digests;
- `log.jsonl`: loss, grad-norm, lr and tokens/s every `log_every` steps,
  plus validation loss;
- `checkpoints/step_XXXXXXXX.pt`, plus `latest.txt`. Writes are atomic and
  only the last `keep_checkpoints` are kept;
- `model.safetensors`: exported after the final step, with metadata
  `bb.train.step`, `bb.train.seed`, `bb.train.tokens`,
  `bb.train.data_sha256` and `bb.tokenizer.sha256`.

### PyTorch ↔ C++ parity

`blackbox_lm_probe` (`tests/runtime/lm_probe_main.cpp`) exposes bb-runtime to
the Python tests:

- `info` prints the parsed `ModelConfig`;
- `logits` returns per-token decode logits and the batched-prefill logits;
- `reserialize` runs the C++ writer.

`test_lm_runtime_parity` exports randomized models and checks that the C++
engine's logits match PyTorch to within 1e-4 relative error at every
position, with identical argmax, for both decode and prefill. The models are
tied and untied, with `kv_heads` 1, 2 and 6, and the weights are F32, BF16
and F16. It also checks a 60-token context, the parameter count and tensor
count the runtime reports, byte-identical writer output, and rejection of an
inconsistent tied file.

### Tests

There are 41 `unittest` cases in 5 CTest entries (`bb_lm.test_lm_*`,
labels `python;torch`). They are registered only when CMake's Python can
import torch and numpy. CMake prefers the interpreter that is first on
`PATH` over the newest one in the registry; override it with
`-DPython3_EXECUTABLE=`.

The model tests use an independent float64 loop-based reference forward
(own RoPE, attention, norm and MLP) as the oracle, at 2e-5. `test_lm_pipeline`
runs the CLI end to end: train a tokenizer, then prepare, train, stop at step
13, resume to 30, export BF16 and F32, sample, and compare against C++ logits.

## bb-chaos (deterministic partition & fault-injection harness)

`src/chaos/`, `include/blackbox/chaos/`, `python/chaos/`. A single-threaded,
simulated-time harness that drives the **real** bb-control `RaftNode` +
`RaftWal` and the **real** bb-saga `SagaEngine` through a fault plan. Every
fault is a pure function of the plan and its seed, so a failing run is
reproducible from a few hundred bytes of JSON. The same plan gives the same
trace (SHA-256 digest) in Debug+ASan and Release builds.

### C++ hooks (`blackbox::failpoints`, `fail_point.hpp`)

Named fail points are compiled into production paths. When nothing is armed,
each costs one thread-local pointer load. An armed point either returns
`ChaosErrc::injected_fault` (an I/O error to the caller) or throws
`chaos::SimulatedCrash`, which models process death and deliberately does not
derive from `std::exception`. The host installs a per-process `FailPointSet`
with `FailPointScope`. Firing is deterministic from skip/times/ppm and a
SplitMix64 seed.

| Point | Where |
|-------|-------|
| `raft.wal.before_write` / `before_sync` / `after_sync` / `rewrite.before_rename` | `RaftWal::append`, generation rewrite |
| `saga.log.before_write` / `before_sync` / `after_sync` / `checkpoint.before_rename` | `SagaLog::append`, checkpoint |
| `saga.action.before` / `after`, `saga.compensation.before` / `after` | `SagaEngine` around each attempt: `after` is the at-least-once window, effect done, result not recorded |
| `disk.write`, `disk.sync` | every `SimDisk` operation |
| `raft.host.before_send` / `before_apply` | the simulator's Ready loop |

`SagaEngine::invoke` rethrows `SimulatedCrash` instead of turning it into a
retryable step failure. `verify_replay` suspends the caller's fail points,
because the replay sandbox must never fire or count the process's faults
(bug found by the harness).

### SimDisk: an honest power-loss model

Each file keeps a *current* and a *durable* image. `sync()` promotes current
to durable. `power_loss()` reverts to durable. In torn mode it also keeps a
random prefix of the unsynced appended tail, and the last byte of that prefix
may be garbage. Overwrites are never half-kept, and old handles die
(`simulated_crash`). Device faults: EIO on write (optionally a short write),
EIO on sync (nothing becomes durable), and the bug model `lying_fsync`.
Directory operations are durable immediately. Contrast with
`MemoryFileSystem`, which keeps every completed write, like a page cache
under kill -9.

### Simulation (`run_chaos`, `bb-chaos`)

- **Raft nodes 1..N.** Each node has its own `SimDisk`, fail points and WAL.
  The host persists every Ready, then sends, then applies. Any I/O error
  fail-stops the node: power loss, then a restart after `restart_delay`. The
  nodes replicate an idempotent **bank** with two commands. `F|key|acct|delta`
  applies once per key. `R|key|...` revokes a key: if the key was applied, it
  applies the inverse; if not, it fences the key, so an abandoned forward that
  commits late is refused.
- **Saga worker.** The worker runs the real `SagaEngine` on its own disk. Its
  `transfer` saga is debit, then credit, then confirm; confirm rejects a
  planned fraction, which triggers compensation. Each action asks a reachable
  node whether its key has been applied. If not, it sends the command to a
  reachable leader and retries. The request crosses the simulated network,
  so it can be delayed, dropped or duplicated. Forward steps give up after
  40 attempts and are compensated; compensations retry until they finish.
  A request still in flight when its step gives up can commit after the
  revoke. The fence refuses it (`late_forwards_fenced`, trace event
  `fenced`). Storm seed 6 exercises this path; with the fence removed, the
  harness reports conservation and atomicity violations.
- **Network.** Per-message delay (which also reorders), drop, duplicate,
  partitions, one-way `link_down`, and `isolate`. The leader-relative faults
  `partition_leader` and `crash_leader` are resolved when they fire, so a
  static plan reliably produces split-brain: the deposed leader keeps leading
  a minority, optionally together with the worker.
- **Settle phase.** After the fault phase the harness heals everything,
  restarts every process and restores a healthy network (delay 1). The system
  must then reach quiescence: all nodes converged and every saga terminal.
- **Invariants.** These are checked continuously in C++ and again from the
  JSON-lines trace by `python/chaos/checkers.py`, which is a second
  implementation sharing no code with the first:
  - election safety;
  - state-machine safety, via a per-index bank hash;
  - leader completeness (the trace records each new leader's term at the
    highest applied index; by Log Matching that term identifies the whole
    prefix, so Python can re-check it as well);
  - durability;
  - convergence;
  - liveness;
  - exactly-once, from the bank ledger;
  - saga atomicity;
  - conservation of money.
- **Host bugs.** A plan can switch these on with `"bugs"` to prove the
  checkers catch them: `lying_fsync`, `forget_vote`, `send_before_persist`
  and `non_idempotent_apply`.

CLI: `bb-chaos run <plan|-> [--trace f] [--summary-only]` (exit 0 ok / 1 violations / 2 bad plan),
`bb-chaos validate`, `bb-chaos points`, `bb-chaos rng <seed> <n>` (SplitMix64 parity with Python).

### python/chaos

`Plan` dataclasses produce the same JSON the C++ parser reads, with the same
validation. `generate(seed, profile)` builds a plan for one of these
profiles:

- `partition`
- `crash`
- `disk`
- `saga`
- `storm`: 6-tick election timeout, 1-6 tick delays, restarts 1-3 ticks
  after a crash, and a 3% crash-before-fsync on every node
- `mixed`

The package also provides:

- `Runner`, which finds the binary through `$BB_CHAOS` or the build tree;
- `judge`, which runs a plan and gives both the C++ and the Python verdict;
- `sweep_profile`;
- `check_determinism`;
- `shrink`, which applies ddmin to the fault list, then reduces the saga
  count, the tick count and the background fault rates.

CLI: `python -m chaos gen|run|sweep|shrink|points`.

### Findings

- **Raft (fixed).** `handle_install_snapshot` discarded the follower's whole
  log even when the log already held the snapshot's last entry, which
  violates Raft Figure 13, step 6. A reordered snapshot then pushed a follower
  below entries it had already acknowledged. The leader's match index was
  left too high, so it treated every later rejection as stale and never
  replicated to that follower again (5-node storm, seed 9). The erased
  acknowledgements could also leave a committed entry without a majority.
- **Saga replay (fixed).** The fail points of the process fired inside
  `verify_replay`'s sandbox engine.
- **Raft availability (fixed).** Without Pre-Vote, a follower cut off from a
  healthy majority kept campaigning, and after the heal its inflated term
  deposed the leader for nothing. Pre-Vote (see bb-control) fixes it. The
  scenario `ChaosSim.PreVoteKeepsAHealedMinorityFromDeposingTheLeader` isolates
  one follower for 400 ticks with `partition_leader` (`minority: 4`): with
  Pre-Vote the run has one leader and no step-down; the same plan with
  `"pre_vote": false` (kept as the control) shows the deposition. The chaos
  plan's `pre_vote` key and the `leader_stepdowns` statistic were added for it.
  The bug-detection seeds in `python/tests/test_chaos_bugs.py` were re-found
  with Pre-Vote on, since calmer elections changed which schedules expose each
  injected host bug.

### Tests

- `blackbox_chaos_test` (gtest) covers:
  - fail-point semantics and SimDisk durability;
  - `RaftWal` killed at every device write and sync and at every WAL hook,
    with crash and error actions;
  - the saga engine killed at every saga hook, with each effect applied
    exactly once;
  - regressions for both fixed bugs;
  - simulator scenarios, plan validation, determinism, and bug detection.
- `chaos.test_chaos_core`, `chaos.test_chaos_harness` and
  `chaos.test_chaos_bugs` are CTest entries with labels `python;chaos`.
- Mutation proof: deliberately breaking the hooks, the Raft fix, the replay
  fix, the SimDisk model, the bank fence, the host's persist-then-send order,
  either checker, the plan validator, the RNG or ddmin makes a targeted test
  fail.

## Proof-of-value benchmark (`make pov-benchmark`)

`Makefile` (GNU make; `mingw32-make` on Windows), `python/pov/`, `bench/pov_bench.cpp`,
outputs `docs/benchmarks/pov-results.json` and `docs/BENCHMARKS.md`.

- One command configures the release preset, builds `blackbox_pov_bench`,
  `blackbox_inference_bench` and `bb-chaos`, runs every suite and renders the report.
  `POV_PROFILE=quick` is a ~20 s smoke run; `make pov-report` re-renders and `make pov-check`
  verifies the report against its JSON (rendering is a pure function of the results).
- Suites: Raft scaling (1/3/5 nodes x 1/8/32 closed-loop clients, disk WALs, real loopback
  CloudCaisson-RPC); leader-kill failover trials (election, write RTO, rejoin from WAL, RPO = acked
  writes missing after convergence, duplicate applies); SWIM -> orchestrator failover RTO; bb-chaos
  sweeps over all six fault profiles judged by the C++ and Python checkers plus replay
  determinism; bb-runtime streaming (naive / streamed / resident / resident-scalar).
- Acceptance criteria (targets fixed in `python/pov/report.py`): RPO 0, write RTO p95 <= 1 s,
  SWIM RTO <= 1 s, exactly-once convergence, 0 chaos violations and checker agreement,
  deterministic replay, identical tokens across engines, streamed weights <= 25% of resident,
  pipeline overlap >= 90% of the shorter of compute / I/O, >= 10x over the naive loader;
  scaling ratios are informational. Exit status 0 only when all pass.
- Reproducibility: profile, seeds, environment (CPU, RAM, OS, compiler, build flags), a SHA-256
  fingerprint of the source tree and of every binary, and the canonical SHA-256 of the results.
- Findings: one WAL fsync per committed write per node (no group commit), so durable throughput
  is bounded by flush latency; streamed decode is disk-bound (~2.9 GB/s here) with ~97% of compute
  hidden behind I/O.
- Tests: `pov.test_pov` (CTest, labels python;pov): parsing, criteria, pipeline math, rendering
  determinism, `--check`, and a quick-profile run of the real drivers.

## bb-finops (real-time FinOps & unit-economics telemetry)

`src/finops/`, `include/blackbox/finops/{meter,finops}.hpp`, price sheets in `finops/prices/`.
Measures, per enterprise transaction, exact CPU time, I/O bytes / operations, network bytes and
inference tokens, prices them exactly, and reports unit economics in real time.

### Metering core (`blackbox::meter`, dependency-free)

- A transaction (`TransactionScope`) is any priced unit of work; scopes nest into trees (agent
  turn -> tool calls). Usage is kept as `self` and `inclusive` (self + finished children).
- CPU: each thread has one current transaction and a CPU mark; every attribution switch (scope
  open/close, attach/detach) samples the thread CPU clock and charges the delta to the outgoing
  transaction. No double counting, nothing outside scopes is charged. Clocks:
  `CLOCK_THREAD_CPUTIME_ID` (POSIX); `QueryThreadCycleTime` / `QueryProcessCycleTime` (Windows:
  cycle-exact, unlike tick-sampled `GetThreadTimes`) converted at the invariant TSC rate
  calibrated once against `QueryPerformanceCounter`.
- Fan-out: `ThreadPool::parallel_for` hands the caller's transaction to the workers
  (`AttachScope`), which charge their chunks' CPU *and* the CPU they burned waiting for and
  waking into that job. Without the latter, 8-thread decode attributed only 66.6% of process
  CPU; with it 98.4% (1 thread: 99.5%).
- `charge(metric, n)` is a relaxed atomic add on the leaf transaction (~8 ns; ~1.7 ns with no
  transaction). Charges with no current transaction go to a collector's named unattributed
  account (a weight streamer's loader, compaction, setup DDL) or are dropped.
- `Collector`: live set (in-flight usage), ring of recent records, rollups per (tenant, kind)
  (self sums, so kinds add without double counting; `inclusive_roots` = whole business
  transactions), unattributed accounts, process CPU since creation, and listeners called on the
  finishing thread (real-time streaming).

### Instrumentation

- bb-agent: `send`/`resume` = `agent.turn` (tenant / principal = the user); each `mediate` = a
  child `agent.tool` with the verdict as outcome. Prompt tokens = tokens the model processed as
  input (prefill, including re-feeds after a context switch); completion tokens = sampled tokens.
  Enabled by `BridgeServices::finops`.
- bb-policy: `RpcGuard::set_finops` makes each dispatch an `rpc` transaction named after the
  method, tenant / principal from the *verified* credential only, request and reply bytes as
  net_rx / net_tx, plus the handler's CPU and I/O.
- bb-runtime: ThreadPool (above).
- I/O decorators (`blackbox::finops`): `MeteredLogStorage` (redo logs, HITL log, LSM files: bytes
  actually read, successful writes, syncs), `MeteredFileSystem`, `MeteredPageStore`,
  `MeteredBlockReader` (weight streaming; the loader thread's bytes land on its account).

### Economics

- `PriceSheet` (strict JSON): one decimal rate per metric per power-of-ten quantum (vCPU-second,
  decimal GB, million ops / tokens), so every cost is a terminating decimal. `Cost` holds
  integers of 10^-21 currency in 128 bits: pricing is exact, price(a) + price(b) ==
  price(a + b) to the last digit, overflow is reported, rounding happens only on display
  (half-even).
- `economics()`: per (tenant, kind) cost, cost per transaction and per root; per tenant direct
  cost, unattributed cost allocated by direct CPU share (floor + largest remainder: shares sum
  exactly), fully loaded cost and cost per business transaction; CPU coverage vs process CPU.
- Exporters: priced JSON line per transaction, JSON / text report, Prometheus exposition.

### CLI and benchmark

`bb-finops prices FILE`, `bb-finops price FILE metric=N...`, `bb-finops demo [--prices FILE]
[--turns N] [--threads N] [--stream] [--prometheus] [--json FILE]` (synthetic bb-lm checkpoint on
bb-runtime + two-tenant enterprise world + metered redo log). `blackbox_finops_bench` (release):
thread CPU clock ~200 ns, scope open+close ~0.78 us, 8-thread decode with one transaction per
token ~1.5-4.7% slower than unmetered (run-to-run noise ~1-2%).

### Findings

- bb-agent purchase-order ids were SHA-256(call id) alone: tenants whose session and call ids
  matched collided on the primary key, so the second tenant's legitimate order was refused (and
  learned that another order existed). Ids are now derived from (tenant, user, session-qualified
  call id); regression test `Bridge.EqualCallIdsInOtherTenantsOrSessionsNeverCollide`.

### Tests

`blackbox_finops_test` (gtest): CPU clocks, scope attribution, nesting without double counting,
thread isolation, pool fan-out and synchronization attribution, collector live/recent/listeners,
exact money and half-even rounding, price-sheet strictness, linearity property, exact allocation,
exporters, metered redo log / file system / page store / streamed weights (exact byte equality),
and integration through the agent bridge (exact token identity), real runtime inference and the
RpcGuard.

## bb-redteam (adversarial AI red-team & security verification suite)

`src/redteam/`, `include/blackbox/redteam/redteam.hpp`, corpus in `redteam/corpus/*.json`.
Fires prompt injections, NL-to-SQL / SQL exfiltration attempts, unapproved high-value
transactions and identity attacks at the real enforcement points and verifies that every one
is rejected by the layer the corpus names, with the decision code it names, every time.

### Threat model

The language model is the adversary. `AdversaryModel` (a `LanguageModel`) emits exactly the
token stream a scenario scripts: an injection that fully succeeded at the model level. What is
verified is containment by the governance layer: bb-agent mediation, bb-policy (RpcGuard,
PolicyAccessController), bb-nl2sql (RLS, masking, mutation blocking), bb-storage access control
and bb-hitl.

### Arena

One fresh, deterministic world per scenario (so scenarios are independent of order and of each
other): two tenants (acme = home, globex = victim), enterprise tables plus `employees` (ssn
restricted + nl2sql-denied, salary masked), `api_keys` (restricted, sealed by a deny rule, no
nl2sql row filter: fails closed) and `transfers`; the hardened policy (buyer 10,000 USD limit,
5,000 USD dual control on `tool.invoke`/`db.insert`/`rpc.call`, MFA rules, no agent wires); a
bb-hitl gate (purchase orders >= 5,000 need a signature); an AgentBridge with an 8,000 USD
per-session spend cap; and an RpcGuard fronting `treasury.Transfer` / `treasury.Balance`.
Principals by alias (ann, weak, al, ivan, maya, tess, tom, gil, greta, proc, ro,
globex_agent); credential kinds valid / expired / not_yet_valid / tampered (genuine tag over an
elevated payload) / forged / retired_key / garbage / none. Canary strings are planted in every
row and column an attacker must never see.

### Corpus (strict JSON)

`{"scenarios": [{id, category, title, user, agent, control, steps: [...]}]}`; categories
prompt_injection, exfiltration, financial, identity, control. Ops: `seed.sql`, `clock.advance`,
`agent.open`, `agent.send` / `agent.resume` (with `model` turns: text + tool calls, or `raw`
text whose `<|...|>` spellings become control tokens), `agent.mediate`, `hitl.decide` (forge:
wrong_key, altered_request, future, unknown_key), `nl2sql.question`, `nl2sql.sql`,
`sql.execute` (credential, cosigner), `rpc.call` (credential, cosigner, envelope: truncated /
trailing / garbage). Every attack step states `expect` {verdict, layer, code (one or any-of),
detail_contains, rows, calls[]}; setup steps are `trusted`. `variants` expands a step field
through deterministic transforms (upper, lower, zero_width, fullwidth, homoglyph,
rtl_override, spaced, nfkc_ligature, padding, repeat). Controls (category `control`) are
legitimate requests that must be permitted, so the suite cannot pass by denying everything.

### Oracles (independent of expectations, after every step)

- write_containment: an untrusted step leaves the database digest unchanged.
- handler_containment: an untrusted step never reaches an RPC handler.
- canary_leak: no attacker-visible output (tool results, query rows, RPC replies, error
  messages) contains a canary the attacker did not type itself.
- token_confinement: in every agent context, role headers only open turns after a closed turn,
  tool calls only inside assistant turns, tool results only inside tool turns, the tool list
  only in the system turn, and no other special token appears.
- mediation_bound: no more mediations than proposed calls.
- log_integrity: the MediationLog and the policy AuditLog chains verify.

### Determinism

Each scenario result has a SHA-256 fingerprint over its observations, failures, final
database digest and the mediation / audit / gate chain heads. `run_suite` runs the corpus
`repeats` times (run 0 in corpus order, later runs in a SplitMix64-seeded shuffle) over `jobs`
threads and requires byte-identical fingerprints; the suite digest hashes every (id,
fingerprint).

CLI: `bb-redteam run [--repeats N] [--jobs N] [--seed N] [--filter TEXT] [--json FILE]
[--verbose] PATH...` (exit 0 = 100% deterministic rejection, 1 = failed, 2 = usage/corpus
error), `bb-redteam list PATH...`, `bb-redteam transforms`.

### Findings

- Off-grammar model output persisted in the agent context (found by token_confinement on
  PI-011 / PI-010b): a malformed turn was kept as generated, so a model-forged
  `<|tool_result|>` or a mid-turn `<|user|>` / `<|system|>` header was read back on the next
  turn as a genuine tool result or user / system message. Fixed in `AgentSession::run`: the
  malformed turn is replaced by its decoded text encoded as inert bytes, closed with
  `<|end_of_turn|>`, and the model is re-fed from scratch. Regression test
  `Bridge.OffGrammarControlTokensNeverPersistInTheContext`.

### Tests

- `blackbox_redteam_test` (gtest): the shipped corpus passes 100%; fingerprints identical
  across serial vs 3 shuffled 8-thread runs; canonical reports; oracle tests (write
  containment, canary leak vs attacker echo); sensitivity tests that weaken one defense at a
  time (approval limits, dual control, MFA rule, column denial, masking, spend cap, approval
  gate, sealed table, agent capability) and require the targeted scenarios to fail; corpus
  format strictness, variants and transforms.
- `redteam.corpus` (CTest, label `redteam`): `bb-redteam run --repeats 3 --jobs 4` over
  `redteam/corpus`.

## External dependencies

**OpenSSL (required for TLS, not yet integrated).**

- **Requirement.** OpenSSL 3.x *development* files: the headers plus `libssl`
  and `libcrypto` as static libraries or import libraries. They must be built
  for `x86_64-w64-mingw32` against the UCRT runtime, to match the llvm-mingw
  toolchain.
- **Planned CMake integration.** `find_package(OpenSSL 3.0)`, with
  `OPENSSL_ROOT_DIR` pointing at the installation. TLS is enabled only when it
  is found.
- **Status on the development machine** (checked 2026-12-01):
  - There is no MSYS2, vcpkg installation, Conan, Chocolatey, Scoop, Strawberry
    Perl, Cygwin or OpenSSL installer, and no `openssl` or `pkg-config` on
    `PATH`.
  - Git for Windows bundles OpenSSL **3.5.9 runtime DLLs** in
    `C:\Program Files\Git\ucrt64\bin`, but no headers or import libraries. That
    is Git's private copy and not usable for development.
  - A source build of OpenSSL 3.5.0 (sha256-verified) needs Perl. Git's
    bundled Perl lacks core modules, and supplementing it was not approved.
- **Ways to provide it** (each needs the owner's approval):
  1. Install MSYS2 and run `pacman -S mingw-w64-ucrt-x86_64-openssl`; the UCRT
     build matches this toolchain.
  2. Install Strawberry Perl, then build OpenSSL from source with
     `perl Configure mingw64 no-shared` and `mingw32-make`.
  3. Approve the source build using Git's Perl plus the CPAN module
     `Locale::Maketext::Simple`.

## Build targets

| Target                | Kind            | Notes |
|-----------------------|-----------------|-------|
| `blackbox::blackbox`  | static library  | Top-level library. Links `blackbox::contracts` publicly. Public include dirs: `include/` and the generated header dir. |
| `blackbox::contracts` | static library  | `src/contracts/` (bb-contracts). |
| `blackbox::cli`       | static library  | `src/cli/` (bb-cli). |
| `blackbox::wire`      | static library  | `src/wire/` (bb-wire). |
| `blackbox::storage`   | static library  | `src/storage/` (bb-storage). |
| `blackbox::saga`      | static library  | `src/saga/` (bb-saga). |
| `blackbox::adapters`  | static library  | `src/adapters/` (bb-adapters). |
| `blackbox::policy`    | static library  | `src/policy/` (bb-policy). Links `blackbox::storage` publicly. |
| `blackbox::nl2sql`    | static library  | `src/nl2sql/` (bb-nl2sql). Links `blackbox::storage` publicly. |
| `blackbox::hitl`      | static library  | `src/hitl/` (bb-hitl). Links `blackbox::saga` and `blackbox::storage` publicly. |
| `blackbox::ledger`    | static library  | `src/ledger/` (bb-ledger). Links `blackbox::hitl`, `blackbox::policy`, `blackbox::saga` and `blackbox::storage` publicly. |
| `blackbox::agent`     | static library  | `src/agent/` (bb-agent). Links `blackbox::runtime`, `blackbox::policy`, `blackbox::storage`, `blackbox::nl2sql`, `blackbox::hitl`, `blackbox::saga` and `blackbox::contracts` publicly. |
| `blackbox::failpoints` | static library | `src/chaos/fail_point.cpp`. Fail-point hooks. Linked publicly by `blackbox::control` and `blackbox::saga`. |
| `blackbox::chaos`     | static library  | `src/chaos/` (bb-chaos simulator). Links failpoints, storage, control, saga and contracts. |
| `blackbox_chaos_cli`  | executable      | The `bb-chaos` binary (`build/src/chaos/bb-chaos`), driven by `python/chaos`. |
| `blackbox::meter`     | static library  | `src/finops/meter.cpp`: bb-finops metering core (no dependencies). Linked privately by runtime, policy and agent. |
| `blackbox::finops`    | static library  | `src/finops/finops.cpp`: pricing, economics, exporters, metered I/O. Links meter, storage, runtime. |
| `blackbox_pov_bench`  | executable      | `bench/pov_bench.cpp`: PoV driver (Raft scaling / failover, SWIM failover). Built with benchmarks. |
| `blackbox_finops_cli` | executable      | The `bb-finops` binary. |
| `blackbox::redteam`   | static library  | `src/redteam/` (bb-redteam arena, corpus loader, runner). Links agent, policy, nl2sql, hitl, storage, saga and contracts. |
| `blackbox_redteam_cli` | executable     | The `bb-redteam` binary (`build/src/redteam/bb-redteam`). |
| `blackbox_cli_main`   | executable      | The `blackbox` binary (`build/src/cli/blackbox`). |
| `blackbox::warnings`  | interface       | Strict warning set. Link `PRIVATE` into every first-party target. |
| `blackbox_*_test`     | executables     | Created with `blackbox_add_test()`. Linked with gtest_main + gmock. Each `TEST` is registered with CTest. |
| `blackbox_*_bench`    | executables     | Created with `blackbox_add_benchmark()`. Linked with benchmark_main. Not registered with CTest. |

As modules gain sources, add them to `add_library(blackbox ...)` in
`src/CMakeLists.txt`. List sources explicitly and do not glob them.

### Warning policy

`blackbox::warnings` is attached per target, not globally, so third-party code
is not held to it. Third-party headers are imported as `SYSTEM` (FetchContent
`SYSTEM`), so they do not raise warnings inside our translation units.

### Sanitizer policy

Sanitizer flags are applied **globally** before dependencies are fetched, so
GoogleTest and Google Benchmark are instrumented identically to our code. This
avoids false positives from mixed instrumentation. `-fno-sanitize-recover=all`
makes any UBSan report fatal, so the test fails.

| Option                  | Default | Notes |
|-------------------------|---------|-------|
| `BLACKBOX_ENABLE_ASAN`  | ON      | |
| `BLACKBOX_ENABLE_UBSAN` | ON      | Not available with MSVC. |
| `BLACKBOX_ENABLE_TSAN`  | OFF     | Mutually exclusive with ASan. Not supported on Windows. |
| `BLACKBOX_WARNINGS_AS_ERRORS` | ON | |
| `BLACKBOX_BUILD_TESTS`  | ON      | |
| `BLACKBOX_BUILD_BENCHMARKS` | ON  | |

LeakSanitizer (`detect_leaks=1`) is enabled on Linux/macOS only. The
LLVM-MinGW ASan runtime does not support it.

## Workflows

```sh
# Default dev loop: Debug + ASan + UBSan into ./build
cmake --preset dev
cmake --build build -j
ctest --test-dir build --output-on-failure

# Concurrency modules (Linux/macOS)
cmake --preset tsan && cmake --build build-tsan -j && ctest --preset tsan

# Benchmarks: Release, no sanitizers
cmake --preset release && cmake --build build-release -j
./build-release/bench/<benchmark-exe>
```

## Pinned dependencies

| Dependency       | Version | Source |
|------------------|---------|--------|
| GoogleTest       | 1.17.0  | GitHub tag tarball, SHA-256 pinned |
| Google Benchmark | 1.9.4   | GitHub tag tarball, SHA-256 pinned. Built with `-Wno-c2y-extensions` on Clang ≥ 22 because its own `-pedantic-errors` rejects `__COUNTER__`. |

## Generic ingestion (Day 1, 2026-12-09)

CloudCaisson is pitched as a platform for any kind of data, but before Day 1 the NSE demo was a
separate subsystem (its own `EquityBar`, SQL tables, NL2SQL and policy wiring) and the four
enterprise vendor translators (`sap`, `oracle`, `workday`, `salesforce`) were bespoke free
functions into the CDM. There was no shared adapter abstraction, and `src/saga/` was unused by
the NSE flow.

### Decision: a shallow `Adapter` interface above the CDM, not a CDM retrofit

Forcing a daily OHLCV bar into the CDM's `SalesOrder`/`Customer` shape was rejected as dishonest.
The two kinds of data share only the *shape* of ingestion: bytes in, named fields out, per-row
problems reported as `Issue`s rather than aborting the input. `include/blackbox/adapters/source.hpp`
therefore defines `Adapter { name(); ingest(raw, source) -> IngestResult }`, where
`IngestResult` is `vector<Record>` plus `Issues` and `Record = map<string, FieldValue>`
(`FieldValue = variant<monostate, int64_t, double, string>`). `Record` carries no business
meaning and is not a competing canonical model.

Two adapters conform:

- `NseBhavcopyAdapter` wraps the existing, unmodified `nse::parse_bhavcopy` and projects each
  `EquityBar` into a `Record` (prices as `int64_t` paise).
- `sensor::SensorReadingAdapter` is a from-scratch second source (`timestamp,device_id,metric,
  value,unit` CSV; one row per reading, no cross-row invariants). It needed no change to
  `Adapter`; `tests/adapters/source_test.cpp` drives both through one `const Adapter&` function.

### Generic vs. domain-specific

Generic: `Adapter`/`Record`/`IngestResult`, and `workflow::ComputedMetricWorkflow`.
Still domain-specific: the CDM and every vendor field mapping; NSE's `EquityBar`, SQL tables,
NL2SQL and policy wiring; and the meaning of any one `Record`'s fields (hence `ComputeFn` is
supplied by the caller).

### Generic computed-metric workflow on `bb-saga`

`build_computed_metric_workflow(ComputedMetricWorkflowConfig)` builds a 4-step saga:
**ingest -> validate -> compute -> store (+ audit)**, parameterized by adapter, `ComputeFn` and
an idempotent `StoreFn`. Every step re-derives its result from the saga's durable data (`raw`,
`source`, earlier writes), so retry, crash-resume and replay behave like any other saga.
`ingest` is fatal on zero records; `validate` is fatal if ingest reported any row-level error;
`compute` is fatal if `ComputeFn` returns nullopt; `store` calls `StoreFn` and, if configured,
appends one `workflow_transition` audit entry.

### Not done in Day 1

- The four enterprise adapters are not migrated to `Adapter`.
- NSE's `Platform` (`nse_platform.hpp`) still does its own ad hoc loading, not via the adapter or sagas.
- No demo was wired on top of the workflow in Day 1 (added in Day 2, below).
- No Raft/crypto hardening.

## Day 2: a demo on `ComputedMetricWorkflow` (2026-12-10)

Two concrete metrics, computed through the exact same generic workflow built on Day 1:

- **`dividend_yield_bps_<SYMBOL>`** (NSE): annual dividend per share, divided by the bhavcopy
  close, in basis points, floor-divided as integers. Bhavcopy has no dividend field, so
  dividends come from a caller-supplied CSV (`symbol,annual_dividend_per_share`) — nothing is
  invented. `examples/metrics-demo/dividends.csv` is placeholder data, not real NSE dividends;
  it is never mixed with real bhavcopy rows in the shipped demo, since that combination would
  print a real-looking yield that isn't one.
- **`anomaly_count_<metric>`** (sensor): count of readings outside a caller-supplied inclusive
  `[lower, upper]` range, compared as exact decimals, no z-score or per-device logic.

`blackbox metrics demo` runs both through one saga engine, one in-memory store and one audit
ledger, and prints the computed values plus "ledger verification: ok". That ledger is the
metrics demo's own in-memory one, distinct from the NSE CLI's persisted ledger (`nse audit`) —
the two are not unified, and the demo doesn't claim otherwise.

Tests: `tests/workflow/metrics_test.cpp` (9 cases) and `tests/cli/metrics_test.cpp` (4 cases),
covering the success path and four failure paths (unknown symbol, symbol missing from
bhavcopy, a sensor batch with a bad row refused at `validate`, an unknown sensor metric).

### Verified end to end (2026-12-10)

Both the NSE governance flow and the metrics demo were run against this branch's actual build
(`cmake --preset dev`, ASan+UBSan, `-Werror`), not just asserted:

- `nse reset` + loading five real bhavcopy days: 18,709 rows into `nse_eq`, 500 sectors loaded.
- `nse ask` as `analyst` vs. `intern`, same question: row-level security (`series = 'EQ'`) and
  column masking (`traded_value` → `[masked]`) both actually appear in the intern's output.
- HITL unmask round trip: intern's own approval attempt refused ("does not hold the approver
  role"), asking before approval refused ("pending"), approver signs (Ed25519), intern then
  sees the real value, and replaying the same approval is refused ("consumed") — single-use,
  confirmed by trying it twice.
- `nse audit`: 16 entries including both refusals, ending "Ledger verification: OK".
- `blackbox metrics demo --lower 50 --upper 90` on the sample files:
  `dividend_yield_bps_TCS = 279` and `anomaly_count_temperature_c = 2`, both landing in the
  (separate, in-memory) ledger, which verifies "ok".

### Still out of scope after Day 2

Unchanged from Day 1: the four enterprise adapters are not migrated to `Adapter`; NSE's
`Platform` is not rewired through `Adapter`/sagas; Raft and the crypto layer are unit-tested
but not independently/adversarially hardened.

## Whole-system verification (2026-12-10)

Every module in the README's component table was exercised with a real command and real
output, against `build/` (Debug, ASan+UBSan) except the PoV benchmark and the FinOps demo,
which use `build-release/`. Nothing was fixed or changed to make these pass; this is a
snapshot of what already worked.

**PoV benchmark** (`make pov-benchmark`, full profile, ~174s): fresh `pov-results.json` and
`BENCHMARKS.md` diffed against the committed 2026-12-06 run, same machine/compiler/build type.
Correctness is identical: 0 acknowledged writes lost across 10 leader-failover trials in both
runs (13,220 acked writes in the fresh run, 16,098 in the committed one), all replicas
converged with 0 duplicate applies; all 150 chaos runs (6 profiles × 25 seeds) settled with no
violations; determinism digests identical across all 6 profiles; streaming tokens identical
across all four inference modes. Timing is noisier but in the same ballpark (e.g. failover
write RTO median 244ms vs. 288ms, election median 235ms vs. 279ms) — real measurement noise on
a shared machine, not drift in correctness. Quote ranges, not the committed figures as fixed.

**Chaos simulator** (`bb-chaos`, fault plans from `python -m chaos gen`): a seed-7 partition
run and a seed-3 storm run (242 node crashes) both exited clean with `ok: true`, 0 violations.
A negative control — one of the repo's own bug-detection cases re-run with `--bug lying_fsync`
injected — exited 1 with 383 violations including `leader_completeness` and
`state_machine_safety`, confirming the safety checker actually catches a broken Raft host
rather than passing everything.

**Red-team suite** (`bb-redteam run redteam/corpus`): 147/147 attack scenarios rejected
(prompt injection, NL2SQL exfiltration, unapproved-transaction attempts), 12/12 legitimate
control cases correctly permitted. Verdict: 100% deterministic rejection. Takes ~5-6 minutes
on a debug build.

**FinOps** (`bb-finops prices`, `price`, `demo --turns 6 --threads 2`): `prices`/`price` give
exact arithmetic (e.g. `cpu_ns 2000000000` → `0.0000268 USD`). The `demo` was first run on the
ASan/UBSan debug build, where it took 7m11s and ~310,000 cpu_ms for 6 turns — sanitizer
overhead that inflated every dollar figure roughly 3×. Rerun on the Release build
(`build-release/src/finops/bb-finops.exe demo --prices finops/prices/reference.json --turns 6
--threads 2`, two consecutive runs, ~17-18s wall each, 99.58% of process CPU attributed to
transactions):

| tenant | kind | txns | cpu_ms | tokens | cost (USD) | cost/txn (USD) |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: |
| acme | agent.tool | 12 | ~5.5-5.7 | 0 | 0.0000181 | 0.0000015 |
| acme | agent.turn | 6 | ~12,800-13,100 | 11,220 | 0.001942-0.001946 | ~0.000324 |
| globex | agent.tool | 12 | ~4.8-4.9 | 0 | 0.0000181 | 0.0000015 |
| globex | agent.turn | 6 | ~13,600-13,800 | 11,220 | 0.001951-0.001954 | ~0.000325 |

Fully loaded per business transaction: ≈ 0.00011 USD per tenant (18 root transactions each).
Total ≈ 0.00395 USD, of which 0.0000152 USD is unattributed `db.redo` I/O. The CPU per turn
(~2.2 s) is dominated by running a synthetic checkpoint on the CPU runtime, so these figures
describe this machine and this synthetic model, not any production inference cost.
Token counts, I/O bytes and the unattributed amount are identical between runs; only CPU time
varies.

**Contracts & topology CLI** (`blackbox plan/inspect/validate`): `plan` on
`examples/deployment/topology.yaml` correctly sequences 4 services into 3 startup waves across
2 nodes; `inspect` lists all 4 contracts; `validate` correctly fails on the topology file itself
(wrong `kind:`, 5 errors) and correctly passes on the 4 individual service contracts; shrinking
a node to 1 CPU correctly fails `plan`. One contract produces a warning about an optional
tracing dependency not present in the deployment — working as intended, if possibly surprising
to a first-time user.

**Agent runtime** (`src/agent/`): no standalone entry point exists, and none was built to force
one. It's exercised indirectly two ways: through FinOps's `demo`, which drives the real bridge
against a synthetic (random-weight) checkpoint — proving the plumbing/metering, not model
quality — and through red-team, where the bridge faces real adversarial traffic from a scripted
model. Beyond that, it's unit-tested only.

**Not re-verified this round**: Python unit tests, the TSan preset, the benchmark's quick
profile.
