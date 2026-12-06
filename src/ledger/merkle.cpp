#include "blackbox/ledger/merkle.hpp"

#include "blackbox/saga/idempotency.hpp"

#include <bit>

namespace blackbox::ledger {

Hash leaf_hash(std::span<const std::byte> data) noexcept {
    saga::Sha256 h;
    const std::byte prefix{0x00};
    h.update(std::span(&prefix, 1));
    h.update(data);
    return h.finish();
}

Hash node_hash(const Hash& left, const Hash& right) noexcept {
    saga::Sha256 h;
    const std::byte prefix{0x01};
    h.update(std::span(&prefix, 1));
    h.update(left);
    h.update(right);
    return h.finish();
}

Hash empty_root() noexcept { return saga::sha256({}); }

namespace {

/// The largest power of two strictly below n (n >= 2).
std::uint64_t split(std::uint64_t n) noexcept { return std::bit_floor(n - 1); }

}  // namespace

std::uint64_t MerkleTree::append(const Hash& leaf) {
    if (levels_.empty()) {
        levels_.emplace_back();
    }
    levels_[0].push_back(leaf);
    // Close every subtree this leaf completes.
    std::size_t h = 0;
    while (levels_[h].size() % 2 == 0) {
        const std::size_t n = levels_[h].size();
        const Hash parent = node_hash(levels_[h][n - 2], levels_[h][n - 1]);
        if (levels_.size() == h + 1) {
            levels_.emplace_back();
        }
        levels_[h + 1].push_back(parent);
        ++h;
    }
    return levels_[0].size() - 1;
}

Hash MerkleTree::subtree(std::uint64_t start, std::uint64_t count) const {
    if (count == 1) {
        return levels_[0][start];
    }
    if (std::has_single_bit(count) && start % count == 0) {
        const auto level = static_cast<std::size_t>(std::countr_zero(count));
        return levels_[level][start / count];  // a complete, aligned subtree: stored
    }
    const std::uint64_t k = split(count);
    return node_hash(subtree(start, k), subtree(start + k, count - k));
}

std::optional<Hash> MerkleTree::root(std::uint64_t n) const {
    if (n > size()) {
        return std::nullopt;
    }
    if (n == 0) {
        return empty_root();
    }
    return subtree(0, n);
}

void MerkleTree::path(std::uint64_t index, std::uint64_t start, std::uint64_t count, std::vector<Hash>& out) const {
    if (count == 1) {
        return;
    }
    const std::uint64_t k = split(count);
    if (index < k) {
        path(index, start, k, out);
        out.push_back(subtree(start + k, count - k));
    } else {
        path(index - k, start + k, count - k, out);
        out.push_back(subtree(start, k));
    }
}

std::optional<std::vector<Hash>> MerkleTree::inclusion_proof(std::uint64_t index, std::uint64_t n) const {
    if (index >= n || n > size()) {
        return std::nullopt;
    }
    std::vector<Hash> out;
    path(index, 0, n, out);
    return out;
}

void MerkleTree::subproof(std::uint64_t first, std::uint64_t start, std::uint64_t count, bool complete,
                          std::vector<Hash>& out) const {
    if (first == count) {
        if (!complete) {
            out.push_back(subtree(start, count));
        }
        return;
    }
    const std::uint64_t k = split(count);
    if (first <= k) {
        subproof(first, start, k, complete, out);
        out.push_back(subtree(start + k, count - k));
    } else {
        subproof(first - k, start + k, count - k, false, out);
        out.push_back(subtree(start, k));
    }
}

std::optional<std::vector<Hash>> MerkleTree::consistency_proof(std::uint64_t first, std::uint64_t second) const {
    if (first == 0 || first > second || second > size()) {
        return std::nullopt;
    }
    std::vector<Hash> out;
    subproof(first, 0, second, true, out);
    return out;
}

bool verify_inclusion(const Hash& leaf, std::uint64_t index, std::uint64_t size, std::span<const Hash> proof,
                      const Hash& root) noexcept {
    if (index >= size) {
        return false;
    }
    std::uint64_t fn = index;
    std::uint64_t sn = size - 1;
    Hash r = leaf;
    for (const Hash& p : proof) {
        if (sn == 0) {
            return false;
        }
        if ((fn & 1) != 0 || fn == sn) {
            r = node_hash(p, r);
            if ((fn & 1) == 0) {
                while ((fn & 1) == 0 && fn != 0) {
                    fn >>= 1;
                    sn >>= 1;
                }
            }
        } else {
            r = node_hash(r, p);
        }
        fn >>= 1;
        sn >>= 1;
    }
    return sn == 0 && r == root;
}

bool verify_consistency(std::uint64_t first, std::uint64_t second, const Hash& first_root, const Hash& second_root,
                        std::span<const Hash> proof) noexcept {
    if (first > second) {
        return false;
    }
    if (first == second) {
        return proof.empty() && first_root == second_root;
    }
    if (first == 0) {
        return proof.empty();
    }
    if (proof.empty()) {
        return false;
    }
    // If first is a power of two, its root is itself a node of the larger tree: prepend it.
    std::vector<Hash> path;
    if (std::has_single_bit(first)) {
        path.push_back(first_root);
    }
    path.insert(path.end(), proof.begin(), proof.end());
    std::uint64_t fn = first - 1;
    std::uint64_t sn = second - 1;
    while ((fn & 1) != 0) {
        fn >>= 1;
        sn >>= 1;
    }
    Hash fr = path.front();
    Hash sr = path.front();
    for (std::size_t i = 1; i < path.size(); ++i) {
        const Hash& c = path[i];
        if (sn == 0) {
            return false;
        }
        if ((fn & 1) != 0 || fn == sn) {
            fr = node_hash(c, fr);
            sr = node_hash(c, sr);
            if ((fn & 1) == 0) {
                while ((fn & 1) == 0 && fn != 0) {
                    fn >>= 1;
                    sn >>= 1;
                }
            }
        } else {
            sr = node_hash(sr, c);
        }
        fn >>= 1;
        sn >>= 1;
    }
    return fr == first_root && sr == second_root && sn == 0;
}

}  // namespace blackbox::ledger
