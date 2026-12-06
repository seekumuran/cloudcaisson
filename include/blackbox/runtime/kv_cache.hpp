#pragma once

// bb-runtime PagedKvCache: the attention key/value cache in fixed-size pages (PagedAttention).
//
// A contiguous cache must reserve max_context tokens per sequence up front, most of which a
// typical request never uses. Here the cache is a pool of physical *blocks*, each holding
// block_tokens tokens of K and V for every layer; a sequence owns a *block table* mapping its
// logical blocks to physical ones, and takes a new block only when its last one fills. Memory
// in use is therefore ceil(length / block_tokens) blocks per sequence — waste is under one block.
//
// Prefix sharing: fork() gives a child sequence the parent's block table and bumps each block's
// reference count, so a shared prompt is stored once. The first append that would write into a
// shared, partially filled last block copies it first (copy-on-write); full shared blocks are
// never written again and stay shared forever.
//
// Layout of the pool (F32): for layer l, physical block b, token slot t, the K vector of all KV
// heads lives at keys(l) + ((b * block_tokens + t) * kv_heads * head_dim), V likewise.
//
// Everything is preallocated by the constructor (one page-aligned region; fixed block tables,
// free list and reference counts); create/fork/append/truncate/release never allocate.

#include "blackbox/runtime/pinned_memory.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <system_error>
#include <vector>

namespace blackbox::runtime {

class ThreadPool;
namespace kernels {
class RopeTable;
}

enum class KvErrc {
    out_of_blocks = 1,      ///< The block pool is exhausted.
    too_many_sequences,
    invalid_sequence,
    context_full,           ///< The sequence reached max_blocks_per_sequence * block_tokens.
};
[[nodiscard]] const std::error_category& kv_category() noexcept;
[[nodiscard]] std::error_code make_error_code(KvErrc errc) noexcept;

struct KvCacheConfig {
    std::uint32_t layers = 0;
    std::uint32_t kv_heads = 0;
    std::uint32_t head_dim = 0;
    std::uint32_t block_tokens = 16;
    std::uint32_t num_blocks = 0;
    std::uint32_t max_sequences = 8;
    std::uint32_t max_blocks_per_sequence = 0;  ///< 0: num_blocks.
};

using SeqId = std::uint32_t;

class PagedKvCache {
public:
    /// Throws std::invalid_argument for a degenerate configuration, std::system_error if the
    /// pool cannot be reserved.
    explicit PagedKvCache(const KvCacheConfig& config);

    [[nodiscard]] std::error_code create(SeqId& out) noexcept;
    /// A new sequence sharing every block of `parent` (same length, same contents).
    [[nodiscard]] std::error_code fork(SeqId parent, SeqId& out) noexcept;
    /// Frees the sequence (blocks return to the pool when no other sequence shares them).
    void release(SeqId seq) noexcept;
    /// Grows the sequence by `count` token slots (positions length..length+count-1), taking
    /// blocks as needed. All or nothing: on failure nothing changes.
    [[nodiscard]] std::error_code append(SeqId seq, std::uint32_t count) noexcept;
    /// Shrinks the sequence to `length` tokens, returning whole unused blocks.
    void truncate(SeqId seq, std::uint32_t length) noexcept;

    [[nodiscard]] bool valid(SeqId seq) const noexcept;
    [[nodiscard]] std::uint32_t length(SeqId seq) const noexcept;
    /// A live view of the sequence's block table (invalidated by append/truncate/release).
    [[nodiscard]] std::span<const std::uint32_t> block_table(SeqId seq) const noexcept;

    /// K / V vectors (kv_heads * head_dim floats) of token `pos` of `seq` in `layer`.
    [[nodiscard]] float* key(std::uint32_t layer, SeqId seq, std::uint32_t pos) noexcept;
    [[nodiscard]] float* value(std::uint32_t layer, SeqId seq, std::uint32_t pos) noexcept;
    [[nodiscard]] const float* key(std::uint32_t layer, SeqId seq, std::uint32_t pos) const noexcept;
    [[nodiscard]] const float* value(std::uint32_t layer, SeqId seq, std::uint32_t pos) const noexcept;
    /// Start of a physical block's K / V storage in `layer` (block_tokens consecutive tokens).
    [[nodiscard]] const float* key_block(std::uint32_t layer, std::uint32_t block) const noexcept;
    [[nodiscard]] const float* value_block(std::uint32_t layer, std::uint32_t block) const noexcept;

    [[nodiscard]] const KvCacheConfig& config() const noexcept { return config_; }
    [[nodiscard]] std::uint32_t kv_dim() const noexcept { return config_.kv_heads * config_.head_dim; }
    [[nodiscard]] std::uint32_t max_context() const noexcept {
        return config_.max_blocks_per_sequence * config_.block_tokens;
    }
    [[nodiscard]] std::uint32_t blocks_in_use() const noexcept { return config_.num_blocks - free_count_; }
    [[nodiscard]] std::uint32_t free_blocks() const noexcept { return free_count_; }
    /// Sequences sharing `block` (0 for a free or out-of-range block).
    [[nodiscard]] std::uint32_t ref_count(std::uint32_t block) const noexcept {
        return block < refs_.size() ? refs_[block] : 0;
    }
    [[nodiscard]] std::uint64_t block_bytes() const noexcept;   ///< K + V, all layers.
    [[nodiscard]] std::uint64_t reserved_bytes() const noexcept { return storage_.size(); }
    [[nodiscard]] std::uint64_t used_bytes() const noexcept { return blocks_in_use() * block_bytes(); }
    /// Structural self-check (reference counts match block tables, free list is consistent).
    [[nodiscard]] bool check_invariants() const noexcept;

private:
    struct Sequence {
        bool live = false;
        std::uint32_t length = 0;
        std::uint32_t blocks = 0;
    };

    [[nodiscard]] std::uint32_t* table(SeqId seq) noexcept { return tables_.data() + std::size_t{seq} * config_.max_blocks_per_sequence; }
    [[nodiscard]] const std::uint32_t* table(SeqId seq) const noexcept {
        return tables_.data() + std::size_t{seq} * config_.max_blocks_per_sequence;
    }
    [[nodiscard]] float* keys(std::uint32_t layer) const noexcept;
    [[nodiscard]] float* values(std::uint32_t layer) const noexcept;
    [[nodiscard]] std::size_t offset(std::uint32_t block, std::uint32_t slot) const noexcept {
        return (std::size_t{block} * config_.block_tokens + slot) * kv_dim();
    }
    std::uint32_t take_block() noexcept;
    void drop_block(std::uint32_t block) noexcept;

    KvCacheConfig config_;
    PinnedRegion storage_;
    std::size_t layer_floats_ = 0;          ///< Floats of K (or V) per layer.
    std::vector<Sequence> sequences_;
    std::vector<std::uint32_t> tables_;
    std::vector<std::uint32_t> refs_;
    std::vector<std::uint32_t> free_;       ///< Stack of free block ids.
    std::uint32_t free_count_ = 0;
};

/// Grouped-query attention for one token against a sequence's paged cache.
///   q:      heads * head_dim (already rotated)
///   out:    heads * head_dim
///   scores: scratch, heads * cache.max_context() floats
/// Query head h attends with KV head h / (heads / kv_heads) over positions [0, context).
void paged_gqa_attention(const float* q, const PagedKvCache& cache, std::uint32_t layer, SeqId seq,
                         std::uint32_t context, std::uint32_t heads, float* out, float* scores,
                         ThreadPool* pool) noexcept;

}  // namespace blackbox::runtime

template <>
struct std::is_error_code_enum<blackbox::runtime::KvErrc> : std::true_type {};
