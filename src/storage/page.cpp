#include "blackbox/storage/page.hpp"

#include <cstring>
#include <new>
#include <utility>

namespace blackbox::storage {

PageBuffer::PageBuffer()
    : data_(static_cast<std::byte*>(::operator new(kPageSize, std::align_val_t{kPageAlignment}))) {
    std::memset(data_, 0, kPageSize);
}

PageBuffer::~PageBuffer() {
    if (data_ != nullptr) {
        ::operator delete(data_, std::align_val_t{kPageAlignment});
    }
}

PageBuffer::PageBuffer(PageBuffer&& other) noexcept : data_(std::exchange(other.data_, nullptr)) {}

PageBuffer& PageBuffer::operator=(PageBuffer&& other) noexcept {
    if (this != &other) {
        if (data_ != nullptr) {
            ::operator delete(data_, std::align_val_t{kPageAlignment});
        }
        data_ = std::exchange(other.data_, nullptr);
    }
    return *this;
}

void PageBuffer::fill(std::byte value) noexcept { std::memset(data_, static_cast<int>(value), kPageSize); }

}  // namespace blackbox::storage
