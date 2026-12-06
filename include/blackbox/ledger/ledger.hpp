#pragma once

// bb-ledger: an append-only SHA-256 Merkle-tree audit ledger.
//
// Every request, policy decision, SQL statement, workflow transition and approval becomes an
// Entry; its canonical encoding is a leaf of an RFC 9162 Merkle tree (merkle.hpp). The ledger
// periodically commits to the whole log with a Signed Tree Head (STH): the tree size, its root
// hash and a timestamp, signed with the ledger's Ed25519 key.
//
// What that buys:
//   * Immutability you can check. A leaf cannot change, move or disappear without changing
//     every root after it. Anyone holding an STH can demand an inclusion proof that a given
//     entry is in the log at its index (O(log n) hashes) and verify it offline.
//   * Append-only you can check. Between any two STHs the ledger can produce a consistency
//     proof that the older tree is a prefix of the newer one. LedgerMonitor keeps the newest
//     STH it trusts and refuses any later one that is not provably an extension of it — so a
//     rewritten, truncated (rolled back) or forked history is detected even when the attacker
//     holds the signing key and re-signs everything.
//   * Tamper detection at rest. The log file is a sequence of framed records ([len][~len]
//     [payload][CRC-32C]): entries and STH checkpoints. open() and verify() recompute every leaf
//     and every root from the bytes on storage and check each recorded STH's signature and
//     root against them. An edit that keeps the framing and CRCs valid (an attacker, not a
//     bit flip) is still caught by the first STH covering the changed entry; the report names
//     the range of entries it must be in. Entries after the newest STH are only CRC-protected
//     until the next checkpoint, so checkpoint_every bounds that window (1 = sign every entry).
//
// Durability: each append is written and synced before append() returns (sync_every_append);
// a torn final record from a crash is dropped on open. Thread-safe.
//
// Privacy: entries record identities, actions, outcomes and digests. The sinks (sinks.hpp)
// record SQL text but only a digest of its parameters, and never record credentials.

#include "blackbox/hitl/ed25519.hpp"
#include "blackbox/ledger/merkle.hpp"
#include "blackbox/storage/lsm/file_system.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace blackbox::ledger {

enum class LedgerErrc {
    invalid_argument = 1,
    storage_failure,
    log_corrupt,        ///< A record does not frame or decode (CRC mismatch, bad length, ...).
    tampered,           ///< The log's contents contradict a signed tree head it contains.
    bad_signature,      ///< A tree head's signature does not verify.
    not_consistent,     ///< A tree head is not an append-only extension of a trusted one.
    rollback,           ///< A tree head is smaller than one already trusted.
    out_of_range,
};

[[nodiscard]] const std::error_category& ledger_category() noexcept;
[[nodiscard]] std::error_code make_error_code(LedgerErrc code) noexcept;

enum class EntryKind : std::uint8_t {
    request = 1,              ///< An RPC / API call.
    policy_decision = 2,
    sql_query = 3,
    workflow_transition = 4,
    approval = 5,             ///< Human-in-the-loop approval state change.
    custom = 6,
};

[[nodiscard]] std::string_view to_string(EntryKind kind) noexcept;

struct Entry {
    EntryKind kind{EntryKind::custom};
    std::int64_t timestamp_ms{0};  ///< Set by the ledger at append (monotonic, never decreasing).
    std::string source;            ///< Which component: "bb-policy", "bb-sql", "bb-saga", ...
    std::string actor;             ///< Who: subject, agent, saga id.
    std::string action;            ///< What: "db.insert", "rpc.call", "step_succeeded", ...
    std::string target;            ///< On what: "table/payments", "rpc/ledger.Post", step name.
    std::string outcome;           ///< "permit", "denied:tenant_mismatch", "ok", "error:...", ...
    std::map<std::string, std::string> details;  ///< Sorted, so the encoding is canonical.

    bool operator==(const Entry&) const = default;
};

/// Canonical binary encoding: the Merkle leaf data.
[[nodiscard]] std::vector<std::byte> encode(const Entry& entry);
[[nodiscard]] std::optional<Entry> decode_entry(std::span<const std::byte> bytes);
[[nodiscard]] Hash entry_leaf_hash(const Entry& entry);

struct SignedTreeHead {
    std::string log_id;
    std::uint64_t size{0};
    Hash root{};
    std::int64_t timestamp_ms{0};
    hitl::ed25519::Signature signature{};

