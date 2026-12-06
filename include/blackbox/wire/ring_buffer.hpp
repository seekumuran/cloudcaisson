#pragma once

#include <cstddef>
#include <stdexcept>
#include <utility>
#include <vector>

namespace blackbox::wire {

/// FIFO circular buffer over contiguous storage. try_push() respects the fixed capacity;
/// push() doubles the capacity when full, for callers whose occupancy is already bounded
/// by another mechanism (connection inboxes are bounded by flow-control credit).
/// T must be default-constructible and movable.
template <typename T>
class RingBuffer {
public:
    explicit RingBuffer(std::size_t capacity = 16) : slots_(capacity == 0 ? 1 : capacity) {}

    [[nodiscard]] std::size_t size() const noexcept { return size_; }
    [[nodiscard]] std::size_t capacity() const noexcept { return slots_.size(); }
    [[nodiscard]] bool empty() const noexcept { return size_ == 0; }
    [[nodiscard]] bool full() const noexcept { return size_ == slots_.size(); }

    /// Appends `value` if there is room; returns false (leaving the buffer unchanged) when full.
    bool try_push(T value) {
        if (full()) {
            return false;
        }
        slots_[index(size_)] = std::move(value);
        ++size_;
        return true;
    }

    /// Appends `value`, doubling the capacity first when full.
    void push(T value) {
        if (full()) {
            grow();
        }
        slots_[index(size_)] = std::move(value);
        ++size_;
    }

    [[nodiscard]] T& front() {
        require_element();
        return slots_[head_];
    }
    [[nodiscard]] const T& front() const {
        require_element();
        return slots_[head_];
    }

    /// Element `position` from the front (0 = front).
    [[nodiscard]] const T& at(std::size_t position) const {
        if (position >= size_) {
            throw std::out_of_range("RingBuffer::at: position out of range");
        }
        return slots_[index(position)];
    }

    /// Removes and returns the front element. Throws std::out_of_range when empty.
    T pop() {
        require_element();
        T value = std::move(slots_[head_]);
        slots_[head_] = T{};  // release resources held by the moved-from slot
        head_ = (head_ + 1) % slots_.size();
        --size_;
        return value;
    }

    void clear() {
        while (!empty()) {
            pop();
        }
        head_ = 0;
    }

private:
    [[nodiscard]] std::size_t index(std::size_t position) const noexcept { return (head_ + position) % slots_.size(); }

    void require_element() const {
        if (size_ == 0) {
            throw std::out_of_range("RingBuffer is empty");
        }
    }

    void grow() {
        std::vector<T> larger(slots_.size() * 2);
        for (std::size_t i = 0; i < size_; ++i) {
            larger[i] = std::move(slots_[index(i)]);
        }
        slots_ = std::move(larger);
        head_ = 0;
    }

    std::vector<T> slots_;
    std::size_t head_{0};
    std::size_t size_{0};
};

}  // namespace blackbox::wire
