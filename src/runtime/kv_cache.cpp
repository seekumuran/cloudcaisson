#include "blackbox/runtime/kv_cache.hpp"

#include "blackbox/runtime/kernels.hpp"
#include "blackbox/runtime/thread_pool.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <stdexcept>
#include <string>

namespace blackbox::runtime {

namespace {

class KvCategory final : public std::error_category {
public:
    [[nodiscard]] const char* name() const noexcept override { return "bb-kv"; }
    [[nodiscard]] std::string message(int value) const override {
        switch (static_cast<KvErrc>(value)) {
            case KvErrc::out_of_blocks: return "KV cache out of blocks";
            case KvErrc::too_many_sequences: return "too many sequences";
            case KvErrc::invalid_sequence: return "invalid sequence";
            case KvErrc::context_full: return "sequence reached its maximum context";
        }
        return "unknown KV cache error";
    }
};

constexpr std::uint32_t kNoBlock = 0xFFFF'FFFFu;

}  // namespace

const std::error_category& kv_category() noexcept {
    static const KvCategory category;
    return category;
}

std::error_code make_error_code(KvErrc errc) noexcept { return {static_cast<int>(errc), kv_category()}; }

PagedKvCache::PagedKvCache(const KvCacheConfig& config) : config_(config) {
    if (config_.max_blocks_per_sequence == 0) {
        config_.max_blocks_per_sequence = config_.num_blocks;
    }
    if (config_.layers == 0 || config_.kv_heads == 0 || config_.head_dim == 0 || config_.block_tokens == 0 ||
        config_.num_blocks == 0 || config_.max_sequences == 0 || config_.num_blocks >= kNoBlock) {
        throw std::invalid_argument("PagedKvCache: every dimension must be non-zero");
    }
    layer_floats_ = std::size_t{config_.num_blocks} * config_.block_tokens * kv_dim();
    const std::size_t bytes = layer_floats_ * 2 * config_.layers * sizeof(float);
    // Committed but not pre-faulted: the resident footprint grows with the blocks in use.
    storage_ = PinnedRegion::reserve(bytes, PinPolicy::none, /*prefault=*/false);
    sequences_.resize(config_.max_sequences);
    tables_.assign(std::size_t{config_.max_sequences} * config_.max_blocks_per_sequence, kNoBlock);
    refs_.assign(config_.num_blocks, 0);
    free_.resize(config_.num_blocks);
    for (std::uint32_t i = 0; i < config_.num_blocks; ++i) {
        free_[i] = config_.num_blocks - 1 - i;  // Pop order 0, 1, 2, ...
    }
    free_count_ = config_.num_blocks;
}

std::uint64_t PagedKvCache::block_bytes() const noexcept {
    return std::uint64_t{config_.block_tokens} * kv_dim() * sizeof(float) * 2 * config_.layers;
}

float* PagedKvCache::keys(std::uint32_t layer) const noexcept {
    return static_cast<float*>(static_cast<void*>(storage_.data())) + std::size_t{layer} * 2 * layer_floats_;
}

float* PagedKvCache::values(std::uint32_t layer) const noexcept { return keys(layer) + layer_floats_; }

std::uint32_t PagedKvCache::take_block() noexcept {
    const std::uint32_t block = free_[--free_count_];
    refs_[block] = 1;
    return block;
}

void PagedKvCache::drop_block(std::uint32_t block) noexcept {
    if (--refs_[block] == 0) {
        free_[free_count_++] = block;
    }
}

bool PagedKvCache::valid(SeqId seq) const noexcept { return seq < sequences_.size() && sequences_[seq].live; }

std::uint32_t PagedKvCache::length(SeqId seq) const noexcept { return valid(seq) ? sequences_[seq].length : 0; }

std::span<const std::uint32_t> PagedKvCache::block_table(SeqId seq) const noexcept {
    if (!valid(seq)) {
        return {};
    }
    return {table(seq), sequences_[seq].blocks};
}

std::error_code PagedKvCache::create(SeqId& out) noexcept {
    for (SeqId i = 0; i < sequences_.size(); ++i) {
        if (!sequences_[i].live) {
            sequences_[i] = {true, 0, 0};
            out = i;
            return {};
        }
    }
    return KvErrc::too_many_sequences;
}

std::error_code PagedKvCache::fork(SeqId parent, SeqId& out) noexcept {
    if (!valid(parent)) {
        return KvErrc::invalid_sequence;
    }
    SeqId child = 0;
    if (const std::error_code ec = create(child)) {
        return ec;
    }
    const Sequence& p = sequences_[parent];
    std::uint32_t* dst = table(child);
    const std::uint32_t* src = table(parent);
    for (std::uint32_t i = 0; i < p.blocks; ++i) {
        dst[i] = src[i];
        ++refs_[src[i]];
    }
    sequences_[child] = {true, p.length, p.blocks};
    out = child;
    return {};
}

void PagedKvCache::release(SeqId seq) noexcept {
    if (!valid(seq)) {
        return;
    }
    Sequence& s = sequences_[seq];
    std::uint32_t* t = table(seq);
    for (std::uint32_t i = 0; i < s.blocks; ++i) {
        drop_block(t[i]);
        t[i] = kNoBlock;
    }
    s = {};
}

std::error_code PagedKvCache::append(SeqId seq, std::uint32_t count) noexcept {
    if (!valid(seq)) {
        return KvErrc::invalid_sequence;
    }
    Sequence& s = sequences_[seq];
    const std::uint64_t new_length = std::uint64_t{s.length} + count;
    if (new_length > max_context()) {
        return KvErrc::context_full;
    }
    const auto bt = config_.block_tokens;
    const auto needed_blocks = static_cast<std::uint32_t>((new_length + bt - 1) / bt);
    const std::uint32_t fresh = needed_blocks - s.blocks;
    std::uint32_t* t = table(seq);
    // Writing into a partially filled block someone else shares: copy it first.
    const bool copy_on_write = count != 0 && s.length % bt != 0 && refs_[t[s.blocks - 1]] > 1;
    if (fresh + (copy_on_write ? 1u : 0u) > free_count_) {
        return KvErrc::out_of_blocks;
    }
    if (copy_on_write) {
        const std::uint32_t shared = t[s.blocks - 1];
        const std::uint32_t copy = take_block();
        const std::size_t floats = std::size_t{s.length % bt} * kv_dim();
        for (std::uint32_t layer = 0; layer < config_.layers; ++layer) {
            std::memcpy(keys(layer) + offset(copy, 0), keys(layer) + offset(shared, 0), floats * sizeof(float));
            std::memcpy(values(layer) + offset(copy, 0), values(layer) + offset(shared, 0), floats * sizeof(float));
        }
        drop_block(shared);
        t[s.blocks - 1] = copy;
    }
    for (std::uint32_t i = 0; i < fresh; ++i) {
        t[s.blocks++] = take_block();
    }
    s.length = static_cast<std::uint32_t>(new_length);
    return {};
}

void PagedKvCache::truncate(SeqId seq, std::uint32_t length) noexcept {
    if (!valid(seq) || length >= sequences_[seq].length) {
        return;
    }
    Sequence& s = sequences_[seq];
    const std::uint32_t keep = (length + config_.block_tokens - 1) / config_.block_tokens;
    std::uint32_t* t = table(seq);
    while (s.blocks > keep) {
        --s.blocks;
        drop_block(t[s.blocks]);
        t[s.blocks] = kNoBlock;
    }
    s.length = length;
}

float* PagedKvCache::key(std::uint32_t layer, SeqId seq, std::uint32_t pos) noexcept {
    return keys(layer) + offset(table(seq)[pos / config_.block_tokens], pos % config_.block_tokens);
}

float* PagedKvCache::value(std::uint32_t layer, SeqId seq, std::uint32_t pos) noexcept {
    return values(layer) + offset(table(seq)[pos / config_.block_tokens], pos % config_.block_tokens);
}

const float* PagedKvCache::key(std::uint32_t layer, SeqId seq, std::uint32_t pos) const noexcept {
    return keys(layer) + offset(table(seq)[pos / config_.block_tokens], pos % config_.block_tokens);
}

const float* PagedKvCache::value(std::uint32_t layer, SeqId seq, std::uint32_t pos) const noexcept {
    return values(layer) + offset(table(seq)[pos / config_.block_tokens], pos % config_.block_tokens);
}

const float* PagedKvCache::key_block(std::uint32_t layer, std::uint32_t block) const noexcept {
    return keys(layer) + offset(block, 0);
}

const float* PagedKvCache::value_block(std::uint32_t layer, std::uint32_t block) const noexcept {
    return values(layer) + offset(block, 0);
}

bool PagedKvCache::check_invariants() const noexcept {
    std::vector<std::uint32_t> counted(config_.num_blocks, 0);  // Diagnostic only: allocates.
    for (SeqId s = 0; s < sequences_.size(); ++s) {
        const Sequence& seq = sequences_[s];
        if (!seq.live) {
            if (seq.blocks != 0 || seq.length != 0) {
                return false;
            }
            continue;
        }
        const std::uint32_t expect = (seq.length + config_.block_tokens - 1) / config_.block_tokens;
        if (seq.blocks != expect || seq.blocks > config_.max_blocks_per_sequence) {
            return false;
        }
        for (std::uint32_t i = 0; i < seq.blocks; ++i) {
            const std::uint32_t b = table(s)[i];
            if (b >= config_.num_blocks) {
                return false;
            }
            ++counted[b];
        }
    }
    std::uint32_t referenced = 0;
    for (std::uint32_t b = 0; b < config_.num_blocks; ++b) {
        if (counted[b] != refs_[b]) {
            return false;
        }
        if (refs_[b] != 0) {
            ++referenced;
        }
    }
    if (referenced + free_count_ != config_.num_blocks) {
        return false;
    }
    for (std::uint32_t i = 0; i < free_count_; ++i) {
        if (refs_[free_[i]] != 0) {
            return false;
        }
    }
    return true;
}

void paged_gqa_attention(const float* q, const PagedKvCache& cache, std::uint32_t layer, SeqId seq,
                         std::uint32_t context, std::uint32_t heads, float* out, float* scores,
                         ThreadPool* pool) noexcept {
    const KvCacheConfig& c = cache.config();
    const std::uint32_t hd = c.head_dim;
    const std::uint32_t kvd = cache.kv_dim();
    const std::uint32_t group = heads / c.kv_heads;
    const std::uint32_t bt = c.block_tokens;
    const std::span<const std::uint32_t> blocks = cache.block_table(seq);
    const float scale = 1.0f / std::sqrt(static_cast<float>(hd));
    const std::size_t stride = cache.max_context();
    parallel_for(pool, heads, 1, [&](std::size_t h0, std::size_t h1) {
        for (std::size_t h = h0; h < h1; ++h) {
            const std::size_t kvh = h / group;
            const float* qh = q + h * hd;
            float* sc = scores + h * stride;
            for (std::uint32_t t = 0; t < context;) {
                const std::uint32_t block = blocks[t / bt];
                const float* kb = cache.key_block(layer, block) + kvh * hd;
                const std::uint32_t end = std::min(context, (t / bt + 1) * bt);
                for (std::uint32_t slot = t % bt; t < end; ++t, ++slot) {
                    sc[t] = kernels::dot(qh, kb + std::size_t{slot} * kvd, hd) * scale;
                }
            }
            kernels::softmax(sc, context);
            float* oh = out + h * hd;
            std::memset(oh, 0, hd * sizeof(float));
            for (std::uint32_t t = 0; t < context;) {
                const std::uint32_t block = blocks[t / bt];
                const float* vb = cache.value_block(layer, block) + kvh * hd;
                const std::uint32_t end = std::min(context, (t / bt + 1) * bt);
                for (std::uint32_t slot = t % bt; t < end; ++t, ++slot) {
                    kernels::axpy(sc[t], vb + std::size_t{slot} * kvd, oh, hd);
                }
            }
        }
    });
}

}  // namespace blackbox::runtime
