#pragma once

// Ed25519 signatures (RFC 8032) and SHA-512 (FIPS 180-4), implemented directly.
//
// Approval gates need signatures that the party checking them cannot forge: an approver holds
// a private seed, the gate only ever holds public keys. (HMAC would let anyone holding the
// verification key mint approvals.)
//
//   * Field arithmetic mod 2^255 - 19 on 16 x 16-bit limbs in int64; curve constants (d, the
//     square root of -1 and the base point) are derived at first use from their definitions.
//   * Scalar multiplication is a constant-time ladder (a conditional swap per bit, no
//     secret-dependent branches or indexes); scalar reduction mod L is a constant-time binary
//     long division. Secret seeds, expanded keys and nonces are wiped after use.
//   * verify() is strict: it rejects a non-canonical S (S >= L), a public key or R that is not
//     a canonical point encoding, and any key that does not decode. It checks the cofactorless
//     equation encode([S]B - [k]A) == R.

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace blackbox::hitl {

using Digest512 = std::array<std::byte, 64>;

/// Incremental SHA-512.
class Sha512 {
public:
    Sha512() noexcept;
    void update(std::span<const std::byte> data) noexcept;
    void update(std::string_view text) noexcept;
    /// Finishes and returns the digest. The object must not be used afterwards.
    [[nodiscard]] Digest512 finish() noexcept;

private:
    void compress(const std::byte* block) noexcept;

    std::array<std::uint64_t, 8> state_;
    std::array<std::byte, 128> buffer_{};
    std::size_t buffered_{0};
    std::uint64_t total_bytes_{0};
};

[[nodiscard]] Digest512 sha512(std::span<const std::byte> data) noexcept;

namespace ed25519 {

using Seed = std::array<std::byte, 32>;       ///< The private key (RFC 8032 "secret key").
using PublicKey = std::array<std::byte, 32>;
using Signature = std::array<std::byte, 64>;  ///< R || S

[[nodiscard]] PublicKey public_key(const Seed& seed) noexcept;
[[nodiscard]] Signature sign(const Seed& seed, std::span<const std::byte> message) noexcept;
[[nodiscard]] bool verify(const PublicKey& key, std::span<const std::byte> message, const Signature& signature) noexcept;

/// Overwrites `bytes` in a way the optimizer may not remove.
void secure_zero(std::span<std::byte> bytes) noexcept;

}  // namespace ed25519

}  // namespace blackbox::hitl
