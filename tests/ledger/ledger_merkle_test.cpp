// RFC 9162 Merkle trees: known answers from a literal transcription of the RFC's recursive
// definitions, and exhaustive proof generation / verification / tampering for small trees.

#include "blackbox/ledger/merkle.hpp"

#include <gtest/gtest.h>

#include <string>
#include <utility>

namespace {

using namespace blackbox::ledger;

std::string hex(const Hash& h) {
    static constexpr char kDigits[] = "0123456789abcdef";
    std::string s;
    for (const std::byte b : h) {
        s.push_back(kDigits[std::to_integer<unsigned>(b) >> 4]);
        s.push_back(kDigits[std::to_integer<unsigned>(b) & 15]);
    }
    return s;
}

Hash leaf_n(int i) {
    const std::string text = "leaf-" + std::to_string(i);
    return leaf_hash(std::span(reinterpret_cast<const std::byte*>(text.data()), text.size()));
}

MerkleTree tree_of(int n) {
    MerkleTree t;
    for (int i = 0; i < n; ++i) {
        t.append(leaf_n(i));
    }
    return t;
}

std::vector<std::string> hexes(const std::vector<Hash>& hs) {
    std::vector<std::string> out;
    for (const Hash& h : hs) {
        out.push_back(hex(h));
    }
    return out;
}

TEST(Merkle, RootsMatchTheRfcDefinition) {
    const std::pair<int, const char*> roots[] = {
        {0, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"},
        {1, "305df59f9590c3c9ac63d2b2743c388e3792449078cebf7fb3dbe6471643b2b7"},
        {2, "60a53eed0de87a90c8e59427c59c46253c33a76a09502a51801300927b7e6bdc"},
        {3, "cf763a041c81ceef1578a6083f75c61bef2e0014f2a3e683a97fcfca5be7f19a"},
        {5, "00d21829a5503145348abcf712513eacf2a274211ad83e970202bb5b6d80b286"},
        {7, "0b007fb915eb9b2a146f54b1c86ec53b664f8e455b7660b0b6ee13edc0d921c0"},
        {8, "ca6b7b3e674ac86c1027b59c87c064fc3bc27b313294c75f83bd05fdd13f0dcf"},
        {13, "a8ef4844c8e1d5ba49c811cdb86e95791f5d32ca7d9709afda28fdf65e949a53"},
        {31, "aab4ae4540feef0c96657b2b25243c835f384b2fd2a9ae5086bda4be167c7582"},
        {64, "11206652df8512a0fbdc024270fcb6e4f72b5a9414f34e92f880242f6926f9a9"},
    };
    const MerkleTree t = tree_of(64);
    for (const auto& [n, root] : roots) {
        EXPECT_EQ(hex(*t.root(static_cast<std::uint64_t>(n))), root) << n;
        EXPECT_EQ(hex(tree_of(n).root()), root) << n;  // prefix root == root of the smaller tree
    }
    EXPECT_FALSE(t.root(65));
}

TEST(Merkle, ProofsMatchTheRfcDefinition) {
    const MerkleTree t = tree_of(13);
    EXPECT_EQ(hexes(*t.inclusion_proof(5, 13)),
              (std::vector<std::string>{"ea9fc1a1b6e191b460d0d6306e3e870c173f39330f13cda1b70cfc72bdc398ba",
                                        "398ebdeb46e179eeffacef4635fd30410954e169b88e22741fa96cffb1022a85",
                                        "bdd1c5ff55b19cb6b0e7c761bf9a6ccaa27fbbfc07b74f1fabb6e911a0bd2ab3",
                                        "d0b7438526b80d82cf51c096a8b65a2c19c09e0cff94419d42362be94aec5b64"}));
    EXPECT_EQ(hexes(*t.consistency_proof(6, 13)),
              (std::vector<std::string>{"985bb5d36b927800876871da925a7e82abe83a9ddba5882920a007a55ea2b376",
                                        "398ebdeb46e179eeffacef4635fd30410954e169b88e22741fa96cffb1022a85",
                                        "bdd1c5ff55b19cb6b0e7c761bf9a6ccaa27fbbfc07b74f1fabb6e911a0bd2ab3",
                                        "d0b7438526b80d82cf51c096a8b65a2c19c09e0cff94419d42362be94aec5b64"}));
    EXPECT_EQ(hexes(*tree_of(8).consistency_proof(4, 8)),
              (std::vector<std::string>{"f58aaab46122102d66b00c5eb50b13dd763b5f800139b424fda8b1cacae1408a"}));
    EXPECT_FALSE(t.inclusion_proof(13, 13));
    EXPECT_FALSE(t.consistency_proof(0, 13));
    EXPECT_FALSE(t.consistency_proof(7, 14));
}

TEST(Merkle, EveryInclusionProofVerifiesAndNoTamperedOneDoes) {
    const MerkleTree t = tree_of(70);
    for (std::uint64_t n = 1; n <= 70; ++n) {
        const Hash root = *t.root(n);
        for (std::uint64_t i = 0; i < n; ++i) {
            const std::vector<Hash> proof = *t.inclusion_proof(i, n);
            ASSERT_TRUE(verify_inclusion(t.leaf(i), i, n, proof, root)) << i << "/" << n;
            // Wrong leaf, index, size or root.
            ASSERT_FALSE(verify_inclusion(t.leaf((i + 1) % 70), i, n, proof, root)) << i << "/" << n;
            if (n > 1) {
                ASSERT_FALSE(verify_inclusion(t.leaf(i), (i + 1) % n, n, proof, root)) << i << "/" << n;
            }
            // (A wrong tree size can coincide with a valid path shape — e.g. leaf 0 of 3 vs of 4 —
            // which is why the size is bound by the signed tree head, not by the proof.)
            ASSERT_FALSE(verify_inclusion(t.leaf(i), i, n, proof, *t.root(n == 70 ? 69 : n + 1))) << i << "/" << n;
            ASSERT_FALSE(verify_inclusion(t.leaf(i), n, n, proof, root));
            // Every single-element change, and a truncated or extended path.
            for (std::size_t k = 0; k < proof.size(); ++k) {
                std::vector<Hash> bad = proof;
                bad[k][k % 32] ^= std::byte{0x40};
                ASSERT_FALSE(verify_inclusion(t.leaf(i), i, n, bad, root)) << i << "/" << n << " element " << k;
            }
            if (!proof.empty()) {
                ASSERT_FALSE(verify_inclusion(t.leaf(i), i, n, std::span(proof).first(proof.size() - 1), root));
            }
            std::vector<Hash> longer = proof;
            longer.push_back(root);
            ASSERT_FALSE(verify_inclusion(t.leaf(i), i, n, longer, root));
        }
    }
}

TEST(Merkle, EveryConsistencyProofVerifiesAndNoTamperedOneDoes) {
    const MerkleTree t = tree_of(70);
    for (std::uint64_t n = 1; n <= 70; ++n) {
        for (std::uint64_t m = 1; m <= n; ++m) {
            const std::vector<Hash> proof = *t.consistency_proof(m, n);
            const Hash rm = *t.root(m);
            const Hash rn = *t.root(n);
            ASSERT_TRUE(verify_consistency(m, n, rm, rn, proof)) << m << "->" << n;
            if (m == n) {
                ASSERT_TRUE(proof.empty());
                continue;
            }
            // A rewritten history: the old root of a different log.
            Hash forged = rm;
            forged[0] ^= std::byte{1};
            ASSERT_FALSE(verify_consistency(m, n, forged, rn, proof)) << m << "->" << n;
            ASSERT_FALSE(verify_consistency(m, n, rm, forged, proof)) << m << "->" << n;
            for (std::size_t k = 0; k < proof.size(); ++k) {
                std::vector<Hash> bad = proof;
                bad[k][31 - k % 32] ^= std::byte{0x02};
                ASSERT_FALSE(verify_consistency(m, n, rm, rn, bad)) << m << "->" << n << " element " << k;
            }
            ASSERT_FALSE(verify_consistency(m, n, rm, rn, {})) << m << "->" << n;
            ASSERT_FALSE(verify_consistency(n, m, rn, rm, proof));  // backwards
            if (m + 1 < n) {
                ASSERT_FALSE(verify_consistency(m + 1, n, rm, rn, proof)) << m << "->" << n;
            }
        }
    }
    // Edge cases: the empty tree is a prefix of everything; equal sizes need equal roots.
    EXPECT_TRUE(verify_consistency(0, 5, empty_root(), *t.root(5), {}));
    EXPECT_FALSE(verify_consistency(5, 5, *t.root(5), *t.root(6), {}));
}

TEST(Merkle, LeafAndNodeHashesAreDomainSeparated) {
    // A leaf whose data is (0x01 || a || b) must not collide with the node over a and b.
    const Hash a = leaf_n(1);
    const Hash b = leaf_n(2);
    std::vector<std::byte> forged{std::byte{0x01}};
    forged.insert(forged.end(), a.begin(), a.end());
    forged.insert(forged.end(), b.begin(), b.end());
    EXPECT_NE(leaf_hash(std::span(forged).subspan(1)), node_hash(a, b));
    EXPECT_NE(leaf_hash(forged), node_hash(a, b));
}

}  // namespace
