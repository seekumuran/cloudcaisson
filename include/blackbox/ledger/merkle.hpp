#pragma once

// RFC 9162 (Certificate Transparency v2) Merkle trees over SHA-256.
//
//   leaf hash      SHA-256(0x00 || leaf data)
//   interior node  SHA-256(0x01 || left || right)
//   MTH(D[0:n])    SHA-256() for n = 0; the leaf hash for n = 1; otherwise, with k the largest
//                  power of two below n, node(MTH(D[0:k]), MTH(D[k:n]))
//
// The 0x00 / 0x01 prefixes keep a leaf from ever being passed off as an interior node (second
// preimage attacks). Proofs and their verification follow RFC 9162 sections 2.1.3 and 2.1.4
// exactly: an inclusion proof shows entry i is in the tree of size n with a given root; a
// consistency proof shows the tree of size m is a prefix of the tree of size n — that the log
// only ever grew, without rewriting or dropping anything it had committed to.
//
// MerkleTree keeps every complete, aligned subtree hash (about two hashes per leaf), so append
// is amortized O(1) and the root of any prefix, any inclusion proof and any consistency proof
// cost O(log n) hash operations.

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace blackbox::ledger {

using Hash = std::array<std::byte, 32>;

[[nodiscard]] Hash leaf_hash(std::span<const std::byte> data) noexcept;
[[nodiscard]] Hash node_hash(const Hash& left, const Hash& right) noexcept;
/// MTH of the empty tree: SHA-256 of nothing.
[[nodiscard]] Hash empty_root() noexcept;

class MerkleTree {
public:
    /// Appends a leaf hash (leaf_hash of the entry); returns its index.
    std::uint64_t append(const Hash& leaf);

    [[nodiscard]] std::uint64_t size() const noexcept { return levels_.empty() ? 0 : levels_[0].size(); }
    [[nodiscard]] const Hash& leaf(std::uint64_t index) const { return levels_.at(0).at(index); }

    /// MTH of the first `size` leaves; nullopt if size > size().
    [[nodiscard]] std::optional<Hash> root(std::uint64_t size) const;
    [[nodiscard]] Hash root() const { return *root(size()); }

    /// RFC 9162 PATH(index, D[0:size]); nullopt unless index < size <= size().
    [[nodiscard]] std::optional<std::vector<Hash>> inclusion_proof(std::uint64_t index, std::uint64_t size) const;
    /// RFC 9162 PROOF(first, D[0:second]); nullopt unless 0 < first <= second <= size().
    [[nodiscard]] std::optional<std::vector<Hash>> consistency_proof(std::uint64_t first, std::uint64_t second) const;

private:
    /// MTH(D[start : start + count]) where the range is one the RFC recursion visits.
    [[nodiscard]] Hash subtree(std::uint64_t start, std::uint64_t count) const;
    void path(std::uint64_t index, std::uint64_t start, std::uint64_t count, std::vector<Hash>& out) const;
    void subproof(std::uint64_t first, std::uint64_t start, std::uint64_t count, bool complete,
                  std::vector<Hash>& out) const;

    /// levels_[h][i]: the hash of leaves [i * 2^h, (i + 1) * 2^h), for every complete such range.
    std::vector<std::vector<Hash>> levels_;
};

/// RFC 9162 2.1.3.2.
[[nodiscard]] bool verify_inclusion(const Hash& leaf, std::uint64_t index, std::uint64_t size,
                                    std::span<const Hash> proof, const Hash& root) noexcept;

/// RFC 9162 2.1.4.2. first == second needs an empty proof and equal roots; first == 0 is
/// consistent with anything (the empty tree is a prefix of every tree) and needs an empty proof.
[[nodiscard]] bool verify_consistency(std::uint64_t first, std::uint64_t second, const Hash& first_root,
                                      const Hash& second_root, std::span<const Hash> proof) noexcept;

}  // namespace blackbox::ledger
