#pragma once

// Cryptographic idempotency for bb-saga.
//
// Keys. Every action and compensation execution gets an IdempotencyKey:
//   HMAC-SHA256(secret, "bb-saga/idempotency/v1" | str saga_id | str definition | u32 step_index
//                       | str step | u8 phase | u32 execution)
// where str is a u32 little-endian length followed by the bytes. The length prefixes make the
// encoding injective, so two different scopes can never produce the same message (plain
// "saga/step/n" strings cannot promise that: an id containing '/' collides). HMAC makes keys
// unforgeable and unguessable by anyone without the secret, while staying deterministic: every
// retry, every crash re-run and every replay of the same execution derives the same key, on
// any worker that shares the secret.
//
// Receivers. A key only prevents duplicate side effects if the receiver records it in the
// same atomic write as the effect itself. IdempotencyStore is that receiver-side table: the
// caller's state change ("payload") and the (key, request fingerprint, response) entry are
// committed as ONE checksummed, synced record, and the receiver's state is rebuilt on open by
// re-applying the committed payloads. So:
//   - a crash before the record is durable leaves no effect and no key (the retry executes);
//   - a crash after it leaves both (the retry is answered from the record, not re-executed);
//   - the same key with a different request is refused (idempotency_conflict), never merged.
//
// SHA-256 and HMAC are implemented here directly (FIPS 180-4, RFC 2104); there is no external
// crypto dependency.

#include "blackbox/storage/lsm/file_system.hpp"

#include <array>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace blackbox::saga {

using Digest = std::array<std::byte, 32>;

/// Incremental SHA-256 (FIPS 180-4).
class Sha256 {
public:
    Sha256() noexcept;
    void update(std::span<const std::byte> data) noexcept;
    void update(std::string_view text) noexcept;
    /// Finishes and returns the digest. The object must not be used afterwards.
    [[nodiscard]] Digest finish() noexcept;

private:
    void compress(const std::byte* block) noexcept;

    std::array<std::uint32_t, 8> state_;
    std::array<std::byte, 64> buffer_{};
    std::size_t buffered_{0};
    std::uint64_t total_bytes_{0};
};

[[nodiscard]] Digest sha256(std::span<const std::byte> data) noexcept;
[[nodiscard]] Digest hmac_sha256(std::span<const std::byte> key, std::span<const std::byte> message) noexcept;
[[nodiscard]] std::string to_hex(std::span<const std::byte> bytes);

/// Compares in time independent of where the inputs differ.
[[nodiscard]] bool constant_time_equal(std::span<const std::byte> a, std::span<const std::byte> b) noexcept;

struct IdempotencyKey {
    Digest bytes{};

    [[nodiscard]] std::string hex() const { return to_hex(bytes); }
    /// Parses 64 hex digits (either case). False otherwise.
    [[nodiscard]] static bool from_hex(std::string_view hex, IdempotencyKey& out) noexcept;

    auto operator<=>(const IdempotencyKey&) const = default;
};

/// What one key identifies: one logical execution of an action or a compensation.
struct KeyScope {
    std::string_view saga_id;
    std::string_view definition;
    std::uint32_t step_index{0};
    std::string_view step;
    bool compensating{false};
    std::uint32_t execution{1};  ///< 1-based; the n-th execution (or compensation) of this step.
};

[[nodiscard]] IdempotencyKey derive_idempotency_key(std::span<const std::byte> secret, const KeyScope& scope);

// --- Receiver-side store ------------------------------------------------------------------

enum class Disposition : std::uint8_t {
    executed,  ///< First delivery of this key: decided, committed and applied now.
    replayed,  ///< A duplicate: answered from the committed record, nothing re-executed.
};

struct IdempotentCommit {
    std::string response;           ///< Returned to this and every duplicate delivery.
    std::vector<std::byte> payload; ///< The receiver's state change, re-applied on recovery.
};

struct IdempotencyStoreStats {
    std::uint64_t entries{0};
    std::uint64_t executed{0};   ///< By this instance.
    std::uint64_t replayed{0};   ///< By this instance.
    std::uint64_t conflicts{0};  ///< By this instance.
    std::uint64_t syncs{0};
    std::uint64_t file_bytes{0};
    std::uint64_t truncated_tail{0};  ///< Bytes of torn tail dropped by open().
};

/// File: "idempotency.log" — 24-byte header (magic "BBXIDEM1", u64 format 1, u32 CRC-32C of
/// those 16 bytes, u32 zero), then records u32 length | u32 CRC-32C | body, body =
/// u8 type (1) | key[32] | request SHA-256[32] | str response | u32 length + payload.
class IdempotencyStore {
public:
    /// Decides the effect of a first delivery from the request and the receiver's current
    /// state. It must not change any state itself; an error aborts with nothing recorded.
    using Decide = std::function<std::error_code(std::span<const std::byte> request, IdempotentCommit& out)>;
    /// Applies a committed payload to the receiver's state: on open() for every committed
    /// record in order, and after each new commit is durable.
    using Apply = std::function<void(std::span<const std::byte> payload)>;

    /// Opens (creating if needed) the store and replays every committed record through `apply`.
    static std::error_code open(storage::lsm::FileSystem& fs, Apply apply, std::unique_ptr<IdempotencyStore>& out);
    ~IdempotencyStore();
    IdempotencyStore(const IdempotencyStore&) = delete;
    IdempotencyStore& operator=(const IdempotencyStore&) = delete;

    /// Executes `request` under `key` at most once. idempotency_conflict if `key` was committed
    /// with a different request. After an I/O error every later call fails with it.
    std::error_code submit(const IdempotencyKey& key, std::span<const std::byte> request, const Decide& decide,
                           std::string& response, Disposition& disposition);

    [[nodiscard]] bool contains(const IdempotencyKey& key) const { return entries_.contains(key); }
    [[nodiscard]] IdempotencyStoreStats stats() const noexcept { return stats_; }

private:
    struct Entry {
        Digest fingerprint{};
        std::string response;
    };
    explicit IdempotencyStore(Apply apply) : apply_(std::move(apply)) {}

    Apply apply_;
    std::shared_ptr<storage::LogStorage> file_;
    std::uint64_t offset_{0};
    std::map<IdempotencyKey, Entry> entries_;
    std::error_code failure_;
    IdempotencyStoreStats stats_;
};

}  // namespace blackbox::saga
