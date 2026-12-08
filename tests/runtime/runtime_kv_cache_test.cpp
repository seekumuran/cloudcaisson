// PagedKvCache: block accounting, all-or-nothing appends, prefix sharing with copy-on-write,
// truncate/release, and paged GQA attention against a contiguous reference on every ISA.

#include "blackbox/runtime/kernels.hpp"
#include "blackbox/runtime/kv_cache.hpp"
#include "blackbox/runtime/thread_pool.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <random>
#include <stdexcept>
#include <vector>

namespace {

using namespace blackbox::runtime;

double wide(float v) { return static_cast<double>(v); }

KvCacheConfig small_config() {
    KvCacheConfig c;
    c.layers = 2;
    c.kv_heads = 2;
    c.head_dim = 4;
    c.block_tokens = 4;
    c.num_blocks = 8;
    c.max_sequences = 4;
    c.max_blocks_per_sequence = 5;
    return c;
}

/// Writes a recognizable value into every K/V float of token `pos`.
void stamp(PagedKvCache& cache, SeqId seq, std::uint32_t pos, float tag) {
    for (std::uint32_t l = 0; l < cache.config().layers; ++l) {
        for (std::uint32_t i = 0; i < cache.kv_dim(); ++i) {
            cache.key(l, seq, pos)[i] = tag + static_cast<float>(l) * 1000 + static_cast<float>(i);
            cache.value(l, seq, pos)[i] = -(tag + static_cast<float>(l) * 1000 + static_cast<float>(i));
        }
    }
}

bool has_stamp(const PagedKvCache& cache, SeqId seq, std::uint32_t pos, float tag) {
    for (std::uint32_t l = 0; l < cache.config().layers; ++l) {
        for (std::uint32_t i = 0; i < cache.kv_dim(); ++i) {
            const float k = tag + static_cast<float>(l) * 1000 + static_cast<float>(i);
            if (cache.key(l, seq, pos)[i] != k || cache.value(l, seq, pos)[i] != -k) {
                return false;
            }
        }
    }
    return true;
}

TEST(RuntimeKvCache, AppendTakesBlocksOnlyWhenTheLastOneFills) {
    PagedKvCache cache(small_config());
    EXPECT_EQ(cache.block_bytes(), 4u * 8 * 4 * 2 * 2);
    EXPECT_EQ(cache.max_context(), 20u);
    SeqId s = 0;
    ASSERT_FALSE(cache.create(s));
    EXPECT_EQ(cache.blocks_in_use(), 0u);
    ASSERT_FALSE(cache.append(s, 1));
    EXPECT_EQ(cache.blocks_in_use(), 1u);
    ASSERT_FALSE(cache.append(s, 3));
    EXPECT_EQ(cache.blocks_in_use(), 1u);  // Exactly full, no new block yet.
    ASSERT_FALSE(cache.append(s, 1));
    EXPECT_EQ(cache.blocks_in_use(), 2u);
    EXPECT_EQ(cache.length(s), 5u);
    EXPECT_EQ(cache.used_bytes(), 2 * cache.block_bytes());
    for (std::uint32_t p = 0; p < 5; ++p) {
        stamp(cache, s, p, static_cast<float>(p) * 10);
    }
    for (std::uint32_t p = 0; p < 5; ++p) {
        EXPECT_TRUE(has_stamp(cache, s, p, static_cast<float>(p) * 10)) << p;
    }
    EXPECT_TRUE(cache.check_invariants());
}

TEST(RuntimeKvCache, FailuresAreAllOrNothing) {
    PagedKvCache cache(small_config());
    SeqId a = 0;
    SeqId b = 0;
    ASSERT_FALSE(cache.create(a));
    ASSERT_FALSE(cache.create(b));
    ASSERT_FALSE(cache.append(a, 20));  // 5 blocks: the per-sequence maximum.
    EXPECT_EQ(cache.append(a, 1), make_error_code(KvErrc::context_full));
    EXPECT_EQ(cache.length(a), 20u);
    ASSERT_FALSE(cache.append(b, 12));  // 3 more: the pool's 8 blocks are gone.
    EXPECT_EQ(cache.append(b, 1), make_error_code(KvErrc::out_of_blocks));
    EXPECT_EQ(cache.length(b), 12u);
    EXPECT_EQ(cache.free_blocks(), 0u);
    SeqId c = 0;
    SeqId d = 0;
    ASSERT_FALSE(cache.create(c));
    ASSERT_FALSE(cache.create(d));
    SeqId e = 0;
    EXPECT_EQ(cache.create(e), make_error_code(KvErrc::too_many_sequences));
    EXPECT_EQ(cache.append(99, 1), make_error_code(KvErrc::invalid_sequence));
    cache.release(a);
    EXPECT_EQ(cache.free_blocks(), 5u);
    EXPECT_EQ(cache.append(a, 1), make_error_code(KvErrc::invalid_sequence));
    EXPECT_TRUE(cache.check_invariants());
    EXPECT_THROW(PagedKvCache(KvCacheConfig{}), std::invalid_argument);
}

TEST(RuntimeKvCache, ForkSharesThePrefixAndCopiesOnWrite) {
    PagedKvCache cache(small_config());
    SeqId parent = 0;
    ASSERT_FALSE(cache.create(parent));
    ASSERT_FALSE(cache.append(parent, 6));  // One full block + half a block.
    for (std::uint32_t p = 0; p < 6; ++p) {
        stamp(cache, parent, p, static_cast<float>(p));
    }
    SeqId child = 0;
    ASSERT_FALSE(cache.fork(parent, child));
    EXPECT_EQ(cache.length(child), 6u);
    EXPECT_EQ(cache.blocks_in_use(), 2u);  // Shared, not copied.
    // Snapshot: block_table() is a live view, and release() rewrites it.
    const std::vector<std::uint32_t> pt(cache.block_table(parent).begin(), cache.block_table(parent).end());
    const auto ct = cache.block_table(child);
    EXPECT_EQ(ct[0], pt[0]);
    EXPECT_EQ(ct[1], pt[1]);
    EXPECT_EQ(cache.ref_count(pt[0]), 2u);

    // The child writes position 6: its half-full last block is shared, so it is copied first.
    ASSERT_FALSE(cache.append(child, 1));
    EXPECT_EQ(cache.blocks_in_use(), 3u);
    EXPECT_EQ(cache.block_table(child)[0], pt[0]);  // Full block still shared.
    EXPECT_NE(cache.block_table(child)[1], pt[1]);  // Partial block now private.
    EXPECT_EQ(cache.ref_count(pt[1]), 1u);
    stamp(cache, child, 6, 600);
    stamp(cache, child, 5, 500);  // Overwrite inside the private copy.
    for (std::uint32_t p = 0; p < 6; ++p) {
        EXPECT_TRUE(has_stamp(cache, parent, p, static_cast<float>(p))) << "parent changed at " << p;
    }
    for (std::uint32_t p = 0; p < 5; ++p) {
        EXPECT_TRUE(has_stamp(cache, child, p, static_cast<float>(p))) << "child lost prefix at " << p;
    }
    EXPECT_TRUE(has_stamp(cache, child, 5, 500));
    // The parent appending into its (now unshared) partial block needs no copy.
    ASSERT_FALSE(cache.append(parent, 1));
    EXPECT_EQ(cache.blocks_in_use(), 3u);

    // A fork at an exact block boundary shares everything and copies nothing on append.
    SeqId grand = 0;
    cache.truncate(child, 4);
    EXPECT_EQ(cache.blocks_in_use(), 2u);
    ASSERT_FALSE(cache.fork(child, grand));
    ASSERT_FALSE(cache.append(grand, 1));
    EXPECT_EQ(cache.block_table(grand)[0], pt[0]);
    EXPECT_EQ(cache.ref_count(pt[0]), 3u);
    EXPECT_TRUE(cache.check_invariants());

    cache.release(parent);
    cache.release(child);
    EXPECT_EQ(cache.ref_count(pt[0]), 1u);
    cache.release(grand);
    EXPECT_EQ(cache.blocks_in_use(), 0u);
    EXPECT_TRUE(cache.check_invariants());
}

TEST(RuntimeKvCache, CopyOnWriteNeedsAFreeBlock) {
    KvCacheConfig c = small_config();
    c.num_blocks = 2;
    PagedKvCache cache(c);
    SeqId a = 0;
    SeqId b = 0;
    ASSERT_FALSE(cache.create(a));
    ASSERT_FALSE(cache.append(a, 6));
    ASSERT_FALSE(cache.fork(a, b));
    EXPECT_EQ(cache.append(b, 1), make_error_code(KvErrc::out_of_blocks));
    EXPECT_EQ(cache.length(b), 6u);
    EXPECT_TRUE(cache.check_invariants());
}

// -------------------------------------------------------------------------------- attention

TEST(RuntimeKvCache, PagedGqaAttentionMatchesContiguousReference) {
    KvCacheConfig c;
    c.layers = 2;
    c.kv_heads = 2;
    c.head_dim = 16;
    c.block_tokens = 5;  // Deliberately not a power of two.
    c.num_blocks = 32;
    c.max_sequences = 2;
    PagedKvCache cache(c);
    const std::uint32_t heads = 8;  // 4 query heads per KV head.
    const std::uint32_t kvd = cache.kv_dim();
    std::mt19937 rng(38);
    std::uniform_real_distribution<float> dist(-1, 1);

    // Interleave two sequences so their blocks are not contiguous in the pool.
    SeqId s = 0;
    SeqId other = 0;
    ASSERT_FALSE(cache.create(s));
    ASSERT_FALSE(cache.create(other));
    std::vector<float> keys;
    std::vector<float> values;
    for (std::uint32_t p = 0; p < 23; ++p) {
        ASSERT_FALSE(cache.append(s, 1));
        ASSERT_FALSE(cache.append(other, 1));
        for (std::uint32_t i = 0; i < kvd; ++i) {
            keys.push_back(dist(rng));
            values.push_back(dist(rng));
            cache.key(1, s, p)[i] = keys.back();
            cache.value(1, s, p)[i] = values.back();
            cache.key(1, other, p)[i] = 99.0f;
            cache.value(1, other, p)[i] = 99.0f;
        }
    }
    std::vector<float> q(heads * c.head_dim);
    for (float& v : q) {
        v = dist(rng);
    }
    ThreadPool pool(3);
    std::vector<float> scores(heads * cache.max_context());
    for (const kernels::Isa isa : {kernels::Isa::scalar, kernels::best_isa()}) {
        const kernels::ScopedIsa scoped(isa);
        for (const std::uint32_t context : {1u, 5u, 6u, 23u}) {
            std::vector<float> out(heads * c.head_dim);
            paged_gqa_attention(q.data(), cache, 1, s, context, heads, out.data(), scores.data(), &pool);
            for (std::uint32_t h = 0; h < heads; ++h) {
                const std::uint32_t kvh = h / (heads / c.kv_heads);
                std::vector<double> w(context);
                double mx = -1e300;
                for (std::uint32_t t = 0; t < context; ++t) {
                    double d = 0;
                    for (std::uint32_t i = 0; i < c.head_dim; ++i) {
                        d += wide(q[h * c.head_dim + i]) * wide(keys[t * kvd + kvh * c.head_dim + i]);
                    }
                    w[t] = d / std::sqrt(static_cast<double>(c.head_dim));
                    mx = std::max(mx, w[t]);
                }
                double sum = 0;
                for (double& v : w) {
                    v = std::exp(v - mx);
                    sum += v;
                }
                for (std::uint32_t i = 0; i < c.head_dim; ++i) {
                    double expect = 0;
                    for (std::uint32_t t = 0; t < context; ++t) {
                        expect += w[t] / sum * wide(values[t * kvd + kvh * c.head_dim + i]);
                    }
                    ASSERT_NEAR(wide(out[h * c.head_dim + i]), expect, 1e-5)
                        << kernels::isa_name(isa) << " context " << context << " head " << h;
                }
            }
        }
    }
}

}  // namespace
