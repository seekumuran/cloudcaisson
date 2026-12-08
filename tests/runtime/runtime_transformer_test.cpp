// The transformer end to end on small synthetic checkpoints: the SIMD + paged-cache engine
// against the independent naive sequential model (F32, BF16, F16 weights), streamed weights
// against resident weights (bit-identical), batched prefill against token-by-token decode,
// greedy generation, prefix forking, chunking, and error rollback.

#include "blackbox/runtime/naive_model.hpp"
#include "blackbox/runtime/thread_pool.hpp"
#include "blackbox/runtime/transformer.hpp"

#include "runtime_test_util.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace {

using namespace blackbox::runtime;
using bbrt_test::ScratchDir;

ModelConfig tiny() {
    ModelConfig c;
    c.vocab = 97;
    c.dim = 48;
    c.layers = 3;
    c.heads = 6;
    c.kv_heads = 2;  // GQA: 3 query heads per KV head.
    c.ffn = 100;     // Not a multiple of 8: exercises every vector tail.
    c.max_context = 64;
    c.rope_theta = 10000.0f;
    return c;
}

KvCacheConfig cache_for(const ModelConfig& c, std::uint32_t sequences = 4) {
    KvCacheConfig k;
    k.layers = c.layers;
    k.kv_heads = c.kv_heads;
    k.head_dim = c.head_dim();
    k.block_tokens = 8;
    k.num_blocks = 64;
    k.max_sequences = sequences;
    k.max_blocks_per_sequence = c.max_context / 8;
    return k;
}

/// max |a - b| relative to the logits' scale.
double logit_error(std::span<const float> a, std::span<const float> b) {
    double scale = 1.0;
    double err = 0.0;
    for (std::size_t i = 0; i < a.size(); ++i) {
        scale = std::max(scale, static_cast<double>(std::fabs(b[i])));
        err = std::max(err, static_cast<double>(std::fabs(a[i] - b[i])));
    }
    return err / scale;
}

const std::vector<std::uint32_t> kPrompt = {3, 14, 15, 92, 65, 35, 89, 79, 32, 38};

class TransformerTest : public ::testing::TestWithParam<DType> {
protected:
    ScratchDir dir{"xf"};
    ModelConfig config = tiny();
    std::filesystem::path path() const { return dir / "model.safetensors"; }
};

TEST_P(TransformerTest, MatchesTheNaiveSequentialModelTokenByToken) {
    write_synthetic_model(path(), config, GetParam(), 38);
    const SafetensorsFile file = SafetensorsFile::open(path());
    EXPECT_EQ(ModelConfig::from_metadata(file.view()).ffn, config.ffn);
    NaiveSequentialModel naive(path(), config);
    PagedKvCache cache(cache_for(config));
    ThreadPool pool(4);
    Transformer model(config, file, cache, &pool, 16);
    ResidentWeights weights(file, config);
    SeqId seq = 0;
    ASSERT_FALSE(cache.create(seq));
    std::vector<float> logits(config.vocab);
    for (const std::uint32_t token : kPrompt) {
        const std::vector<float> expect = naive.forward(token);
        const std::uint32_t one[] = {token};
        ASSERT_FALSE(model.forward(seq, one, weights, logits));
        ASSERT_LT(logit_error(logits, expect), 1e-4) << "position " << cache.length(seq) - 1;
        ASSERT_EQ(Transformer::argmax(logits), Transformer::argmax(expect));
    }
    EXPECT_EQ(cache.length(seq), kPrompt.size());
    EXPECT_EQ(naive.position(), kPrompt.size());
}

INSTANTIATE_TEST_SUITE_P(Dtypes, TransformerTest, ::testing::Values(DType::F32, DType::BF16, DType::F16),
                         [](const auto& param_info) { return std::string(dtype_name(param_info.param)); });

// ------------------------------------------------------------------------------------ engine

