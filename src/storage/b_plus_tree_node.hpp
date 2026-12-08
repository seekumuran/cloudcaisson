#pragma once

// Internal: typed view of a B+ tree node page (layout in b_plus_tree.hpp).

#include "blackbox/storage/page.hpp"

#include "checksum.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <type_traits>

namespace blackbox::storage::detail {

inline constexpr std::size_t kNodeHeader = 32;
inline constexpr std::byte kLeafKind{1};
inline constexpr std::byte kInternalKind{2};

[[nodiscard]] inline std::size_t node_capacity(std::size_t key_size) noexcept {
    return (kPageSize - kNodeHeader) / (key_size + 8);
}

[[nodiscard]] inline int compare_keys(std::span<const std::byte> a, std::span<const std::byte> b) noexcept {
    return std::memcmp(a.data(), b.data(), a.size());
}

/// `Byte` is std::byte (mutable view) or const std::byte (read-only view).
template <typename Byte>
class NodeView {
    static constexpr bool kMutable = !std::is_const_v<Byte>;

public:
    NodeView(Byte* data, std::size_t key_size) noexcept : data_(data), key_size_(key_size) {}

    [[nodiscard]] bool is_leaf() const noexcept { return data_[16] == kLeafKind; }
    [[nodiscard]] std::byte kind() const noexcept { return data_[16]; }
    [[nodiscard]] std::uint8_t level() const noexcept { return static_cast<std::uint8_t>(data_[17]); }
    [[nodiscard]] std::size_t size() const noexcept { return load_le16(bytes(18, 2)); }
    [[nodiscard]] PageId page_id() const noexcept { return load_le64(bytes(8, 8)); }
    [[nodiscard]] PageId next() const noexcept { return load_le64(bytes(24, 8)); }
    [[nodiscard]] std::size_t stored_key_size() const noexcept { return load_le16(bytes(20, 2)); }

    [[nodiscard]] std::span<const std::byte> key(std::size_t i) const noexcept { return bytes(offset(i), key_size_); }
    /// Leaf value or internal child.
    [[nodiscard]] std::uint64_t value(std::size_t i) const noexcept { return load_le64(bytes(offset(i) + key_size_, 8)); }

    /// Leaf: first index whose key is >= `key`.
    [[nodiscard]] std::size_t lower_bound(std::span<const std::byte> key) const noexcept {
        std::size_t lo = 0;
        std::size_t hi = size();
        while (lo < hi) {
            const std::size_t mid = lo + (hi - lo) / 2;
            if (compare_keys(this->key(mid), key) < 0) {
                lo = mid + 1;
            } else {
                hi = mid;
            }
        }
        return lo;
    }

    /// Internal: index of the child whose range holds `key`.
    [[nodiscard]] std::size_t child_slot(std::span<const std::byte> key) const noexcept {
        std::size_t lo = 1;  // key(0) is unused
        std::size_t hi = size();
        while (lo < hi) {  // first index in [1, size) whose key is > `key`
            const std::size_t mid = lo + (hi - lo) / 2;
            if (compare_keys(this->key(mid), key) <= 0) {
                lo = mid + 1;
            } else {
                hi = mid;
            }
        }
        return lo - 1;
    }

    [[nodiscard]] std::size_t find_child(PageId child) const noexcept {
        for (std::size_t i = 0; i < size(); ++i) {
            if (value(i) == child) {
                return i;
            }
        }
        return size();
    }

    // --- mutators -------------------------------------------------------------------------

    void init(PageId id, bool leaf, std::uint8_t level) noexcept
        requires kMutable
    {
        std::memset(data_, 0, kNodeHeader);
        store_le64(mut(8, 8), id);
        data_[16] = leaf ? kLeafKind : kInternalKind;
        data_[17] = static_cast<std::byte>(level);
        store_le16(mut(20, 2), static_cast<std::uint16_t>(key_size_));
        set_next(kInvalidPageId);
    }

    void set_size(std::size_t size) noexcept
        requires kMutable
    {
        store_le16(mut(18, 2), static_cast<std::uint16_t>(size));
    }
    void set_next(PageId next) noexcept
        requires kMutable
    {
        store_le64(mut(24, 8), next);
    }
    void set_key(std::size_t i, std::span<const std::byte> key) noexcept
        requires kMutable
    {
        std::memmove(data_ + offset(i), key.data(), key_size_);
    }
    void set_value(std::size_t i, std::uint64_t value) noexcept
        requires kMutable
    {
        store_le64(mut(offset(i) + key_size_, 8), value);
    }

    /// Inserts at `i`, shifting later entries right. `key` must not point into this page.
    void insert_entry(std::size_t i, std::span<const std::byte> key, std::uint64_t value) noexcept
        requires kMutable
    {
        const std::size_t n = size();
        std::memmove(data_ + offset(i + 1), data_ + offset(i), (n - i) * entry_size());
        if (key.empty()) {
            std::memset(data_ + offset(i), 0, key_size_);
        } else {
            set_key(i, key);
        }
        set_value(i, value);
        set_size(n + 1);
    }

    void remove_entry(std::size_t i) noexcept
        requires kMutable
    {
        const std::size_t n = size();
        std::memmove(data_ + offset(i), data_ + offset(i + 1), (n - i - 1) * entry_size());
        std::memset(data_ + offset(n - 1), 0, entry_size());
        set_size(n - 1);
    }

    /// Raw entry bytes [i, i + count) — for moving entries between nodes.
    [[nodiscard]] std::span<const std::byte> entries(std::size_t i, std::size_t count) const noexcept {
        return bytes(offset(i), count * entry_size());
    }

    /// Overwrites entries from `i` on with `raw` (whole entries) and sets the size to
    /// i + raw.size() / entry_size(). Stale bytes past the new end are zeroed.
    void assign_entries(std::size_t i, std::span<const std::byte> raw) noexcept
        requires kMutable
    {
        const std::size_t old_size = size();
        const std::size_t count = raw.size() / entry_size();
        if (!raw.empty()) {  // an empty span may have a null data(): memmove would be UB
            std::memmove(data_ + offset(i), raw.data(), raw.size());
        }
        const std::size_t new_size = i + count;
        if (old_size > new_size) {
            std::memset(data_ + offset(new_size), 0, (old_size - new_size) * entry_size());
        }
        set_size(new_size);
    }

    [[nodiscard]] std::size_t entry_size() const noexcept { return key_size_ + 8; }

private:
    [[nodiscard]] std::size_t offset(std::size_t i) const noexcept { return kNodeHeader + i * entry_size(); }
    [[nodiscard]] std::span<const std::byte> bytes(std::size_t at, std::size_t n) const noexcept {
        return std::span<const std::byte>(data_ + at, n);
    }
    [[nodiscard]] std::span<std::byte> mut(std::size_t at, std::size_t n) const noexcept
        requires kMutable
    {
        return std::span<std::byte>(data_ + at, n);
    }

    Byte* data_;
    std::size_t key_size_;
};

using Node = NodeView<std::byte>;
using ConstNode = NodeView<const std::byte>;

}  // namespace blackbox::storage::detail
