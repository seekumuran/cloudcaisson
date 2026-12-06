#include "blackbox/runtime/range_allocator.hpp"

#include <stdexcept>

namespace blackbox::runtime {

RangeAllocator::RangeAllocator(std::uint64_t capacity, std::uint64_t alignment, std::uint32_t max_blocks)
    : capacity_(0), alignment_(alignment) {
    if (alignment == 0 || (alignment & (alignment - 1)) != 0) {
        throw std::invalid_argument("RangeAllocator alignment must be a power of two");
    }
    if (max_blocks == 0) {
        throw std::invalid_argument("RangeAllocator needs at least one block");
    }
    capacity_ = capacity & ~(alignment - 1);
    nodes_.resize(max_blocks);
    for (std::uint32_t i = 0; i < max_blocks; ++i) {
        nodes_[i].next = i + 1 < max_blocks ? i + 1 : kNone;
    }
    spare_ = 0;
    if (capacity_ > 0) {
        head_ = take_node();
        Node& whole = nodes_[head_];
        whole.offset = 0;
        whole.size = capacity_;
        whole.prev = kNone;
        whole.next = kNone;
        whole.free = true;
    }
}

std::uint32_t RangeAllocator::take_node() noexcept {
    const std::uint32_t index = spare_;
    if (index == kNone) {
        return kNone;
    }
    spare_ = nodes_[index].next;
    nodes_[index] = Node{};
    nodes_[index].in_use = true;
    ++blocks_;
    return index;
}

void RangeAllocator::return_node(std::uint32_t index) noexcept {
    nodes_[index].in_use = false;
    nodes_[index].next = spare_;
    spare_ = index;
    --blocks_;
}

std::uint64_t RangeAllocator::rounded(std::uint64_t size) const noexcept {
    if (size == 0) {
        size = 1;
    }
    if (size > UINT64_MAX - (alignment_ - 1)) {
        return UINT64_MAX;
    }
    return (size + alignment_ - 1) & ~(alignment_ - 1);
}

std::optional<RangeAllocator::Block> RangeAllocator::allocate(std::uint64_t size) noexcept {
    const std::uint64_t need = rounded(size);
    if (need > capacity_ - used_) {
        return std::nullopt;
    }
    std::uint32_t best = kNone;
    for (std::uint32_t i = head_; i != kNone; i = nodes_[i].next) {
        const Node& n = nodes_[i];
        if (n.free && n.size >= need && (best == kNone || n.size < nodes_[best].size)) {
            best = i;
            if (n.size == need) {
                break;
            }
        }
    }
    if (best == kNone) {
        return std::nullopt;
    }
    if (nodes_[best].size > need) {
        // Split: the allocation takes the front, the remainder stays free behind it.
        const std::uint32_t rest = take_node();
        if (rest == kNone) {
            return std::nullopt;
        }
        Node& b = nodes_[best];
        Node& r = nodes_[rest];
        r.offset = b.offset + need;
        r.size = b.size - need;
        r.free = true;
        r.prev = best;
        r.next = b.next;
        if (b.next != kNone) {
            nodes_[b.next].prev = rest;
        }
        b.next = rest;
        b.size = need;
    }
    Node& b = nodes_[best];
    b.free = false;
    used_ += b.size;
    peak_ = used_ > peak_ ? used_ : peak_;
    ++live_;
    return Block{b.offset, b.size, best};
}

void RangeAllocator::free(const Block& block) noexcept {
    if (!block.valid() || block.node >= nodes_.size()) {
        return;
    }
    std::uint32_t index = block.node;
    Node* n = &nodes_[index];
    if (!n->in_use || n->free || n->offset != block.offset) {
        return;
    }
    used_ -= n->size;
    --live_;
    n->free = true;
    // Merge with the next block.
    if (n->next != kNone && nodes_[n->next].free) {
        const std::uint32_t next = n->next;
        n->size += nodes_[next].size;
        n->next = nodes_[next].next;
        if (n->next != kNone) {
            nodes_[n->next].prev = index;
        }
        return_node(next);
    }
    // Merge into the previous block.
    if (n->prev != kNone && nodes_[n->prev].free) {
        const std::uint32_t prev = n->prev;
        nodes_[prev].size += n->size;
        nodes_[prev].next = n->next;
        if (n->next != kNone) {
            nodes_[n->next].prev = prev;
        }
        return_node(index);
    }
}

std::uint64_t RangeAllocator::largest_free() const noexcept {
    std::uint64_t largest = 0;
    for (std::uint32_t i = head_; i != kNone; i = nodes_[i].next) {
        if (nodes_[i].free && nodes_[i].size > largest) {
            largest = nodes_[i].size;
        }
    }
    return largest;
}

bool RangeAllocator::check_invariants() const noexcept {
    std::uint64_t expect_offset = 0;
    std::uint64_t used = 0;
    std::uint32_t count = 0;
    std::uint32_t live = 0;
    std::uint32_t prev = kNone;
    bool prev_free = false;
    for (std::uint32_t i = head_; i != kNone; i = nodes_[i].next) {
        const Node& n = nodes_[i];
        if (!n.in_use || n.prev != prev || n.offset != expect_offset || n.size == 0 ||
            n.size % alignment_ != 0 || (n.free && prev_free)) {
            return false;
        }
        if (!n.free) {
            used += n.size;
            ++live;
        }
        expect_offset += n.size;
        prev_free = n.free;
        prev = i;
        if (++count > nodes_.size()) {
            return false;  // Cycle.
        }
    }
    return expect_offset == capacity_ && used == used_ && count == blocks_ && live == live_;
}

}  // namespace blackbox::runtime