struct Fixture {
    ScratchDir dir{"xf2"};
    ModelConfig config = tiny();
    SafetensorsFile file;
    Fixture() : file(make(dir, config)) {}
    static SafetensorsFile make(const ScratchDir& d, const ModelConfig& c) {
        write_synthetic_model(d / "m.safetensors", c, DType::BF16, 7);
        return SafetensorsFile::open(d / "m.safetensors");
    }
    std::filesystem::path path() const { return dir / "m.safetensors"; }
};

TEST(RuntimeTransformer, BatchedPrefillEqualsTokenByTokenDecode) {
    Fixture f;
    ThreadPool pool(4);
    ResidentWeights weights(f.file, f.config);
    PagedKvCache cache(cache_for(f.config));
    Transformer model(f.config, f.file, cache, &pool, 16);
    SeqId batched = 0;
    SeqId stepped = 0;
    ASSERT_FALSE(cache.create(batched));
    ASSERT_FALSE(cache.create(stepped));
    std::vector<float> a(f.config.vocab);
    std::vector<float> b(f.config.vocab);
    ASSERT_FALSE(model.forward(batched, kPrompt, weights, a));
    for (const std::uint32_t t : kPrompt) {
        const std::uint32_t one[] = {t};
        ASSERT_FALSE(model.forward(stepped, one, weights, b));
    }
    EXPECT_LT(logit_error(a, b), 1e-4);
    // Decoding continues identically from either cache.
    const std::uint32_t next[] = {Transformer::argmax(a)};
    ASSERT_FALSE(model.forward(batched, next, weights, a));
    ASSERT_FALSE(model.forward(stepped, next, weights, b));
    EXPECT_LT(logit_error(a, b), 1e-4);

    // A prompt longer than max_batch is processed in chunks with the same result.
    Transformer small_batches(f.config, f.file, cache, &pool, 3);
    SeqId chunked = 0;
    ASSERT_FALSE(cache.create(chunked));
    std::vector<float> c(f.config.vocab);
    ASSERT_FALSE(small_batches.forward(chunked, kPrompt, weights, c));
    ASSERT_FALSE(small_batches.forward(chunked, next, weights, c));
    EXPECT_LT(logit_error(c, a), 1e-4);
}

TEST(RuntimeTransformer, StreamedWeightsGiveBitIdenticalLogits) {
    Fixture f;
    ThreadPool pool(4);
    ResidentWeights resident(f.file, f.config);
    AsyncFileReader reader = AsyncFileReader::open(f.path(), {});
    StreamedWeights streamed(f.file, f.config, reader, {});
    PagedKvCache cache(cache_for(f.config));
    Transformer model(f.config, f.file, cache, &pool, 8);
    SeqId r = 0;
    SeqId s = 0;
    ASSERT_FALSE(cache.create(r));
    ASSERT_FALSE(cache.create(s));
    std::vector<float> a(f.config.vocab);
    std::vector<float> b(f.config.vocab);
    ASSERT_FALSE(model.forward(r, kPrompt, resident, a));
    ASSERT_FALSE(model.forward(s, kPrompt, streamed, b));
    EXPECT_EQ(a, b);
    for (int step = 0; step < 8; ++step) {
        const std::uint32_t ta[] = {Transformer::argmax(a)};
        const std::uint32_t tb[] = {Transformer::argmax(b)};
        ASSERT_EQ(ta[0], tb[0]);
        ASSERT_FALSE(model.forward(r, ta, resident, a));
        ASSERT_FALSE(model.forward(s, tb, streamed, b));
        ASSERT_EQ(a, b) << "step " << step;
    }
    const StreamingStats st = streamed.streamer().stats();
    // One pass per forward chunk: the 10-token prompt is two chunks at max_batch 8, + 8 decodes.
    EXPECT_EQ(st.layers_consumed, 10u * f.config.layers);
}

