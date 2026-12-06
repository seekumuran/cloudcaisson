#include "blackbox/storage/lru_k_replacer.hpp"

#include <stdexcept>

namespace blackbox::storage {

LruKReplacer::LruKReplacer(std::size_t frame_count, std::size_t k) : k_(k) {
    if (k == 0) {
        throw std::invalid_argument("LruKReplacer: k must be at least 1");
    }
    nodes_.resize(frame_count);
    for (Node& n : nodes_) {
        n.history.assign(k, 0);
    }
}

LruKReplacer::Node& LruKReplacer::node(FrameId frame) {
    if (frame >= nodes_.size()) {
        throw std::out_of_range("LruKReplacer: frame id out of range");
    }
    return nodes_[frame];
}

const LruKReplacer::Node& LruKReplacer::node(FrameId frame) const {
    if (frame >= nodes_.size()) {
        throw std::out_of_range("LruKReplacer: frame id out of range");
    }
    return nodes_[frame];
}

std::pair<LruKReplacer::Key, bool> LruKReplacer::key_of(FrameId frame) const {
    const Node& n = nodes_[frame];
    if (n.count < k_) {
        // Most recent access: the entry just before the write position.
        const std::size_t last = (n.next + k_ - 1) % k_;
        return {Key{n.count == 0 ? 0 : n.history[last], frame}, true};
    }
    // With a full ring, the write position holds the oldest = K-th most recent access.
    return {Key{n.history[n.next], frame}, false};
}

void LruKReplacer::unlink(FrameId frame) {
    if (!nodes_[frame].evictable) {
        return;
    }
    const auto [key, infinite] = key_of(frame);
    (infinite ? infinite_ : finite_).erase(key);
}

void LruKReplacer::link(FrameId frame) {
    if (!nodes_[frame].evictable) {
        return;
    }
    const auto [key, infinite] = key_of(frame);
    (infinite ? infinite_ : finite_).insert(key);
}

void LruKReplacer::record_access(FrameId frame) {
    Node& n = node(frame);
    unlink(frame);
    n.history[n.next] = ++clock_;
    n.next = (n.next + 1) % k_;
    if (n.count < k_) {
        ++n.count;
    }
    link(frame);
}

void LruKReplacer::set_evictable(FrameId frame, bool evictable) {
    Node& n = node(frame);
    if (n.evictable == evictable) {
        return;
    }
    if (evictable) {
        n.evictable = true;
        link(frame);
    } else {
        unlink(frame);
        n.evictable = false;
    }
}

std::optional<FrameId> LruKReplacer::evict() {
    std::set<Key>& from = !infinite_.empty() ? infinite_ : finite_;
    if (from.empty()) {
        return std::nullopt;
    }
    const FrameId victim = from.begin()->second;
    from.erase(from.begin());
    Node& n = nodes_[victim];
    n.evictable = false;
    n.count = 0;
    n.next = 0;
    return victim;
}

void LruKReplacer::remove(FrameId frame) {
    Node& n = node(frame);
    unlink(frame);
    n.evictable = false;
    n.count = 0;
    n.next = 0;
}

bool LruKReplacer::is_evictable(FrameId frame) const { return node(frame).evictable; }

std::size_t LruKReplacer::history_size(FrameId frame) const { return node(frame).count; }

}  // namespace blackbox::storage
