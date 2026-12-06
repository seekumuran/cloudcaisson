#pragma once

// bb-runtime Transformer: a Llama-architecture decoder (pre-norm RMSNorm, rotary embeddings,
// grouped-query attention over a paged KV cache, SwiGLU MLP) running on the SIMD kernels.
//
// Checkpoint layout (Hugging Face Llama names):
//   model.embed_tokens.weight                 [vocab, dim]
//   model.layers.{i}.input_layernorm.weight   [dim]                 F32
//   model.layers.{i}.self_attn.q_proj.weight  [heads*hd, dim]
//   model.layers.{i}.self_attn.k_proj.weight  [kv_heads*hd, dim]
//   model.layers.{i}.self_attn.v_proj.weight  [kv_heads*hd, dim]
//   model.layers.{i}.self_attn.o_proj.weight  [dim, heads*hd]
//   model.layers.{i}.post_attention_layernorm.weight [dim]          F32
//   model.layers.{i}.mlp.gate_proj.weight     [ffn, dim]
//   model.layers.{i}.mlp.up_proj.weight       [ffn, dim]
//   model.layers.{i}.mlp.down_proj.weight     [dim, ffn]
//   model.norm.weight                         [dim]                 F32
//   lm_head.weight                            [vocab, dim]   absent when bb.tie_embeddings=true
// Matrices may be F32, BF16 or F16. Hyper-parameters travel in __metadata__ ("bb.dim", ...).
// With tied embeddings (bb.tie_embeddings = "true") the LM head reuses model.embed_tokens.weight,
// and a checkpoint that also carries lm_head.weight is rejected as ambiguous. A missing key means
// untied, so checkpoints written before the key existed load unchanged.
//
// Layer weights come from a WeightSource, requested strictly in layer order once per forward:
// ResidentWeights points into the memory-mapped checkpoint (everything resident, OS-paged);
// StreamedWeights pulls each layer through the double-buffered WeightStreamer, so only
// `buffers` layers of weights are in memory at once. Embeddings, the final norm and the LM head
// are read from the mapping in both cases.
//
// forward() processes a batch of tokens per call: the projections and MLP run as GEMMs over the
// whole batch (prefill), each token then attends causally over the cache. A single token is the
// decode step (GEMV). All scratch is allocated by the constructor; forward() does not allocate.

#include "blackbox/runtime/kernels.hpp"
#include "blackbox/runtime/kv_cache.hpp"
#include "blackbox/runtime/safetensors.hpp"
#include "blackbox/runtime/weight_streamer.hpp"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace blackbox::runtime {

class ThreadPool;

struct ModelConfig {
    std::uint32_t vocab = 0;
    std::uint32_t dim = 0;
    std::uint32_t layers = 0;
    std::uint32_t heads = 0;
    std::uint32_t kv_heads = 0;
    std::uint32_t ffn = 0;
    std::uint32_t max_context = 0;
    float rope_theta = 10000.0f;
    float norm_eps = 1e-5f;
    bool tie_embeddings = false;   ///< LM head shares the embedding matrix.

    [[nodiscard]] std::uint32_t head_dim() const noexcept { return heads == 0 ? 0 : dim / heads; }
    [[nodiscard]] std::uint32_t kv_dim() const noexcept { return kv_heads * head_dim(); }
    /// Throws std::invalid_argument unless the shape is a valid GQA transformer.
    void validate() const;
    [[nodiscard]] std::vector<std::pair<std::string, std::string>> to_metadata() const;
    /// Reads the "bb.*" metadata keys. Throws std::invalid_argument when a required key is missing
    /// or malformed (bb.tie_embeddings is optional: "true" or "false", default false).
    [[nodiscard]] static ModelConfig from_metadata(const SafetensorsView& view);
    /// Parameter count (all matrices and norms; a tied embedding is counted once).
    [[nodiscard]] std::uint64_t parameters() const noexcept;
};

[[nodiscard]] std::string layer_tensor(std::uint32_t layer, std::string_view suffix);
/// The per-layer tensor lists, for WeightStreamer.
[[nodiscard]] std::vector<LayerSpec> layer_specs(const ModelConfig& config);

/// Writes a randomly initialized checkpoint (weights ~ U(-1/sqrt(fan_in), 1/sqrt(fan_in)), norms
/// near 1) in `dtype`, with the config in its metadata. Deterministic for a given seed.
void write_synthetic_model(const std::filesystem::path& path, const ModelConfig& config, DType dtype,
                           std::uint64_t seed);