TEST(RuntimeTransformer, GreedyGenerationMatchesTheNaiveModel) {
    Fixture f;
    NaiveSequentialModel naive(f.path(), f.config);
    PagedKvCache cache(cache_for(f.config));
    Transformer model(f.config, f.file, cache, nullptr, 16);
    ResidentWeights weights(f.file, f.config);
    SeqId seq = 0;
    ASSERT_FALSE(cache.create(seq));
    std::vector<float> logits(f.config.vocab);
    std::vector<float> expect;
    for (const std::uint32_t t : kPrompt) {
        expect = naive.forward(t);
    }
    ASSERT_FALSE(model.forward(seq, kPrompt, weights, logits));
    for (int step = 0; step < 12; ++step) {
        const std::uint32_t mine = Transformer::argmax(logits);
        ASSERT_EQ(mine, Transformer::argmax(expect)) << "diverged at step " << step;
        expect = naive.forward(mine);
        const std::uint32_t one[] = {mine};
        ASSERT_FALSE(model.forward(seq, one, weights, logits));
    }
}

TEST(RuntimeTransformer, ForkedSequencesShareThePromptAndDivergeCorrectly) {
    Fixture f;
    PagedKvCache cache(cache_for(f.config));
    Transformer model(f.config, f.file, cache, nullptr, 16);
    ResidentWeights weights(f.file, f.config);
    std::vector<float> logits(f.config.vocab);
    SeqId base = 0;
    ASSERT_FALSE(cache.create(base));
    ASSERT_FALSE(model.forward(base, kPrompt, weights, logits));  // 10 tokens: 1 full + 1 partial block.
    const std::uint32_t used = cache.blocks_in_use();
    SeqId fork = 0;
    ASSERT_FALSE(cache.fork(base, fork));
    EXPECT_EQ(cache.blocks_in_use(), used);  // The prompt is stored once.

    const std::uint32_t x[] = {5};
    const std::uint32_t y[] = {6};
    std::vector<float> lx(f.config.vocab);
    std::vector<float> ly(f.config.vocab);
    ASSERT_FALSE(model.forward(base, x, weights, lx));
    ASSERT_FALSE(model.forward(fork, y, weights, ly));
    // Reference: fresh sequences that each saw prompt + their token.
    std::vector<float> rx(f.config.vocab);
    std::vector<float> ry(f.config.vocab);
    for (const auto& [tok, out] : {std::pair{x, &rx}, std::pair{y, &ry}}) {
        SeqId fresh = 0;
        ASSERT_FALSE(cache.create(fresh));
        ASSERT_FALSE(model.forward(fresh, kPrompt, weights, logits));
        ASSERT_FALSE(model.forward(fresh, std::span<const std::uint32_t>(tok, 1), weights, *out));
        cache.release(fresh);
    }
    EXPECT_EQ(lx, rx);
    EXPECT_EQ(ly, ry);
    // The base decodes again *after* the fork wrote its token: if they still shared the partial
    // block, the base would now attend over the fork's K/V at position 10.
    const std::uint32_t z[] = {7};
    std::vector<float> lz(f.config.vocab);
    ASSERT_FALSE(model.forward(base, z, weights, lz));
    SeqId fresh = 0;
    ASSERT_FALSE(cache.create(fresh));
    ASSERT_FALSE(model.forward(fresh, kPrompt, weights, logits));
    ASSERT_FALSE(model.forward(fresh, x, weights, logits));
    std::vector<float> rz(f.config.vocab);
    ASSERT_FALSE(model.forward(fresh, z, weights, rz));
    EXPECT_EQ(lz, rz);
    EXPECT_TRUE(cache.check_invariants());
}

