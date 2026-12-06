#pragma once

// MemTable: the in-memory write buffer, a skip list of internal keys.
//
// Concurrency: one writer at a time (the engine serialises writes) and any number of
// concurrent lock-free readers and iterators. A node is fully built before it is linked in,
// and each level's link is published with a release store and read with acquire loads, so
// a reader sees either the whole node or none of it. Nodes are never removed; memory comes
// from an arena that lives as long as the MemTable.
//
// Entry encoding in the arena: varint32 internal-key length, internal key, varint32 value
// length, value.

#include "blackbox/storage/lsm/format.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace blackbox::storage::lsm {

class MemTable {
public:
    MemTable();
    ~MemTable();
    MemTable(const MemTable&) = delete;
    MemTable& operator=(const MemTable&) = delete;

    /// Single writer only. (key, sequence) must be unique.
    void add(SequenceNumber sequence, ValueType type, Bytes user_key, Bytes value);

    enum class Lookup { not_found, found, deleted };
    /// The newest version of `user_key` with sequence <= `snapshot`.
    [[nodiscard]] Lookup get(Bytes user_key, SequenceNumber snapshot, std::vector<std::byte>& value) const;

    /// Arena bytes handed out (the flush trigger); excludes unused block tails.
    [[nodiscard]] std::size_t approximate_bytes() const noexcept { return arena_bytes_.load(std::memory_order_relaxed); }
    [[nodiscard]] std::size_t entries() const noexcept { return entries_.load(std::memory_order_relaxed); }

    /// Reader-safe iterator; the MemTable must outlive it.
    [[nodiscard]] std::unique_ptr<InternalIterator> iterator() const;

    struct Node;
    static constexpr int kMaxHeight = 12;

private:
    class Iterator;

    std::byte* allocate(std::size_t bytes, std::size_t align);
    [[nodiscard]] int random_height() noexcept;
    /// First node whose key is >= `key`; fills `prev` (if given) with the last node < key per level.
    [[nodiscard]] Node* find_greater_or_equal(Bytes key, Node** prev) const;

    // Arena (writer only).
    std::vector<std::unique_ptr<std::byte[]>> blocks_;
    std::byte* cursor_{nullptr};
    std::size_t remaining_{0};
    std::atomic<std::size_t> arena_bytes_{0};
    std::atomic<std::size_t> entries_{0};

    Node* head_;
    std::atomic<int> max_height_{1};
    std::uint64_t rng_{0x2545'F491'4F6C'DD1Du};
};

}  // namespace blackbox::storage::lsm
