#pragma once

// LRU-K page replacement (O'Neil, O'Neil & Weikum, SIGMOD 1993).
//
// Each frame keeps the timestamps of its last K accesses. Its backward K-distance is
// now - (timestamp of its K-th most recent access), or +infinity with fewer than K accesses.
// evict() picks the evictable frame with the largest backward K-distance. Frames at
// +infinity go first, oldest *most recent* access first (plain LRU among them). This makes
// a one-pass scan evict its own pages, not the frequently used ones.
//
// Timestamps are a logical clock that ticks on every record_access(). Operations are
// O(log n). Not thread-safe: the buffer pool calls it under its own mutex.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <set>
#include <utility>
#include <vector>

namespace blackbox::storage {

using FrameId = std::uint32_t;

class LruKReplacer {
public:
    /// Throws std::invalid_argument if `k` is 0.
    LruKReplacer(std::size_t frame_count, std::size_t k);

    /// Records an access to `frame` at the next tick. Throws std::out_of_range for a bad id.
    void record_access(FrameId frame);
    /// Only evictable frames are eviction candidates. Frames start non-evictable.
    void set_evictable(FrameId frame, bool evictable);
    /// Removes and returns the victim, clearing its history, or nullopt if nothing is evictable.
    [[nodiscard]] std::optional<FrameId> evict();
    /// Clears a frame's history and evictable state (e.g. its page was deleted).
    void remove(FrameId frame);

    /// Number of evictable frames.
    [[nodiscard]] std::size_t size() const noexcept { return infinite_.size() + finite_.size(); }
    [[nodiscard]] std::size_t k() const noexcept { return k_; }
    [[nodiscard]] bool is_evictable(FrameId frame) const;
    /// Accesses recorded for `frame` since it was last evicted or removed (capped at K).
    [[nodiscard]] std::size_t history_size(FrameId frame) const;

private:
    struct Node {
        std::vector<std::uint64_t> history;  // ring of the last K timestamps
        std::size_t next{0};                 // ring write position
        std::size_t count{0};                // valid entries, <= K
        bool evictable{false};
    };
    using Key = std::pair<std::uint64_t, FrameId>;

    Node& node(FrameId frame);
    const Node& node(FrameId frame) const;
    /// The ordering key, and whether the frame sits in the +infinity set.
    [[nodiscard]] std::pair<Key, bool> key_of(FrameId frame) const;
    void unlink(FrameId frame);
    void link(FrameId frame);

    std::size_t k_;
    std::uint64_t clock_{0};
    std::vector<Node> nodes_;
    std::set<Key> infinite_;  // < K accesses, keyed by most recent access
    std::set<Key> finite_;    // K accesses, keyed by the K-th most recent access
};

}  // namespace blackbox::storage
