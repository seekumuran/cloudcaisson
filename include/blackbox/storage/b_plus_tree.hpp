#pragma once

// BPlusTree: a concurrent, disk-backed B+ tree index over BufferPoolManager pages.
//
// Keys are fixed-width byte strings (key_size bytes, 1..1024), ordered by memcmp; use
// encode_key_u64 for integers. Values are 64-bit (e.g. a packed record id). Keys are unique.
//
// Pages. A meta page (its id is the tree's id) records the root page, the key size and the
// node capacities. Every node is one page:
//   [0, 8)   page LSN, always 0: index pages are not WAL-logged (see "Durability")
//   [8, 16)  page id
//   [16]     kind: 1 = leaf, 2 = internal
//   [17]     level: 0 for leaves, parent = child + 1
//   [18, 20) size: entries in a leaf, children in an internal node
//   [20, 22) key size
//   [24, 32) next leaf (leaves; kInvalidPageId at the right end)
//   [32, …)  entries of key_size + 8 bytes: leaves (key, value), internal nodes (key, child),
//            where internal entry 0's key is unused and child i covers keys in
//            [key(i), key(i+1)).
//
// Concurrency: latch crabbing on the buffer pool's per-page reader-writer latches.
//   * find / seek: shared latches down the tree, releasing the parent once the child is
//     latched. A root mutex is crabbed the same way, so the root can change safely.
//   * insert / erase, optimistic pass: shared latches down, an exclusive latch on the leaf
//     only. If the leaf can absorb the change without splitting or underflowing, done.
//   * otherwise, pessimistic pass: exclusive latches down from the root, releasing every
//     ancestor as soon as a node is "safe" (it cannot split for an insert, or underflow for a
//     delete). Splits, merges and redistributions touch only latched nodes. Pages a split
//     needs are allocated before anything changes, so running out of frames cannot leave a
//     half-split tree.
//   * range scans walk the leaf chain left to right, latching the next leaf before
//     releasing the current one. A merge may latch a left sibling while holding its right
//     neighbour, the opposite order, so scans only *try* the next leaf's latch. If it is
//     busy they let go and re-descend from the last key they returned. No deadlock, no
//     missed or repeated keys.
// Each operation pins at most about 2 × height + 2 pages; size the pool for the number of
// threads accordingly.
//
// Durability: the tree lives in buffer-pool pages and persists across a clean shutdown
// (flush the pool) and reopen. Its changes are not WAL-logged, so after a crash an index
// must be rebuilt from its table.

#include "blackbox/storage/buffer_pool.hpp"
#include "blackbox/storage/page.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <shared_mutex>
#include <span>
#include <system_error>
#include <vector>

namespace blackbox::storage {

/// Big-endian, so memcmp order is numeric order.
[[nodiscard]] std::array<std::byte, 8> encode_key_u64(std::uint64_t value) noexcept;
[[nodiscard]] std::uint64_t decode_key_u64(std::span<const std::byte> key) noexcept;

struct BPlusTreeOptions {
    std::uint16_t key_size{8};
    /// Entries per leaf before it splits (0 = as many as fit). Small values (>= 3) make deep
    /// trees with few keys, for tests.
    std::uint16_t leaf_max{0};
    /// Children per internal node before it splits (0 = as many as fit; else >= 3).
    std::uint16_t internal_max{0};
};

struct BPlusTreeStats {
    std::uint32_t height{0};  ///< 1 = the root is a leaf.
    std::uint64_t leaves{0};
    std::uint64_t internal_nodes{0};
    std::uint64_t entries{0};
};

class BPlusTree;

/// A position in the tree. Holds a shared latch (and pin) on its current leaf until it moves
/// on or is destroyed, so do not modify the tree from the thread that holds an iterator.
class BPlusTreeIterator {
public:
    BPlusTreeIterator() = default;
    BPlusTreeIterator(BPlusTreeIterator&&) noexcept = default;
    BPlusTreeIterator& operator=(BPlusTreeIterator&&) noexcept = default;
    BPlusTreeIterator(const BPlusTreeIterator&) = delete;
    BPlusTreeIterator& operator=(const BPlusTreeIterator&) = delete;

