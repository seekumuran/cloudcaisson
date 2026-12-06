#pragma once

// bb-runtime RangeAllocator: a fixed-capacity, offset-based allocator for one memory tier.
//
// It manages offsets in [0, capacity) — not pointers — so the same allocator serves pinned host
// memory and device memory the host cannot dereference. Every block (free or used) is a node in
// an address-ordered doubly linked list; allocation is best-fit over the free blocks, freeing
// coalesces with both neighbours, so free space never fragments into adjacent free blocks.
//
// Zero allocations after construction: the node pool is sized once (max_blocks) and nodes are
// recycled through an index free-list. With n live allocations there are at most 2n + 1 blocks,
// so max_blocks = 2 * max_live + 1 guarantees allocation never fails for lack of a node.
// Every operation is noexcept.

#include <cstdint>
#include <optional>
#include <vector>

namespace blackbox::runtime {

class RangeAllocator {
public:
    /// A live allocation. `node` lets free() run in O(1).
    struct Block {
        std::uint64_t offset = 0;
        std::uint64_t size = 0;    ///< Rounded up to the alignment.
        std::uint32_t node = kNone;
        [[nodiscard]] bool valid() const noexcept { return node != kNone; }
    };

    static constexpr std::uint32_t kNone = 0xFFFF'FFFFu;

    /// capacity is rounded down to a multiple of alignment (a power of two).
    /// Throws std::invalid_argument for a zero / non-power-of-two alignment or max_blocks == 0.
    RangeAllocator(std::uint64_t capacity, std::uint64_t alignment, std::uint32_t max_blocks);

    /// Best-fit allocation of `size` bytes (rounded up to the alignment; 0 counts as 1).
    /// nullopt when no free block is large enough (or, impossibly with a correctly sized pool,
    /// when no node is left to split with).
    [[nodiscard]] std::optional<Block> allocate(std::uint64_t size) noexcept;

    /// Returns a block from allocate(). Freeing an invalid or already-free block is a no-op.
    void free(const Block& block) noexcept;

    [[nodiscard]] std::uint64_t capacity() const noexcept { return capacity_; }
    [[nodiscard]] std::uint64_t alignment() const noexcept { return alignment_; }
    [[nodiscard]] std::uint64_t used() const noexcept { return used_; }
    [[nodiscard]] std::uint64_t free_bytes() const noexcept { return capacity_ - used_; }
    [[nodiscard]] std::uint64_t peak_used() const noexcept { return peak_; }
    [[nodiscard]] std::uint64_t largest_free() const noexcept;
    [[nodiscard]] std::uint32_t live_allocations() const noexcept { return live_; }
    [[nodiscard]] std::uint32_t block_count() const noexcept { return blocks_; }

    /// Rounds a request the way allocate() will.
    [[nodiscard]] std::uint64_t rounded(std::uint64_t size) const noexcept;

    /// Walks the list and checks every structural invariant (coverage, ordering, no adjacent
    /// free blocks, byte accounting). For tests and debug assertions.
    [[nodiscard]] bool check_invariants() const noexcept;

private:
    struct Node {
        std::uint64_t offset = 0;
        std::uint64_t size = 0;
        std::uint32_t prev = kNone;
        std::uint32_t next = kNone;
        bool free = true;
        bool in_use = false;  ///< Node is part of the block list (vs. on the node free-list).
    };

    std::uint32_t take_node() noexcept;
    void return_node(std::uint32_t index) noexcept;

    std::uint64_t capacity_;
    std::uint64_t alignment_;
    std::uint64_t used_ = 0;
    std::uint64_t peak_ = 0;
    std::uint32_t live_ = 0;
    std::uint32_t blocks_ = 0;
    std::uint32_t head_ = kNone;
    std::uint32_t spare_ = kNone;   ///< Head of the unused-node list (linked through `next`).
    std::vector<Node> nodes_;
};

}  // namespace blackbox::runtime
