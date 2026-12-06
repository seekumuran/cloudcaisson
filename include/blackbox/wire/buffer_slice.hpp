#pragma once

#include <cstddef>
#include <memory>
#include <span>
#include <vector>

namespace blackbox::wire {

/// An immutable, reference-counted view of a byte range. Slicing never copies: every
/// sub-slice shares (and keeps alive) the same underlying storage, so a decoded payload
/// can outlive the decoder and the receive buffer it came from.
class BufferSlice {
public:
    BufferSlice() noexcept = default;

    /// Takes ownership of `storage` without copying.
    [[nodiscard]] static BufferSlice adopt(std::vector<std::byte> storage);
    /// Allocates new storage holding a copy of `bytes`.
    [[nodiscard]] static BufferSlice copy_of(std::span<const std::byte> bytes);

    [[nodiscard]] std::span<const std::byte> bytes() const noexcept;
    [[nodiscard]] const std::byte* data() const noexcept { return bytes().data(); }
    [[nodiscard]] std::size_t size() const noexcept { return length_; }
    [[nodiscard]] bool empty() const noexcept { return length_ == 0; }

    /// [offset, offset + length) of this slice, sharing storage. Throws std::out_of_range.
    [[nodiscard]] BufferSlice subslice(std::size_t offset, std::size_t length) const;
    /// [offset, size()) of this slice, sharing storage. Throws std::out_of_range.
    [[nodiscard]] BufferSlice subslice(std::size_t offset) const;

    /// True when both slices view the same underlying allocation.
    [[nodiscard]] bool shares_storage_with(const BufferSlice& other) const noexcept;
    /// Number of slices keeping the storage alive (0 for a default-constructed slice).
    [[nodiscard]] long use_count() const noexcept { return storage_.use_count(); }

private:
    BufferSlice(std::shared_ptr<const std::vector<std::byte>> storage, std::size_t offset, std::size_t length) noexcept
        : storage_(std::move(storage)), offset_(offset), length_(length) {}

    std::shared_ptr<const std::vector<std::byte>> storage_;
    std::size_t offset_{0};
    std::size_t length_{0};
};

}  // namespace blackbox::wire