    /// False at the end of the tree or after an error.
    [[nodiscard]] bool valid() const noexcept { return leaf_.valid(); }
    /// Valid until the iterator moves.
    [[nodiscard]] std::span<const std::byte> key() const noexcept;
    [[nodiscard]] std::uint64_t value() const noexcept;
    /// Moves to the next key. Returns an error (and becomes invalid) only on I/O failure.
    std::error_code next();
    /// Releases the latch; the iterator becomes invalid.
    void reset() noexcept { leaf_.drop(); }

private:
    friend class BPlusTree;

    /// Positions on the first key >= bound (> bound if `strict`), restarting the descent
    /// whenever the next leaf's latch is busy.
    std::error_code settle(std::span<const std::byte> bound, bool strict, bool leftmost);

    BPlusTree* tree_{nullptr};
    ReadPageGuard leaf_;
    std::uint16_t index_{0};
    std::vector<std::byte> bound_;  // last returned key, for restarts
};

class BPlusTree {
public:
    /// Creates an empty tree; `meta_page` receives the id to open it with later.
    static std::error_code create(BufferPoolManager& pool, const BPlusTreeOptions& options, PageId& meta_page);
    static std::error_code open(BufferPoolManager& pool, PageId meta_page, std::unique_ptr<BPlusTree>& out);

    BPlusTree(const BPlusTree&) = delete;
    BPlusTree& operator=(const BPlusTree&) = delete;

    /// Fails with duplicate_key if the key exists, invalid_argument on a wrong key size.
    std::error_code insert(std::span<const std::byte> key, std::uint64_t value);
    /// Fails with key_not_found if absent.
    std::error_code erase(std::span<const std::byte> key);
    std::error_code find(std::span<const std::byte> key, std::uint64_t& value);

    /// Iterator at the first key >= `key`.
    std::error_code seek(std::span<const std::byte> key, BPlusTreeIterator& out);
    /// Iterator at the smallest key.
    std::error_code begin(BPlusTreeIterator& out);
    /// Calls `visit` for every key in [from, to] in order until it returns false.
    std::error_code scan(std::span<const std::byte> from, std::span<const std::byte> to,
                         const std::function<bool(std::span<const std::byte>, std::uint64_t)>& visit);

    /// Full structural check (single-threaded use only): ordering, separator bounds, uniform
    /// leaf depth, fill limits, leaf chain = in-order traversal. Returns page_corrupt.
    std::error_code validate(BPlusTreeStats& stats);

    [[nodiscard]] PageId meta_page() const noexcept { return meta_page_; }
    [[nodiscard]] std::uint16_t key_size() const noexcept { return key_size_; }
    [[nodiscard]] std::uint16_t leaf_max() const noexcept { return leaf_max_; }
    [[nodiscard]] std::uint16_t internal_max() const noexcept { return internal_max_; }
    /// Pessimistic (structure-modifying) passes taken so far.
    [[nodiscard]] std::uint64_t pessimistic_passes() const noexcept;

private:
    friend class BPlusTreeIterator;
    enum class Op { insert, erase };

    BPlusTree(BufferPoolManager& pool, PageId meta, std::uint16_t key_size, std::uint16_t leaf_max,
              std::uint16_t internal_max, PageId root, std::uint8_t root_level);

    std::error_code check_key(std::span<const std::byte> key) const;
    /// Shared-latched descent to the leaf that covers `key` (leftmost leaf if `leftmost`).
    std::error_code descend_read(std::span<const std::byte> key, bool leftmost, ReadPageGuard& leaf);
    /// Returns would_block if the optimistic pass cannot finish (structure change needed).
    std::error_code optimistic(Op op, std::span<const std::byte> key, std::uint64_t value);
    std::error_code pessimistic(Op op, std::span<const std::byte> key, std::uint64_t value);
    std::error_code write_meta(WritePageGuard& meta);
    void delete_pages(const std::vector<PageId>& pages);

    BufferPoolManager& pool_;
    const PageId meta_page_;
    const std::uint16_t key_size_;
    const std::uint16_t leaf_max_;
    const std::uint16_t internal_max_;

    std::shared_mutex root_mutex_;  // guards root_ and root_level_
    PageId root_;
    std::uint8_t root_level_;

    std::atomic<std::uint64_t> pessimistic_passes_{0};
};

}  // namespace blackbox::storage