    bool operator==(const SignedTreeHead&) const = default;
};

/// The bytes an STH signature covers (domain-separated).
[[nodiscard]] std::vector<std::byte> tree_head_message(const SignedTreeHead& head);
[[nodiscard]] bool verify_tree_head(const SignedTreeHead& head, const hitl::ed25519::PublicKey& key);

struct LedgerOptions {
    std::string log_name{"audit-ledger.log"};
    std::string log_id{"blackbox-audit"};
    std::uint64_t checkpoint_every{64};  ///< Sign a tree head every N entries (0: only on demand).
    bool sync_every_append{true};
};

struct VerificationReport {
    bool ok{false};
    std::uint64_t entries{0};
    std::uint64_t tree_heads{0};
    Hash root{};
    std::string problem;
    /// When a tree head is contradicted: the changed entry lies in [suspect_from, suspect_to).
    std::uint64_t suspect_from{0};
    std::uint64_t suspect_to{0};
};

struct LedgerStats {
    std::uint64_t appended{0};
    std::uint64_t checkpoints{0};
    std::uint64_t append_failures{0};
    std::uint64_t recovered_entries{0};
    std::uint64_t dropped_torn_bytes{0};
};

using LedgerClock = std::function<std::int64_t()>;

class AuditLedger {
public:
    /// Opens (or creates) the ledger in `fs` (null: memory only), verifying everything it
    /// recovers: tampered / bad_signature / log_corrupt refuse to open a contradicted log.
    static std::error_code open(storage::lsm::FileSystem* fs, const hitl::ed25519::Seed& signing_key,
                                LedgerOptions options, LedgerClock clock, std::unique_ptr<AuditLedger>& out);
    ~AuditLedger();
    AuditLedger(const AuditLedger&) = delete;
    AuditLedger& operator=(const AuditLedger&) = delete;

    /// Appends an entry (its timestamp is assigned here); `index` (optional) receives its index.
    std::error_code append(Entry entry, std::uint64_t* index = nullptr);
    /// Signs and records a tree head over everything appended so far.
    std::error_code checkpoint(SignedTreeHead* out = nullptr);

    [[nodiscard]] std::uint64_t size() const;
    [[nodiscard]] Hash root() const;
    [[nodiscard]] std::optional<Entry> entry(std::uint64_t index) const;
    [[nodiscard]] std::vector<Entry> entries(std::uint64_t from, std::uint64_t to) const;
    /// The newest signed tree head (size 0 before the first checkpoint).
    [[nodiscard]] SignedTreeHead latest_tree_head() const;
    [[nodiscard]] std::vector<SignedTreeHead> tree_heads() const;

    std::error_code inclusion_proof(std::uint64_t index, std::uint64_t tree_size, std::vector<Hash>& out) const;
    std::error_code consistency_proof(std::uint64_t first, std::uint64_t second, std::vector<Hash>& out) const;

    /// Re-reads the log from storage and re-verifies it from scratch against what the ledger
    /// has committed to (memory-only ledgers verify their in-memory state).
    [[nodiscard]] VerificationReport verify() const;

    [[nodiscard]] const hitl::ed25519::PublicKey& public_key() const noexcept;
    [[nodiscard]] LedgerStats stats() const;

    struct Impl;

private:
    explicit AuditLedger(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

/// Offline check that `entry` is leaf `index` of the tree `head` commits to.
[[nodiscard]] bool verify_entry_inclusion(const Entry& entry, std::uint64_t index, const SignedTreeHead& head,
                                          std::span<const Hash> proof, const hitl::ed25519::PublicKey& key);

/// An external party that follows a ledger and keeps it honest: it trusts only tree heads that
/// are properly signed and provably extend the last one it trusted.
class LedgerMonitor {
public:
    explicit LedgerMonitor(hitl::ed25519::PublicKey key) : key_(key) {}

    /// Accepts `head` if it is signed by the ledger key and, given `proof` (the ledger's
    /// consistency proof from the trusted size to head.size), extends the trusted head.
    std::error_code observe(const SignedTreeHead& head, std::span<const Hash> proof);
    [[nodiscard]] const std::optional<SignedTreeHead>& trusted() const noexcept { return trusted_; }

private:
    hitl::ed25519::PublicKey key_;
    std::optional<SignedTreeHead> trusted_;
};

}  // namespace blackbox::ledger

template <>
struct std::is_error_code_enum<blackbox::ledger::LedgerErrc> : std::true_type {};
