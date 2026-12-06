#include "blackbox/storage/b_plus_tree.hpp"

#include "blackbox/storage/storage_error.hpp"

#include "b_plus_tree_node.hpp"
#include "checksum.hpp"

#include <algorithm>
#include <cstring>
#include <optional>
#include <thread>
#include <utility>

namespace blackbox::storage {

using detail::compare_keys;
using detail::ConstNode;
using detail::Node;

namespace {

// Meta page layout ([0, 16) is the usual page LSN + page id).
constexpr std::array<std::byte, 8> kMetaMagic = {std::byte{'B'}, std::byte{'B'}, std::byte{'X'}, std::byte{'B'},
                                                 std::byte{'T'}, std::byte{'R'}, std::byte{'E'}, std::byte{'E'}};
constexpr std::size_t kMetaMagicAt = 16;
constexpr std::size_t kMetaRoot = 24;
constexpr std::size_t kMetaKeySize = 32;
constexpr std::size_t kMetaLeafMax = 34;
constexpr std::size_t kMetaInternalMax = 36;
constexpr std::size_t kMetaRootLevel = 38;
constexpr std::size_t kMaxKeySize = 1024;

std::size_t min_size(std::size_t max) noexcept { return (max + 1) / 2; }

ConstNode view(const ReadPageGuard& guard, std::size_t key_size) { return ConstNode(guard.data().data(), key_size); }
ConstNode view(const WritePageGuard& guard, std::size_t key_size) { return ConstNode(guard.data().data(), key_size); }
Node edit(WritePageGuard& guard, std::size_t key_size) { return Node(guard.mutable_data().data(), key_size); }

std::vector<std::byte> copy_key(std::span<const std::byte> key) { return {key.begin(), key.end()}; }

}  // namespace

std::array<std::byte, 8> encode_key_u64(std::uint64_t value) noexcept {
    std::array<std::byte, 8> key{};
    for (std::size_t i = 0; i < 8; ++i) {
        key[i] = static_cast<std::byte>((value >> (56 - 8 * i)) & 0xFFu);
    }
    return key;
}

std::uint64_t decode_key_u64(std::span<const std::byte> key) noexcept {
    std::uint64_t value = 0;
    for (std::size_t i = 0; i < 8; ++i) {
        value = (value << 8) | static_cast<std::uint64_t>(key[i]);
    }
    return value;
}

// ----------------------------------------------------------------------------------------------
// Create / open
// ----------------------------------------------------------------------------------------------

std::error_code BPlusTree::create(BufferPoolManager& pool, const BPlusTreeOptions& options, PageId& meta_page) {
    if (options.key_size == 0 || options.key_size > kMaxKeySize) {
        return StorageErrc::invalid_argument;
    }
    const std::size_t capacity = detail::node_capacity(options.key_size);
    const std::size_t leaf_max = options.leaf_max == 0 ? capacity : options.leaf_max;
    const std::size_t internal_max = options.internal_max == 0 ? capacity : options.internal_max;
    if (leaf_max < 3 || leaf_max > capacity || internal_max < 3 || internal_max > capacity) {
        return StorageErrc::invalid_argument;
    }

    PageId meta_id = kInvalidPageId;
    PageId root_id = kInvalidPageId;
    WritePageGuard meta;
    if (std::error_code ec = pool.new_page(meta_id, meta)) {
        return ec;
    }
    {
        WritePageGuard root;
        if (std::error_code ec = pool.new_page(root_id, root)) {
            meta.drop();
            static_cast<void>(pool.delete_page(meta_id));
            return ec;
        }
        edit(root, options.key_size).init(root_id, /*leaf=*/true, 0);
    }
    const PageSpan bytes = meta.mutable_data();
    detail::store_le64(bytes.subspan(8, 8), meta_id);
    std::copy(kMetaMagic.begin(), kMetaMagic.end(), bytes.begin() + kMetaMagicAt);
    detail::store_le64(bytes.subspan(kMetaRoot, 8), root_id);
    detail::store_le16(bytes.subspan(kMetaKeySize, 2), options.key_size);
    detail::store_le16(bytes.subspan(kMetaLeafMax, 2), static_cast<std::uint16_t>(leaf_max));
    detail::store_le16(bytes.subspan(kMetaInternalMax, 2), static_cast<std::uint16_t>(internal_max));
    bytes[kMetaRootLevel] = std::byte{0};
    meta_page = meta_id;
    return {};
}

std::error_code BPlusTree::open(BufferPoolManager& pool, PageId meta_page, std::unique_ptr<BPlusTree>& out) {
    ReadPageGuard meta;
    if (std::error_code ec = pool.fetch_read(meta_page, meta)) {
        return ec;
    }
    const ConstPageSpan bytes = meta.data();
    if (!std::equal(kMetaMagic.begin(), kMetaMagic.end(), bytes.begin() + kMetaMagicAt)) {
        return StorageErrc::page_corrupt;
    }
    const std::uint16_t key_size = detail::load_le16(bytes.subspan(kMetaKeySize, 2));
    const std::uint16_t leaf_max = detail::load_le16(bytes.subspan(kMetaLeafMax, 2));
    const std::uint16_t internal_max = detail::load_le16(bytes.subspan(kMetaInternalMax, 2));
    const std::size_t capacity = key_size == 0 ? 0 : detail::node_capacity(key_size);
    if (key_size == 0 || key_size > kMaxKeySize || leaf_max < 3 || leaf_max > capacity || internal_max < 3 ||
        internal_max > capacity) {
        return StorageErrc::page_corrupt;
    }
    out.reset(new BPlusTree(pool, meta_page, key_size, leaf_max, internal_max,
                            detail::load_le64(bytes.subspan(kMetaRoot, 8)),
                            static_cast<std::uint8_t>(bytes[kMetaRootLevel])));
    return {};
}

BPlusTree::BPlusTree(BufferPoolManager& pool, PageId meta, std::uint16_t key_size, std::uint16_t leaf_max,
                     std::uint16_t internal_max, PageId root, std::uint8_t root_level)
    : pool_(pool),
      meta_page_(meta),
      key_size_(key_size),
      leaf_max_(leaf_max),
      internal_max_(internal_max),
      root_(root),
      root_level_(root_level) {}

std::error_code BPlusTree::write_meta(WritePageGuard& meta) {
    const PageSpan bytes = meta.mutable_data();
    detail::store_le64(bytes.subspan(kMetaRoot, 8), root_);
    bytes[kMetaRootLevel] = static_cast<std::byte>(root_level_);
    return {};
}

std::error_code BPlusTree::check_key(std::span<const std::byte> key) const {
    return key.size() == key_size_ ? std::error_code{} : make_error_code(StorageErrc::invalid_argument);
}

std::uint64_t BPlusTree::pessimistic_passes() const noexcept {
    return pessimistic_passes_.load(std::memory_order_relaxed);
}

// ----------------------------------------------------------------------------------------------
// Lookups
// ----------------------------------------------------------------------------------------------

std::error_code BPlusTree::descend_read(std::span<const std::byte> key, bool leftmost, ReadPageGuard& leaf) {
    ReadPageGuard current;
    {
        std::shared_lock root(root_mutex_);
        if (std::error_code ec = pool_.fetch_read(root_, current)) {
            return ec;
        }
    }  // crab off the root mutex once the root page is latched
    for (;;) {
        const ConstNode node = view(current, key_size_);
        if (node.is_leaf()) {
            leaf = std::move(current);
            return {};
        }
        const PageId child = node.value(leftmost ? 0 : node.child_slot(key));
        ReadPageGuard next;
        if (std::error_code ec = pool_.fetch_read(child, next)) {
            return ec;
        }
        current = std::move(next);  // releases the parent only after the child is latched
    }
}

std::error_code BPlusTree::find(std::span<const std::byte> key, std::uint64_t& value) {
    if (std::error_code ec = check_key(key)) {
        return ec;
    }
    ReadPageGuard leaf;
    if (std::error_code ec = descend_read(key, false, leaf)) {
        return ec;
    }
    const ConstNode node = view(leaf, key_size_);
    const std::size_t i = node.lower_bound(key);
    if (i == node.size() || compare_keys(node.key(i), key) != 0) {
        return StorageErrc::key_not_found;
    }
    value = node.value(i);
    return {};
}

// ----------------------------------------------------------------------------------------------
// Modifications
// ----------------------------------------------------------------------------------------------

std::error_code BPlusTree::insert(std::span<const std::byte> key, std::uint64_t value) {
    if (std::error_code ec = check_key(key)) {
        return ec;
    }
    const std::error_code ec = optimistic(Op::insert, key, value);
    return ec == StorageErrc::would_block ? pessimistic(Op::insert, key, value) : ec;
}

std::error_code BPlusTree::erase(std::span<const std::byte> key) {
    if (std::error_code ec = check_key(key)) {
        return ec;
    }
    const std::error_code ec = optimistic(Op::erase, key, 0);
    return ec == StorageErrc::would_block ? pessimistic(Op::erase, key, 0) : ec;
}

std::error_code BPlusTree::optimistic(Op op, std::span<const std::byte> key, std::uint64_t value) {
    WritePageGuard leaf;
    bool leaf_is_root = false;
    {
        std::shared_lock root(root_mutex_);
        if (root_level_ == 0) {
            leaf_is_root = true;
            if (std::error_code ec = pool_.fetch_write(root_, leaf)) {
                return ec;
            }
        } else {
            ReadPageGuard current;
            if (std::error_code ec = pool_.fetch_read(root_, current)) {
                return ec;
            }
            root.unlock();
            for (;;) {
                const ConstNode node = view(current, key_size_);
                const PageId child = node.value(node.child_slot(key));
                if (node.level() == 1) {
                    if (std::error_code ec = pool_.fetch_write(child, leaf)) {
                        return ec;
                    }
                    break;  // `current` (the parent) is released on scope exit, after the leaf latch
                }
                ReadPageGuard next;
                if (std::error_code ec = pool_.fetch_read(child, next)) {
                    return ec;
                }
                current = std::move(next);
            }
        }
    }

    const ConstNode node = view(leaf, key_size_);
    const std::size_t i = node.lower_bound(key);
    const bool present = i < node.size() && compare_keys(node.key(i), key) == 0;
    if (op == Op::insert) {
        if (present) {
            return StorageErrc::duplicate_key;
        }
        if (node.size() >= leaf_max_) {
            return StorageErrc::would_block;  // would split
        }
        edit(leaf, key_size_).insert_entry(i, key, value);
        return {};
    }
    if (!present) {
        return StorageErrc::key_not_found;
    }
    if (!leaf_is_root && node.size() <= min_size(leaf_max_)) {
        return StorageErrc::would_block;  // would underflow
    }
    edit(leaf, key_size_).remove_entry(i);
    return {};
}

namespace {

/// Splits a full leaf while inserting (key, value) at `pos`; `right` is a fresh page.
std::vector<std::byte> split_leaf(Node left, Node right, std::size_t pos, std::span<const std::byte> key,
                                  std::uint64_t value) {
    const std::size_t n = left.size();
    const std::size_t es = left.entry_size();
    std::vector<std::byte> all((n + 1) * es);
    const auto before = left.entries(0, pos);
    const auto after = left.entries(pos, n - pos);
    std::copy(before.begin(), before.end(), all.begin());
    std::copy(key.begin(), key.end(), all.begin() + static_cast<std::ptrdiff_t>(pos * es));
    detail::store_le64(std::span(all).subspan(pos * es + key.size(), 8), value);
    std::copy(after.begin(), after.end(), all.begin() + static_cast<std::ptrdiff_t>((pos + 1) * es));

    const std::size_t left_count = (n + 1) / 2;
    left.assign_entries(0, std::span(all).first(left_count * es));
    right.assign_entries(0, std::span(all).subspan(left_count * es));
    right.set_next(left.next());
    left.set_next(right.page_id());
    return copy_key(right.key(0));
}

/// Splits a full internal node while inserting (key, child) at `pos`. Returns the separator
/// pushed up to the parent; `right` is a fresh page.
std::vector<std::byte> split_internal(Node left, Node right, std::size_t pos, std::span<const std::byte> key,
                                      std::uint64_t child) {
    const std::size_t n = left.size();
    const std::size_t es = left.entry_size();
    std::vector<std::byte> all((n + 1) * es);
    const auto before = left.entries(0, pos);
    const auto after = left.entries(pos, n - pos);
    std::copy(before.begin(), before.end(), all.begin());
    std::copy(key.begin(), key.end(), all.begin() + static_cast<std::ptrdiff_t>(pos * es));
    detail::store_le64(std::span(all).subspan(pos * es + key.size(), 8), child);
    std::copy(after.begin(), after.end(), all.begin() + static_cast<std::ptrdiff_t>((pos + 1) * es));

    const std::size_t left_count = (n + 1) / 2;
    std::vector<std::byte> separator(all.begin() + static_cast<std::ptrdiff_t>(left_count * es),
                                     all.begin() + static_cast<std::ptrdiff_t>(left_count * es + key.size()));
    left.assign_entries(0, std::span(all).first(left_count * es));
    right.assign_entries(0, std::span(all).subspan(left_count * es));
    std::vector<std::byte> unused(key.size(), std::byte{0});
    right.set_key(0, unused);
    return separator;
}

}  // namespace

std::error_code BPlusTree::pessimistic(Op op, std::span<const std::byte> key, std::uint64_t value) {
    pessimistic_passes_.fetch_add(1, std::memory_order_relaxed);
    std::unique_lock root(root_mutex_);
    const PageId start_root = root_;
    std::vector<WritePageGuard> path;

    // Exclusive crabbing: keep only the suffix of the path that may change.
    for (PageId page = start_root;;) {
        WritePageGuard guard;
        if (std::error_code ec = pool_.fetch_write(page, guard)) {
            return ec;
        }
        const ConstNode node = view(guard, key_size_);
        const std::size_t max = node.is_leaf() ? leaf_max_ : internal_max_;
        const bool is_root = page == start_root;
        bool safe = false;
        if (op == Op::insert) {
            safe = node.size() < max;
        } else if (is_root) {
            safe = node.is_leaf() || node.size() > 2;
        } else {
            safe = node.size() > min_size(max);
        }
        if (safe) {
            path.clear();
            if (root.owns_lock()) {
                root.unlock();
            }
        }
        const bool leaf = node.is_leaf();
        const PageId next = leaf ? kInvalidPageId : node.value(node.child_slot(key));
        path.push_back(std::move(guard));
        if (leaf) {
            break;
        }
        page = next;
    }

    WritePageGuard& leaf = path.back();
    const ConstNode leaf_view = view(leaf, key_size_);
    const std::size_t pos = leaf_view.lower_bound(key);
    const bool present = pos < leaf_view.size() && compare_keys(leaf_view.key(pos), key) == 0;

    if (op == Op::insert) {
        if (present) {
            return StorageErrc::duplicate_key;
        }
        if (leaf_view.size() < leaf_max_) {
            edit(leaf, key_size_).insert_entry(pos, key, value);
            return {};
        }
        // Every node in the path is full except possibly the first (the safe one). Allocate
        // all pages the split cascade needs before changing anything.
        const ConstNode top = view(path.front(), key_size_);
        const bool top_splits = top.size() >= (top.is_leaf() ? leaf_max_ : internal_max_);
        const std::size_t splits = path.size() - (top_splits ? 0 : 1);
        const std::size_t needed = splits + (top_splits ? 1 : 0);  // + a new root
        std::vector<std::pair<PageId, WritePageGuard>> fresh;
        WritePageGuard meta;
        const auto rollback = [&](std::error_code ec) {
            for (auto& [id, guard] : fresh) {
                guard.drop();
                static_cast<void>(pool_.delete_page(id));
            }
            return ec;
        };
        for (std::size_t i = 0; i < needed; ++i) {
            PageId id = kInvalidPageId;
            WritePageGuard guard;
            if (std::error_code ec = pool_.new_page(id, guard)) {
                return rollback(ec);
            }
            fresh.emplace_back(id, std::move(guard));
        }
        if (top_splits) {
            if (std::error_code ec = pool_.fetch_write(meta_page_, meta)) {
                return rollback(ec);
            }
        }

        std::size_t used = 0;
        std::size_t level = path.size() - 1;
        Node right = edit(fresh[used].second, key_size_);
        right.init(fresh[used].first, true, 0);
        ++used;
        std::vector<std::byte> separator = split_leaf(edit(leaf, key_size_), right, pos, key, value);
        PageId new_child = right.page_id();
        while (level > 0) {
            WritePageGuard& parent_guard = path[level - 1];
            const PageId child_id = view(path[level], key_size_).page_id();
            const ConstNode parent = view(parent_guard, key_size_);
            const std::size_t at = parent.find_child(child_id) + 1;
            if (parent.size() < internal_max_) {
                edit(parent_guard, key_size_).insert_entry(at, separator, new_child);
                return {};
            }
            Node sibling = edit(fresh[used].second, key_size_);
            sibling.init(fresh[used].first, false, parent.level());
            ++used;
            separator = split_internal(edit(parent_guard, key_size_), sibling, at, separator, new_child);
            new_child = sibling.page_id();
            --level;
        }
        // The root split: grow the tree by one level.
        const ConstNode old_root = view(path.front(), key_size_);
        Node new_root = edit(fresh[used].second, key_size_);
        new_root.init(fresh[used].first, false, static_cast<std::uint8_t>(old_root.level() + 1));
        new_root.insert_entry(0, {}, old_root.page_id());
        new_root.insert_entry(1, separator, new_child);
        root_ = new_root.page_id();
        root_level_ = static_cast<std::uint8_t>(old_root.level() + 1);
        return write_meta(meta);
    }

    // ------------------------------------------------------------------------------ erase
    if (!present) {
        return StorageErrc::key_not_found;
    }
    // Latch every sibling the rebalancing could need before changing anything. Siblings are
    // children of latched parents, so no other writer can reach them; scans only try-latch.
    std::vector<WritePageGuard> siblings(path.size());
    std::vector<bool> sibling_is_left(path.size(), false);
    for (std::size_t level = 1; level < path.size(); ++level) {
        const ConstNode parent = view(path[level - 1], key_size_);
        const std::size_t at = parent.find_child(view(path[level], key_size_).page_id());
        sibling_is_left[level] = at > 0;
        const PageId sibling = parent.value(at > 0 ? at - 1 : at + 1);
        if (std::error_code ec = pool_.fetch_write(sibling, siblings[level])) {
            return ec;
        }
    }
    WritePageGuard meta;
    // Only a root that was unsafe (so we still hold the root mutex) can end with one child.
    const bool root_may_collapse = root.owns_lock() && view(path.front(), key_size_).page_id() == start_root &&
                                   !view(path.front(), key_size_).is_leaf();
    if (root_may_collapse) {
        if (std::error_code ec = pool_.fetch_write(meta_page_, meta)) {
            return ec;
        }
    }

    edit(leaf, key_size_).remove_entry(pos);
    std::vector<PageId> to_delete;
    for (std::size_t level = path.size() - 1; level > 0; --level) {
        Node node = edit(path[level], key_size_);
        const std::size_t max = node.is_leaf() ? leaf_max_ : internal_max_;
        if (node.size() >= min_size(max)) {
            break;
        }
        Node parent = edit(path[level - 1], key_size_);
        Node sibling = edit(siblings[level], key_size_);
        const std::size_t at = parent.find_child(node.page_id());
        // Normalise to (left, right) with `separator_at` = parent index of `right`.
        const bool left_is_sibling = sibling_is_left[level];
        Node left = left_is_sibling ? sibling : node;
        Node right = left_is_sibling ? node : sibling;
        const std::size_t separator_at = left_is_sibling ? at : at + 1;

        if (left.size() + right.size() <= max) {
            // Merge right into left.
            if (left.is_leaf()) {
                const auto moved = copy_key(right.entries(0, right.size()));
                left.assign_entries(left.size(), moved);
                left.set_next(right.next());
            } else {
                const auto separator = copy_key(parent.key(separator_at));
                left.insert_entry(left.size(), separator, right.value(0));
                const auto moved = copy_key(right.entries(1, right.size() - 1));
                left.assign_entries(left.size(), moved);
            }
            right.set_size(0);
            parent.remove_entry(separator_at);
            to_delete.push_back(right.page_id());
            continue;  // the parent lost a child: check it next
        }
        // Redistribute one entry into the underfull node.
        if (left.is_leaf()) {
            if (left_is_sibling) {
                const auto k = copy_key(left.key(left.size() - 1));
                node.insert_entry(0, k, left.value(left.size() - 1));
                left.remove_entry(left.size() - 1);
                parent.set_key(separator_at, copy_key(node.key(0)));
            } else {
                const auto k = copy_key(right.key(0));
                node.insert_entry(node.size(), k, right.value(0));
                right.remove_entry(0);
                parent.set_key(separator_at, copy_key(right.key(0)));
            }
        } else if (left_is_sibling) {
            // Rotate right: left's last child becomes node's first; separators rotate.
            const auto down = copy_key(parent.key(separator_at));
            const auto up = copy_key(left.key(left.size() - 1));
            node.insert_entry(0, {}, left.value(left.size() - 1));
            node.set_key(1, down);
            left.remove_entry(left.size() - 1);
            parent.set_key(separator_at, up);
        } else {
            // Rotate left: right's first child becomes node's last.
            const auto down = copy_key(parent.key(separator_at));
            const auto up = copy_key(right.key(1));
            node.insert_entry(node.size(), down, right.value(0));
            right.remove_entry(0);
            parent.set_key(separator_at, up);
            right.set_key(0, std::vector<std::byte>(key_size_, std::byte{0}));
        }
        break;
    }
    if (root_may_collapse && view(path.front(), key_size_).size() == 1) {
        // The root has a single child left: that child becomes the root.
        const ConstNode old_root = view(path.front(), key_size_);
        root_ = old_root.value(0);
        root_level_ = static_cast<std::uint8_t>(old_root.level() - 1);
        to_delete.push_back(old_root.page_id());
        static_cast<void>(write_meta(meta));
    }
    meta.drop();
    siblings.clear();
    path.clear();
    if (root.owns_lock()) {
        root.unlock();
    }
    delete_pages(to_delete);
    return {};
}

void BPlusTree::delete_pages(const std::vector<PageId>& pages) {
    for (const PageId page : pages) {
        // Unreachable now; a scanner's try-latch may hold a transient pin, so retry briefly.
        for (int attempt = 0; attempt < 100'000; ++attempt) {
            if (pool_.delete_page(page) != StorageErrc::page_pinned) {
                break;
            }
            std::this_thread::yield();
        }
    }
}

// ----------------------------------------------------------------------------------------------
// Iteration
// ----------------------------------------------------------------------------------------------

std::span<const std::byte> BPlusTreeIterator::key() const noexcept {
    return view(leaf_, tree_->key_size_).key(index_);
}

std::uint64_t BPlusTreeIterator::value() const noexcept { return view(leaf_, tree_->key_size_).value(index_); }

std::error_code BPlusTreeIterator::settle(std::span<const std::byte> bound, bool strict, bool leftmost) {
    const std::vector<std::byte> start(bound.begin(), bound.end());  // `bound` may alias bound_
    for (;;) {
        ReadPageGuard leaf;
        if (std::error_code ec = tree_->descend_read(start, leftmost, leaf)) {
            return ec;
        }
        std::size_t i = 0;
        if (!leftmost) {
            const ConstNode node = view(leaf, tree_->key_size_);
            i = node.lower_bound(start);
            if (strict && i < node.size() && compare_keys(node.key(i), start) == 0) {
                ++i;
            }
        }
        bool busy = false;
        while (i >= view(leaf, tree_->key_size_).size()) {
            const PageId next = view(leaf, tree_->key_size_).next();
            if (next == kInvalidPageId) {
                leaf_.drop();
                return {};  // end
            }
            ReadPageGuard following;
            const std::error_code ec = tree_->pool_.try_fetch_read(next, following);
            if (ec == StorageErrc::would_block) {
                busy = true;
                break;
            }
            if (ec) {
                return ec;
            }
            leaf = std::move(following);  // hand over hand, left to right
            i = 0;
        }
        if (busy) {
            leaf.drop();
            std::this_thread::yield();
            continue;  // re-descend from the bound
        }
        leaf_ = std::move(leaf);
        index_ = static_cast<std::uint16_t>(i);
        return {};
    }
}

std::error_code BPlusTreeIterator::next() {
    if (!valid()) {
        return {};
    }
    const ConstNode node = view(leaf_, tree_->key_size_);
    bound_.assign(node.key(index_).begin(), node.key(index_).end());
    if (index_ + 1u < node.size()) {
        ++index_;
        return {};
    }
    const PageId next_leaf = node.next();
    if (next_leaf == kInvalidPageId) {
        leaf_.drop();
        return {};
    }
    ReadPageGuard following;
    const std::error_code ec = tree_->pool_.try_fetch_read(next_leaf, following);
    if (!ec && view(following, tree_->key_size_).size() > 0) {
        leaf_ = std::move(following);
        index_ = 0;
        return {};
    }
    if (ec && ec != StorageErrc::would_block) {
        leaf_.drop();
        return ec;
    }
    following.drop();
    leaf_.drop();
    const std::error_code settled = settle(bound_, /*strict=*/true, /*leftmost=*/false);
    if (settled) {
        leaf_.drop();
    }
    return settled;
}

std::error_code BPlusTree::seek(std::span<const std::byte> key, BPlusTreeIterator& out) {
    if (std::error_code ec = check_key(key)) {
        return ec;
    }
    out.reset();
    out.tree_ = this;
    return out.settle(key, /*strict=*/false, /*leftmost=*/false);
}

std::error_code BPlusTree::begin(BPlusTreeIterator& out) {
    out.reset();
    out.tree_ = this;
    const std::vector<std::byte> any(key_size_, std::byte{0});
    return out.settle(any, /*strict=*/false, /*leftmost=*/true);
}

std::error_code BPlusTree::scan(std::span<const std::byte> from, std::span<const std::byte> to,
                                const std::function<bool(std::span<const std::byte>, std::uint64_t)>& visit) {
    if (std::error_code ec = check_key(to)) {
        return ec;
    }
    BPlusTreeIterator it;
    if (std::error_code ec = seek(from, it)) {
        return ec;
    }
    while (it.valid() && compare_keys(it.key(), to) <= 0) {
        if (!visit(it.key(), it.value())) {
            break;
        }
        if (std::error_code ec = it.next()) {
            return ec;
        }
    }
    return {};
}

// ----------------------------------------------------------------------------------------------
// Validation
// ----------------------------------------------------------------------------------------------

std::error_code BPlusTree::validate(BPlusTreeStats& stats) {
    stats = BPlusTreeStats{};
    const std::error_code corrupt = StorageErrc::page_corrupt;
    std::vector<PageId> leaves;
    std::optional<std::size_t> leaf_depth;

    struct Frame {
        PageId page;
        std::size_t depth;
        std::optional<std::vector<std::byte>> low;   // inclusive
        std::optional<std::vector<std::byte>> high;  // exclusive
        int expected_level;
    };
    std::vector<Frame> stack{{root_, 1, std::nullopt, std::nullopt, root_level_}};
    while (!stack.empty()) {
        const Frame frame = std::move(stack.back());
        stack.pop_back();
        ReadPageGuard guard;
        if (std::error_code ec = pool_.fetch_read(frame.page, guard)) {
            return ec;
        }
        const ConstNode node = view(guard, key_size_);
        const bool is_root = frame.page == root_;
        if (node.page_id() != frame.page || node.stored_key_size() != key_size_ ||
            node.level() != frame.expected_level ||
            (node.kind() != detail::kLeafKind && node.kind() != detail::kInternalKind)) {
            return corrupt;
        }
        const std::size_t max = node.is_leaf() ? leaf_max_ : internal_max_;
        const std::size_t min = is_root ? (node.is_leaf() ? 0 : 2) : min_size(max);
        if (node.size() > max || node.size() < min) {
            return corrupt;
        }
        const std::size_t first_key = node.is_leaf() ? 0 : 1;
        for (std::size_t i = first_key; i < node.size(); ++i) {
            if (i > first_key && compare_keys(node.key(i - 1), node.key(i)) >= 0) {
                return corrupt;
            }
            if ((frame.low && compare_keys(node.key(i), *frame.low) < 0) ||
                (frame.high && compare_keys(node.key(i), *frame.high) >= 0)) {
                return corrupt;
            }
        }
        if (node.is_leaf()) {
            if (leaf_depth && *leaf_depth != frame.depth) {
                return corrupt;
            }
            leaf_depth = frame.depth;
            leaves.push_back(frame.page);
            ++stats.leaves;
            stats.entries += node.size();
            continue;
        }
        ++stats.internal_nodes;
        // Push children right to left so leaves are visited (and collected) left to right.
        for (std::size_t i = node.size(); i-- > 0;) {
            Frame child{node.value(i), frame.depth + 1, frame.low, frame.high, node.level() - 1};
            if (i > 0) {
                child.low = copy_key(node.key(i));
            }
            if (i + 1 < node.size()) {
                child.high = copy_key(node.key(i + 1));
            }
            stack.push_back(std::move(child));
        }
    }
    stats.height = static_cast<std::uint32_t>(leaf_depth.value_or(0));

    // The leaf chain must visit exactly the leaves of the in-order traversal.
    for (std::size_t i = 0; i < leaves.size(); ++i) {
        ReadPageGuard guard;
        if (std::error_code ec = pool_.fetch_read(leaves[i], guard)) {
            return ec;
        }
        const PageId expected = i + 1 < leaves.size() ? leaves[i + 1] : kInvalidPageId;
        if (view(guard, key_size_).next() != expected) {
            return corrupt;
        }
    }
    return {};
}

}  // namespace blackbox::storage