TEST(RuntimeTransformer, ScalarAndAvx2PathsAgree) {
    if (kernels::best_isa() != kernels::Isa::avx2) {
        GTEST_SKIP() << "no AVX2 on this CPU";
    }
    Fixture f;
    PagedKvCache cache(cache_for(f.config));
    Transformer model(f.config, f.file, cache, nullptr, 16);
    ResidentWeights weights(f.file, f.config);
    SeqId a = 0;
    SeqId b = 0;
    ASSERT_FALSE(cache.create(a));
    ASSERT_FALSE(cache.create(b));
    std::vector<float> la(f.config.vocab);
    std::vector<float> lb(f.config.vocab);
    ASSERT_FALSE(model.forward(a, kPrompt, weights, la));
    {
        const kernels::ScopedIsa scalar(kernels::Isa::scalar);
        ASSERT_FALSE(model.forward(b, kPrompt, weights, lb));
    }
    EXPECT_LT(logit_error(la, lb), 1e-4);
}

TEST(RuntimeTransformer, FailuresRollTheSequenceBack) {
    Fixture f;
    KvCacheConfig kc = cache_for(f.config);
    kc.num_blocks = 2;  // 16 tokens of cache.
    PagedKvCache cache(kc);
    Transformer model(f.config, f.file, cache, nullptr, 16);
    ResidentWeights weights(f.file, f.config);
    SeqId seq = 0;
    ASSERT_FALSE(cache.create(seq));
    std::vector<float> logits(f.config.vocab);
    ASSERT_FALSE(model.forward(seq, kPrompt, weights, logits));
    EXPECT_EQ(model.forward(seq, kPrompt, weights, logits), make_error_code(KvErrc::out_of_blocks));
    EXPECT_EQ(cache.length(seq), kPrompt.size());
    const std::uint32_t bad[] = {f.config.vocab};
    EXPECT_EQ(model.forward(seq, bad, weights, logits), std::make_error_code(std::errc::invalid_argument));
    std::vector<float> short_logits(3);
    const std::uint32_t ok[] = {1};
    EXPECT_EQ(model.forward(seq, ok, weights, short_logits), std::make_error_code(std::errc::invalid_argument));
    EXPECT_EQ(model.forward(77, ok, weights, logits), make_error_code(KvErrc::invalid_sequence));
    EXPECT_EQ(cache.length(seq), kPrompt.size());
    EXPECT_TRUE(cache.check_invariants());

    // Construction-time validation.
    KvCacheConfig wrong = cache_for(f.config);
    wrong.kv_heads = 3;
    PagedKvCache mismatched(wrong);
    EXPECT_THROW(Transformer(f.config, f.file, mismatched, nullptr, 4), std::invalid_argument);
    ModelConfig other = f.config;
    other.ffn = 101;
    EXPECT_THROW(ResidentWeights(f.file, other), std::invalid_argument);
    other = f.config;
    other.heads = 5;
    EXPECT_THROW(other.validate(), std::invalid_argument);
}


// ------------------------------------------------------------------------------- tied embeddings