struct LayerWeights {
    const float* attn_norm = nullptr;
    kernels::Matrix wq;
    kernels::Matrix wk;
    kernels::Matrix wv;
    kernels::Matrix wo;
    const float* mlp_norm = nullptr;
    kernels::Matrix gate;
    kernels::Matrix up;
    kernels::Matrix down;
};

class WeightSource {
public:
    WeightSource() = default;
    WeightSource(const WeightSource&) = delete;
    WeightSource& operator=(const WeightSource&) = delete;
    virtual ~WeightSource() = default;

    /// Layers are acquired in order 0, 1, ..., layers-1, then again from 0, each released
    /// before the next is acquired.
    [[nodiscard]] virtual std::error_code acquire_layer(std::uint32_t layer, LayerWeights& out) noexcept = 0;
    virtual void release_layer(std::uint32_t layer) noexcept = 0;
};

/// Every layer straight from the memory-mapped checkpoint.
class ResidentWeights final : public WeightSource {
public:
    /// Validates names, shapes and dtypes; throws std::invalid_argument on mismatch.
    ResidentWeights(const SafetensorsFile& file, const ModelConfig& config);
    [[nodiscard]] std::error_code acquire_layer(std::uint32_t layer, LayerWeights& out) noexcept override;
    void release_layer(std::uint32_t) noexcept override {}

private:
    std::vector<LayerWeights> layers_;
};

/// Every layer through a double-buffered WeightStreamer (cyclic schedule).
class StreamedWeights final : public WeightSource {
public:
    StreamedWeights(const SafetensorsFile& file, const ModelConfig& config, BlockReader& reader,
                    StreamingConfig streaming);
    [[nodiscard]] std::error_code acquire_layer(std::uint32_t layer, LayerWeights& out) noexcept override;
    void release_layer(std::uint32_t layer) noexcept override;
    [[nodiscard]] const WeightStreamer& streamer() const noexcept { return *streamer_; }

private:
    ModelConfig config_;
    std::unique_ptr<WeightStreamer> streamer_;
    LayerLease lease_;
};

class Transformer {
public:
    /// Throws std::invalid_argument when the checkpoint's global tensors or the cache geometry
    /// do not match `config`.
    Transformer(const ModelConfig& config, const SafetensorsFile& file, PagedKvCache& cache, ThreadPool* pool,
                std::uint32_t max_batch);

    /// Appends `tokens` to sequence `seq` and writes the logits of the last one into `logits`
    /// (vocab floats). On failure the sequence is rolled back to its previous length.
    [[nodiscard]] std::error_code forward(SeqId seq, std::span<const std::uint32_t> tokens, WeightSource& weights,
                                          std::span<float> logits) noexcept;

    [[nodiscard]] const ModelConfig& config() const noexcept { return config_; }
    [[nodiscard]] std::uint64_t scratch_bytes() const noexcept { return scratch_.size() * sizeof(float); }
    [[nodiscard]] static std::uint32_t argmax(std::span<const float> logits) noexcept;

private:
    std::error_code run_chunk(SeqId seq, std::span<const std::uint32_t> tokens, WeightSource& weights,
                              std::span<float> logits) noexcept;

    ModelConfig config_;
    PagedKvCache& cache_;
    ThreadPool* pool_;
    std::uint32_t max_batch_;
    kernels::Matrix embed_;
    kernels::Matrix lm_head_;
    const float* final_norm_ = nullptr;
    kernels::RopeTable rope_;
    std::vector<float> scratch_;
    float* x_ = nullptr;       ///< [batch, dim] residual stream
    float* xn_ = nullptr;      ///< [batch, dim] normalized
    float* q_ = nullptr;       ///< [batch, heads*hd]
    float* k_ = nullptr;       ///< [batch, kv_dim]
    float* v_ = nullptr;       ///< [batch, kv_dim]
    float* att_ = nullptr;     ///< [batch, heads*hd]
    float* proj_ = nullptr;    ///< [batch, dim]
    float* gate_ = nullptr;    ///< [batch, ffn]
    float* up_ = nullptr;      ///< [batch, ffn]
    float* scores_ = nullptr;  ///< [heads, max_context]
};

}  // namespace blackbox::runtime
