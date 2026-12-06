#include "blackbox/wire/buffer_slice.hpp"

#include <stdexcept>
#include <string>
#include <utility>

namespace blackbox::wire {

BufferSlice BufferSlice::adopt(std::vector<std::byte> storage) {
    const std::size_t length = storage.size();
    return BufferSlice(std::make_shared<const std::vector<std::byte>>(std::move(storage)), 0, length);
}

BufferSlice BufferSlice::copy_of(std::span<const std::byte> bytes) {
    return adopt(std::vector<std::byte>(bytes.begin(), bytes.end()));
}

std::span<const std::byte> BufferSlice::bytes() const noexcept {
    if (!storage_) {
        return {};
    }
    return std::span<const std::byte>(*storage_).subspan(offset_, length_);
}

BufferSlice BufferSlice::subslice(std::size_t offset, std::size_t length) const {
    if (offset > length_ || length > length_ - offset) {
        throw std::out_of_range("BufferSlice::subslice(" + std::to_string(offset) + ", " + std::to_string(length) +
                                ") exceeds slice of size " + std::to_string(length_));
    }
    return BufferSlice(storage_, offset_ + offset, length);
}

BufferSlice BufferSlice::subslice(std::size_t offset) const {
    if (offset > length_) {
        throw std::out_of_range("BufferSlice::subslice(" + std::to_string(offset) + ") exceeds slice of size " +
                                std::to_string(length_));
    }
    return subslice(offset, length_ - offset);
}

bool BufferSlice::shares_storage_with(const BufferSlice& other) const noexcept {
    return storage_ != nullptr && storage_ == other.storage_;
}

}  // namespace blackbox::wire