TEST(RuntimeTransformer, TiedEmbeddingsShareTheEmbeddingMatrix) {
    ScratchDir dir{"xf_tied"};
    ModelConfig config = tiny();
    config.tie_embeddings = true;
    const auto path = dir / "tied.safetensors";
    write_synthetic_model(path, config, DType::F32, 40);
    const SafetensorsFile file = SafetensorsFile::open(path);
    EXPECT_EQ(file->find("lm_head.weight"), nullptr);
    EXPECT_TRUE(ModelConfig::from_metadata(file.view()).tie_embeddings);

    ModelConfig untied = tiny();
    EXPECT_EQ(untied.parameters() - config.parameters(), std::uint64_t{config.vocab} * config.dim);

    NaiveSequentialModel naive(path, config);
    PagedKvCache cache(cache_for(config));
    ThreadPool pool(2);
    Transformer model(config, file, cache, &pool, 16);
    ResidentWeights weights(file, config);
    SeqId seq = 0;
    ASSERT_FALSE(cache.create(seq));
    std::vector<float> logits(config.vocab);
    for (const std::uint32_t token : kPrompt) {
        const std::vector<float> expect = naive.forward(token);
        const std::uint32_t one[] = {token};
        ASSERT_FALSE(model.forward(seq, one, weights, logits));
        ASSERT_LT(logit_error(logits, expect), 1e-4);
    }

    // The head really is the embedding: logit[t] = <rmsnorm(x) , embed[t]>, so loading the same
    // weights untied with lm_head := embed_tokens must give identical logits.
    {
        std::vector<TensorSource> sources;
        std::vector<std::vector<std::byte>> keep;
        keep.reserve(file->tensors().size() + 1);  // Stable addresses for the spans in `sources`.
        for (const TensorDescriptor& t : file->tensors()) {
            keep.emplace_back(t.bytes.begin(), t.bytes.end());
            sources.push_back({std::string(t.name), t.dtype, t.shape, keep.back()});
        }
        const TensorDescriptor* embed = file->find("model.embed_tokens.weight");
        ASSERT_NE(embed, nullptr);
        keep.emplace_back(embed->bytes.begin(), embed->bytes.end());
        sources.push_back({"lm_head.weight", embed->dtype, embed->shape, keep.back()});
        save_safetensors(dir / "untied.safetensors", sources, untied.to_metadata());
        const SafetensorsFile f2 = SafetensorsFile::open(dir / "untied.safetensors");
        PagedKvCache c2(cache_for(untied));
        Transformer m2(untied, f2, c2, &pool, 16);
        ResidentWeights w2(f2, untied);
        SeqId s2 = 0;
        ASSERT_FALSE(c2.create(s2));
        std::vector<float> l2(untied.vocab);
        ASSERT_FALSE(m2.forward(s2, kPrompt, w2, l2));
        EXPECT_EQ(l2, logits);
    }
}

TEST(RuntimeTransformer, TieEmbeddingsMetadataIsValidated) {
    ScratchDir dir{"xf_tiemeta"};
    ModelConfig config = tiny();
    // Untied checkpoint whose metadata claims tying: lm_head.weight present -> ambiguous.
    write_synthetic_model(dir / "a.safetensors", config, DType::F32, 1);
    const SafetensorsFile file = SafetensorsFile::open(dir / "a.safetensors");
    EXPECT_FALSE(ModelConfig::from_metadata(file.view()).tie_embeddings);
    ModelConfig claims_tied = config;
    claims_tied.tie_embeddings = true;
    PagedKvCache cache(cache_for(config));
    EXPECT_THROW(Transformer(claims_tied, file, cache, nullptr, 4), std::invalid_argument);

    // Tied checkpoint loaded as untied: lm_head.weight missing.
    write_synthetic_model(dir / "b.safetensors", claims_tied, DType::F32, 1);
    const SafetensorsFile tied = SafetensorsFile::open(dir / "b.safetensors");
    EXPECT_THROW(Transformer(config, tied, cache, nullptr, 4), std::invalid_argument);

    // Bad spelling and absent key.
    const auto with_meta = [&](const char* name, std::vector<std::pair<std::string, std::string>> meta) {
        std::vector<TensorSource> sources;
        std::vector<std::vector<std::byte>> keep;
        keep.reserve(file->tensors().size());
        for (const TensorDescriptor& t : file->tensors()) {
            keep.emplace_back(t.bytes.begin(), t.bytes.end());
            sources.push_back({std::string(t.name), t.dtype, t.shape, keep.back()});
        }
        save_safetensors(dir / name, sources, meta);
        return SafetensorsFile::open(dir / name);
    };
    auto meta = config.to_metadata();
    for (auto& [k, v] : meta) {
        if (k == "bb.tie_embeddings") {
            v = "yes";
        }
    }
    const SafetensorsFile bad = with_meta("bad.safetensors", meta);
    EXPECT_THROW((void)ModelConfig::from_metadata(bad.view()), std::invalid_argument);
    std::erase_if(meta, [](const auto& kv) { return kv.first == "bb.tie_embeddings"; });
    const SafetensorsFile legacy = with_meta("legacy.safetensors", meta);
    EXPECT_FALSE(ModelConfig::from_metadata(legacy.view()).tie_embeddings);
}

}  // namespace
