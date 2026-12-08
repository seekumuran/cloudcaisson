# Design proposal: authenticated encryption for bb-wire (step 5)

Status: **proposal, awaiting approval** — no code has been written for this yet.

## Goals

1. Every CloudCaisson-RPC connection between nodes, and between clients and nodes, is
   confidential and integrity-protected, and both ends are authenticated.
2. Credential tokens (`bbp1.…`, `src/policy/credentials.cpp`) never cross the wire in clear.
3. A captured `RpcRequest` cannot be replayed: not on another connection, not later on the same
   connection, and not after its credential's validity window.
4. Honour the project rules: no wrappers (no OpenSSL/BoringSSL/libsodium), zero stubs, constant-
   time code for secrets, `-Werror` + sanitizers, test vectors from the specifications.

Non-goals: browser compatibility (TLS), X.509/PKI interop, post-quantum key exchange (noted
as a follow-up), protecting against a compromised node's own memory.

## Threat model

- **Network attacker** (on-path, active): reads, drops, injects, reorders and replays bytes;
  can open its own connections. Must learn nothing but sizes/timing and must not impersonate.
- **Stolen node/client static key**: lets the attacker impersonate *that* identity until the key
  is revoked; must not decrypt past sessions (forward secrecy).
- **Malicious but authenticated peer**: may try to replay a credential it saw (e.g. a client's
  token relayed through it) or a request it received.

## Option analysis

| Option | Pros | Cons |
|---|---|---|
| **Noise `XX` (recommended)** | Small, fully specified (noiseprotocol.org rev. 34), formally analysed; mutual auth; identity hiding for the initiator; forward secrecy; 1.5 RTT; reuses our SHA-512 and Curve25519 field arithmetic | Not TLS; static keys need our own identity binding (below) |
| Noise `IK` | 1 RTT, encrypts the first payload | Initiator must know the responder's static key in advance; weaker identity hiding; replay of the first message is possible |
| TLS 1.3 written from scratch | Standard | Enormous (record layer, extensions, X.509 parsing, ASN.1), high bug surface; wrapping a TLS library violates "no wrappers" |

**Proposal: `Noise_XX_25519_ChaChaPoly_SHA512`.** SHA-512 rather than BLAKE2 because it already
exists (`src/hitl/sha512.cpp`); the Noise spec allows it.

## Cryptographic building blocks (new library `bb-crypto`)

Move the existing primitives out of `bb-hitl` into a new `bb-crypto` static library
(`include/blackbox/crypto/`), keeping `blackbox::hitl::ed25519`/`Sha512` as aliases so no
caller changes:

| Primitive | Source | Spec / vectors |
|---|---|---|
| SHA-512 | existing `sha512.cpp` (moved) | FIPS 180-4, NIST CAVP |
| HMAC-SHA-512, HKDF (Noise's `HKDF`) | new, ~60 lines on SHA-512 | RFC 2104 / RFC 4231 vectors |
| Ed25519 | existing (moved) | RFC 8032 §7.1, **Wycheproof `ed25519_test.json`** (step 5 asks for it in `tests/hitl`) |
| X25519 | new: Montgomery ladder on the *existing* constant-time field arithmetic mod 2²⁵⁵−19 (factored out of `ed25519.cpp` into an internal `curve25519_field.hpp`) | RFC 7748 §5.2 + iterated vectors, Wycheproof `x25519_test.json` (incl. low-order points: an all-zero shared secret aborts the handshake) |
| ChaCha20, Poly1305, AEAD | new, RFC 8439 | RFC 8439 §2.x vectors, Wycheproof `chacha20_poly1305_test.json` |
| CSPRNG | new `random_bytes()`: `getrandom(2)` (Linux), `arc4random_buf` (macOS/BSD), `BCryptGenRandom` (Windows) — OS facilities, not libraries | failure is fatal (`std::system_error`); never falls back to `std::random_device` |

All secret-dependent code is branch- and index-free (same discipline as the current Ed25519
ladder); keys, chaining keys and nonces are wiped with the existing `secure_zero`.

## Identity: binding Noise static keys to nodes and clients

Noise authenticates *static X25519 keys*; we still have to decide which keys are acceptable.

**Proposal: an Ed25519 cluster authority signs short-lived "node certificates".**

```
NodeCert (canonical little-endian encoding, versioned):
  version      u8   = 1
  role         u8   (node | client | operator)
  subject      str  (node id or client principal, ≤ 64 bytes)
  static_key   [32] X25519 public key
  not_before   i64  Unix ms
  not_after    i64  Unix ms
  authority    [32] Ed25519 public key id of the signer
  signature    [64] Ed25519 over everything above, domain-separated with "bb-nodecert-v1\0"
```

- Each side sends its `NodeCert` as the (encrypted) payload of its XX message carrying `s`
  (message 2 for the responder, message 3 for the initiator), and the receiver checks: signature
  by a trusted authority key, validity window (with configurable skew), and
  `static_key == the s Noise just authenticated`.
- Rotation: several authority keys may be trusted at once; certificates are short-lived (default
  24 h) and re-issued by the control plane. Revocation = stop re-issuing + an optional deny-list
  of static keys gossiped like membership.
- **Alternative (simpler, smaller clusters):** a static allow-list of X25519 public keys per
  cluster in the node config. Supported by the same `PeerVerifier` interface; I would ship both,
  with the CA mode as the default.

## Handshake and transport

- **Placement.** Implemented as a `TransportUpgrade` (the existing hook in `connection.hpp`):
  `secure_upgrade(SecureConfig)` runs the XX handshake on the raw `TcpSocket` and hands
  `Connection` a `SecureTransport` that implements the `Transport` interface. Nothing above it
  changes; `upgrade_timeout` (default 10 s) bounds the handshake.
- **Handshake framing.** Each handshake message is `u16 big-endian length || message`
  (Noise max 65535). Prologue: `"CloudCaisson-RPC/1 Noise_XX_25519_ChaChaPoly_SHA512"` plus the
  bb-wire protocol version, so a downgrade or protocol confusion changes the handshake hash and
  fails authentication.
- **Records.** After `Split()`: each record is `u32 big-endian ciphertext length || AEAD
  ciphertext || 16-byte tag`, plaintext ≤ 64 KiB, nonce = 64-bit per-direction counter (Noise
  `n`), associated data = the length prefix. Any authentication failure, counter exhaustion, or
  oversize record closes the connection (`NetErrc::protocol_error`); there is no renegotiation.
- **Rekey.** Noise `Rekey()` on each direction every 2³² records or 1 GiB, whichever first (both
  ends compute the same schedule; no message needed).
- **Downgrade.** A node configured with `SecureConfig` never accepts plain bb-wire; there is no
  in-band negotiation to strip. Plain TCP remains available only when no `upgrade` is configured
  (tests, loopback tools), and `bb-cli` warns when connecting without it.
- **Peer identity to the RPC layer.** `SecureTransport` exposes the verified peer `NodeCert`
  (subject, role) and the Noise handshake hash `h` to the RPC layer; the guard uses the subject
  for token binding (below).

## Credential replay protection (`RpcRequest`)

Today `RpcRequest` carries `credential` (a bearer HMAC token with an expiry) and `approval`.
Inside an encrypted, counter-protected channel a network attacker can no longer read or replay
anything. Two risks remain, and they need different fixes:

1. **Replaying a captured request** (by a party that relays or logs traffic after decryption,
   e.g. a proxy node). Fix: per-request freshness.

   ```
   RpcRequest (new fields, encoded after the existing ones; format version bumped):
     request_id   [16]  random per request (CSPRNG)
     issued_at_ms i64   sender's clock
   ```

   The server rejects (`unauthenticated`, with a distinct detail) when
   `|now − issued_at_ms|` exceeds a window (default 30 s, configurable) or when `request_id`
   was already seen within the window. The replay cache is per credential key id: a hash set
   plus a time-ordered ring, so memory ≈ window × request rate and entries expire with the
   window.

2. **Re-using a stolen bearer token** from another identity. A token is a bearer secret, so a
   party that has seen it could build its own valid requests (and any key derived from the
   token, too). Freshness does not help here; proof of possession does. Fix: **bind tokens to
   the transport identity.** Tokens gain an optional `holder` claim (the `subject` of the
   holder's NodeCert, i.e. the identity its Noise static key was certified for). The RPC guard
   accepts a token with a `holder` only on a connection whose authenticated peer certificate
   has that subject, so a token lifted from one client is useless from any other key. Tokens
   without `holder` remain bearer tokens (for compatibility) and can be refused by policy
   (`require_bound_tokens`, default on once every client has a certificate).

- Expiry stays as it is (`expires_ms` inside the signed token).
- `approval` co-signatures already use Ed25519 (bb-hitl), which is proof of possession by
  construction; they gain the same `request_id`/`issued_at_ms` coverage in what they sign.

## Code layout

```
include/blackbox/crypto/{sha512,hmac,hkdf,x25519,chacha20poly1305,random,noise}.hpp
src/crypto/…                        (bb-crypto; bb-hitl links it, aliases kept)
include/blackbox/wire/secure.hpp    SecureConfig, PeerVerifier, NodeCert, secure_upgrade()
src/wire/secure_transport.cpp       handshake state machine + record layer
src/policy/rpc_guard.cpp            replay window, request binding
tests/crypto/…                      RFC + Wycheproof vectors (JSON fixtures under tests/vectors/)
tests/hitl/ed25519_wycheproof_test.cpp
tests/wire/secure_transport_test.cpp  handshake success, wrong authority, expired cert,
                                      key/cert mismatch, tampered record, reordered record,
                                      truncated handshake, timeout, rekey boundary,
                                      plain-client-to-secure-server refused
```

Test vectors: RFC 7748, RFC 8439, RFC 4231, RFC 8032, Wycheproof (x25519, chacha20-poly1305,
ed25519), and the Noise `cacophony` vectors for `Noise_XX_25519_ChaChaPoly_SHA512`.

## Rollout and compatibility

- Mixed clusters are not supported: plaintext and secure nodes cannot talk. Enabling security is
  a whole-cluster restart (documented), consistent with GOAWAY's same-version requirement.
- Performance budget: ChaCha20-Poly1305 in portable C++ is ~1–2 GB/s per core; measured against
  the existing `rpc_vs_tcp_bench` before/after and recorded in `docs/BENCHMARKS.md`.

## Decisions I need from you

1. **Noise XX with `Noise_XX_25519_ChaChaPoly_SHA512`** — approve, or prefer another pattern?
2. **Identity model** — Ed25519-signed short-lived node certificates (default) plus an allow-list
   mode, or allow-list only?
3. **Replay protection** — `request_id` + `issued_at_ms` with a 30 s window, plus tokens bound
   to the holder's certified identity (`holder` claim), with unbound tokens refused by default
   once every client has a certificate?
4. **Plaintext** — keep plain TCP available when no `upgrade` is configured (tests/loopback), or
   refuse it outright outside the test suite?
