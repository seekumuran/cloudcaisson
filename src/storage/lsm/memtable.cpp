#include "blackbox/storage/lsm/memtable.hpp"

#include <cstring>
#include <new>

namespace blackbox::storage::lsm {

struct MemTable::Node {
    const std::byte* entry;  // encoded entry (see header)
    std::uint32_t key_offset;
    std::uint32_t key_size;
    std::uint32_t value_offset;
    std::uint32_t value_size;
    std::atomic<Node*>* next;  // `height` links, in the arena
    int height;

    [[nodiscard]] Bytes key() const noexcept { return Bytes(entry + key_offset, key_size); }
    [[nodiscard]] Bytes value() const noexcept { return Bytes(entry + value_offset, value_size); }
    [[nodiscard]] Node* link(int level) const noexcept { return next[level].load(std::memory_order_acquire); }
};

namespace {
constexpr std::size_t kBlockSize = 16 * 1024;
}

MemTable::MemTable() {
    auto* links = reinterpret_cast<std::atomic<Node*>*>(allocate(sizeof(std::atomic<Node*>) * kMaxHeight,
                                                                 alignof(std::atomic<Node*>)));
    for (int i = 0; i < kMaxHeight; ++i) {
        new (&links[i]) std::atomic<Node*>(nullptr);
    }
    head_ = new (allocate(sizeof(Node), alignof(Node))) Node{nullptr, 0, 0, 0, 0, links, kMaxHeight};
}

MemTable::~MemTable() = default;  // nodes and atomics are trivially destructible arena memory

std::byte* MemTable::allocate(std::size_t bytes, std::size_t align) {
    const auto misalignment = reinterpret_cast<std::uintptr_t>(cursor_) % align;
    const std::size_t padding = misalignment == 0 ? 0 : align - misalignment;
    if (bytes + padding > remaining_) {
        const std::size_t size = bytes > kBlockSize / 4 ? bytes : kBlockSize;
        blocks_.push_back(std::make_unique<std::byte[]>(size));
        if (size != kBlockSize) {
            arena_bytes_.fetch_add(size, std::memory_order_relaxed);
            return blocks_.back().get();  // a dedicated block; keep the current one
        }
        cursor_ = blocks_.back().get();
        remaining_ = size;
        return allocate(bytes, align);
    }
    std::byte* result = cursor_ + padding;
    cursor_ += padding + bytes;
    remaining_ -= padding + bytes;
    arena_bytes_.fetch_add(padding + bytes, std::memory_order_relaxed);  // bytes in use, not reserved
    return result;
}

int MemTable::random_height() noexcept {
    int height = 1;
    while (height < kMaxHeight) {
        rng_ ^= rng_ << 13;
        rng_ ^= rng_ >> 7;
        rng_ ^= rng_ << 17;
        if (rng_ % 4 != 0) {  // branching factor 4
            break;
        }
        ++height;
    }
    return height;
}

MemTable::Node* MemTable::find_greater_or_equal(Bytes key, Node** prev) const {
    Node* node = head_;
    for (int level = max_height_.load(std::memory_order_relaxed) - 1;; --level) {
        Node* next = node->link(level);
        if (next != nullptr && compare_internal_keys(next->key(), key) < 0) {
            node = next;  // keep moving right on this level
            ++level;
            continue;
        }
        if (prev != nullptr) {
            prev[level] = node;
        }
        if (level == 0) {
            return next;
        }
    }
}

void MemTable::add(SequenceNumber sequence, ValueType type, Bytes user_key, Bytes value) {
    std::vector<std::byte> encoded;
    encoded.reserve(user_key.size() + value.size() + kTrailerSize + 10);
    put_varint32(encoded, static_cast<std::uint32_t>(user_key.size() + kTrailerSize));
    const auto key_offset = static_cast<std::uint32_t>(encoded.size());
    append_internal_key(encoded, user_key, sequence, type);
    put_varint32(encoded, static_cast<std::uint32_t>(value.size()));
    const auto value_offset = static_cast<std::uint32_t>(encoded.size());
    encoded.insert(encoded.end(), value.begin(), value.end());

    std::byte* entry = allocate(encoded.size(), 1);
    std::memcpy(entry, encoded.data(), encoded.size());
    const int height = random_height();
    auto* links = reinterpret_cast<std::atomic<Node*>*>(
        allocate(sizeof(std::atomic<Node*>) * static_cast<std::size_t>(height), alignof(std::atomic<Node*>)));
    for (int i = 0; i < height; ++i) {
        new (&links[i]) std::atomic<Node*>(nullptr);
    }
    Node* node = new (allocate(sizeof(Node), alignof(Node)))
        Node{entry, key_offset, static_cast<std::uint32_t>(user_key.size() + kTrailerSize), value_offset,
             static_cast<std::uint32_t>(value.size()), links, height};

    Node* prev[kMaxHeight];
    static_cast<void>(find_greater_or_equal(node->key(), prev));
    const int current = max_height_.load(std::memory_order_relaxed);
    if (height > current) {
        for (int level = current; level < height; ++level) {
            prev[level] = head_;
        }
        // A reader that sees the new height early finds null links at the new levels, which
        // just means "move down"; that is still correct.
        max_height_.store(height, std::memory_order_relaxed);
    }
    for (int level = 0; level < height; ++level) {
        node->next[level].store(prev[level]->next[level].load(std::memory_order_relaxed), std::memory_order_relaxed);
        prev[level]->next[level].store(node, std::memory_order_release);  // publish
    }
    entries_.fetch_add(1, std::memory_order_relaxed);
}

MemTable::Lookup MemTable::get(Bytes user_key, SequenceNumber snapshot, std::vector<std::byte>& value) const {
    const auto target = lookup_key(user_key, snapshot);
    const Node* node = find_greater_or_equal(target, nullptr);
    if (node == nullptr || compare_user_keys(user_key_of(node->key()), user_key) != 0) {
        return Lookup::not_found;
    }
    if (type_of(node->key()) == ValueType::deletion) {
        return Lookup::deleted;
    }
    const Bytes stored = node->value();
    value.assign(stored.begin(), stored.end());
    return Lookup::found;
}

class MemTable::Iterator final : public InternalIterator {
public:
    explicit Iterator(const MemTable& table) : table_(table) {}

    [[nodiscard]] bool valid() const override { return node_ != nullptr; }
    void seek_to_first() override { node_ = table_.head_->link(0); }
    void seek(Bytes internal_key) override { node_ = table_.find_greater_or_equal(internal_key, nullptr); }
    void next() override { node_ = node_->link(0); }
    [[nodiscard]] Bytes key() const override { return node_->key(); }
    [[nodiscard]] Bytes value() const override { return node_->value(); }
    [[nodiscard]] std::error_code status() const override { return {}; }

private:
    const MemTable& table_;
    const Node* node_{nullptr};
};

std::unique_ptr<InternalIterator> MemTable::iterator() const { return std::make_unique<Iterator>(*this); }

}  // namespace blackbox::storage::lsm
