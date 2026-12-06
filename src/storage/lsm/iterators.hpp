#pragma once

// Internal: iterators that combine sources.
//   MergingIterator — k-way merge of children in internal-key order (linear selection; the
//                     child count is small: memtables + level-0 tables + one per level).
//   LevelIterator   — concatenation of a level's sorted, non-overlapping tables, opening one
//                     table iterator at a time.

#include "blackbox/storage/lsm/format.hpp"
#include "blackbox/storage/lsm/sstable.hpp"

#include <memory>
#include <vector>

namespace blackbox::storage::lsm::detail {

class MergingIterator final : public InternalIterator {
public:
    explicit MergingIterator(std::vector<std::unique_ptr<InternalIterator>> children)
        : children_(std::move(children)) {}

    [[nodiscard]] bool valid() const override { return current_ != nullptr; }
    void seek_to_first() override {
        for (auto& child : children_) {
            child->seek_to_first();
        }
        pick();
    }
    void seek(Bytes target) override {
        for (auto& child : children_) {
            child->seek(target);
        }
        pick();
    }
    void next() override {
        current_->next();
        pick();
    }
    [[nodiscard]] Bytes key() const override { return current_->key(); }
    [[nodiscard]] Bytes value() const override { return current_->value(); }
    [[nodiscard]] std::error_code status() const override {
        for (const auto& child : children_) {
            if (std::error_code ec = child->status()) {
                return ec;
            }
        }
        return {};
    }

private:
    void pick() {
        current_ = nullptr;
        for (auto& child : children_) {
            if (child->valid() && (current_ == nullptr || compare_internal_keys(child->key(), current_->key()) < 0)) {
                current_ = child.get();
            }
        }
    }

    std::vector<std::unique_ptr<InternalIterator>> children_;
    InternalIterator* current_{nullptr};
};

/// A table plus whatever keeps it alive (the engine's ref-counted file handle).
struct LevelFile {
    std::shared_ptr<const void> owner;
    const TableReader* reader;
    std::vector<std::byte> largest;  // internal key
};

class LevelIterator final : public InternalIterator {
public:
    explicit LevelIterator(std::vector<LevelFile> files) : files_(std::move(files)) {}

    [[nodiscard]] bool valid() const override { return current_ != nullptr && current_->valid(); }
    void seek_to_first() override { open(0, nullptr); }
    void seek(Bytes target) override {
        std::size_t lo = 0;
        std::size_t hi = files_.size();
        while (lo < hi) {  // first file whose largest key >= target
            const std::size_t mid = lo + (hi - lo) / 2;
            if (compare_internal_keys(files_[mid].largest, target) < 0) {
                lo = mid + 1;
            } else {
                hi = mid;
            }
        }
        open(lo, &target);
    }
    void next() override {
        current_->next();
        if (!current_->valid() && !current_->status()) {
            open(index_ + 1, nullptr);
        }
    }
    [[nodiscard]] Bytes key() const override { return current_->key(); }
    [[nodiscard]] Bytes value() const override { return current_->value(); }
    [[nodiscard]] std::error_code status() const override {
        return current_ != nullptr ? current_->status() : std::error_code{};
    }

private:
    void open(std::size_t index, const Bytes* target) {
        for (index_ = index; index_ < files_.size(); ++index_) {
            current_ = files_[index_].reader->iterator();
            if (target != nullptr) {
                current_->seek(*target);
                target = nullptr;
            } else {
                current_->seek_to_first();
            }
            if (current_->valid() || current_->status()) {
                return;
            }
        }
        current_.reset();
    }

    std::vector<LevelFile> files_;
    std::size_t index_{0};
    std::unique_ptr<InternalIterator> current_;
};

}  // namespace blackbox::storage::lsm::detail
