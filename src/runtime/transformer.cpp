// Transformer: config/metadata, synthetic checkpoints, weight sources and the forward pass.

#include "blackbox/runtime/transformer.hpp"

#include "blackbox/runtime/thread_pool.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <stdexcept>
#include <string_view>

namespace blackbox::runtime {

// ------------------------------------------------------------------------------------- config

void ModelConfig::validate() const {
    if (vocab == 0 || dim == 0 || layers == 0 || heads == 0 || kv_heads == 0 || ffn == 0 || max_context == 0) {
        throw std::invalid_argument("ModelConfig: every dimension must be non-zero");
    }
    if (dim % heads != 0 || head_dim() % 2 != 0) {
        throw std::invalid_argument("ModelConfig: dim must split into heads of even size");
    }
    if (heads % kv_heads != 0) {
        throw std::invalid_argument("ModelConfig: heads must be a multiple of kv_heads (GQA groups)");
    }
    if (!(rope_theta > 0.0f) || !(norm_eps > 0.0f)) {
        throw std::invalid_argument("ModelConfig: rope_theta and norm_eps must be positive");
    }
}

std::vector<std::pair<std::string, std::string>> ModelConfig::to_metadata() const {
    const auto real = [](float v) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%.9g", static_cast<double>(v));
        return std::string(buf);
    };
    return {
        {"bb.vocab", std::to_string(vocab)},       {"bb.dim", std::to_string(dim)},
        {"bb.layers", std::to_string(layers)},     {"bb.heads", std::to_string(heads)},
        {"bb.kv_heads", std::to_string(kv_heads)}, {"bb.ffn", std::to_string(ffn)},
        {"bb.max_context", std::to_string(max_context)},
        {"bb.rope_theta", real(rope_theta)},       {"bb.norm_eps", real(norm_eps)},
        {"bb.tie_embeddings", tie_embeddings ? "true" : "false"},
        {"bb.arch", "llama"},
    };
}

ModelConfig ModelConfig::from_metadata(const SafetensorsView& view) {
    const auto text = [&](const char* key) {
        const std::optional<std::string_view> v = view.metadata_value(key);
        if (!v) {
            throw std::invalid_argument(std::string("checkpoint metadata lacks '") + key + "'");
        }
        return std::string(*v);
    };
    const auto integer = [&](const char* key) {
        const std::string s = text(key);
        char* end = nullptr;
        const unsigned long long v = std::strtoull(s.c_str(), &end, 10);
        if (end == s.c_str() || *end != '\0' || v > 0xFFFF'FFFFull) {
            throw std::invalid_argument(std::string("bad metadata value for '") + key + "'");
        }
        return static_cast<std::uint32_t>(v);
    };
    const auto real = [&](const char* key) {
        const std::string s = text(key);
        char* end = nullptr;
        const float v = std::strtof(s.c_str(), &end);
        if (end == s.c_str() || *end != '\0') {
            throw std::invalid_argument(std::string("bad metadata value for '") + key + "'");
        }
        return v;
    };
    ModelConfig c;
    c.vocab = integer("bb.vocab");
    c.dim = integer("bb.dim");
    c.layers = integer("bb.layers");
    c.heads = integer("bb.heads");
    c.kv_heads = integer("bb.kv_heads");
    c.ffn = integer("bb.ffn");
    c.max_context = integer("bb.max_context");
    c.rope_theta = real("bb.rope_theta");
    c.norm_eps = real("bb.norm_eps");
    if (const std::optional<std::string_view> tie = view.metadata_value("bb.tie_embeddings")) {
        if (*tie == "true") {
            c.tie_embeddings = true;
        } else if (*tie != "false") {
            throw std::invalid_argument("bad metadata value for 'bb.tie_embeddings'");
        }
    }
    c.validate();
    return c;
}

std::uint64_t ModelConfig::parameters() const noexcept {
    const std::uint64_t d = dim;
    const std::uint64_t per_layer = 2 * d + d * d /*q*/ + 2 * d * kv_dim() + d * d /*o*/ + 3 * d * ffn;
    const std::uint64_t embeddings = (tie_embeddings ? 1 : 2) * std::uint64_t{vocab} * d;
    return per_layer * layers + embeddings + d;
}

std::string layer_tensor(std::uint32_t layer, std::string_view suffix) {
    return "model.layers." + std::to_string(layer) + "." + std::string(suffix);
}

namespace {

// Order shared by layer_specs() and the streamed lookup (by index, no string compares).
constexpr const char* kLayerSuffixes[9] = {
    "input_layernorm.weight", "self_attn.q_proj.weight", "self_attn.k_proj.weight",
    "self_attn.v_proj.weight", "self_attn.o_proj.weight", "post_attention_layernorm.weight",
    "mlp.gate_proj.weight",    "mlp.up_proj.weight",      "mlp.down_proj.weight",
};

struct Shape {
    std::uint32_t rows;
    std::uint32_t cols;   ///< 0 for a vector.
};

std::array<Shape, 9> layer_shapes(const ModelConfig& c) {
    const std::uint32_t qd = c.heads * c.head_dim();
    return {{{c.dim, 0}, {qd, c.dim}, {c.kv_dim(), c.dim}, {c.kv_dim(), c.dim}, {c.dim, qd},
             {c.dim, 0}, {c.ffn, c.dim}, {c.ffn, c.dim}, {c.dim, c.ffn}}};
}

kernels::Matrix as_matrix(const TensorDescriptor& d, std::span<const std::byte> bytes, Shape shape) {
    if (d.dtype != DType::F32 && d.dtype != DType::BF16 && d.dtype != DType::F16) {
        throw std::invalid_argument("tensor '" + std::string(d.name) + "' must be F32, BF16 or F16");
    }
    if (d.shape != std::vector<std::uint64_t>{shape.rows, shape.cols}) {
        throw std::invalid_argument("tensor '" + std::string(d.name) + "' has the wrong shape");
    }
    return {bytes.data(), d.dtype, shape.rows, shape.cols};
}

const float* as_vector(const TensorDescriptor& d, std::span<const std::byte> bytes, std::uint32_t n) {
    if (d.dtype != DType::F32 || d.shape != std::vector<std::uint64_t>{n}) {
        throw std::invalid_argument("norm '" + std::string(d.name) + "' must be F32 [" + std::to_string(n) + "]");
    }
    if (reinterpret_cast<std::uintptr_t>(bytes.data()) % alignof(float) != 0) {
        throw std::invalid_argument("norm '" + std::string(d.name) + "' is not 4-byte aligned");
    }
    return static_cast<const float*>(static_cast<const void*>(bytes.data()));
}

/// Fills a LayerWeights from the 9 layer tensors given in kLayerSuffixes order.
template <typename Get>
LayerWeights build_layer(const ModelConfig& c, Get&& get) {
    const auto shapes = layer_shapes(c);
    LayerWeights w;
    const auto vec = [&](std::size_t i) { auto [d, b] = get(i); return as_vector(*d, b, shapes[i].rows); };
    const auto mat = [&](std::size_t i) { auto [d, b] = get(i); return as_matrix(*d, b, shapes[i]); };
    w.attn_norm = vec(0);
    w.wq = mat(1);
    w.wk = mat(2);
    w.wv = mat(3);
    w.wo = mat(4);
    w.mlp_norm = vec(5);
    w.gate = mat(6);
    w.up = mat(7);
    w.down = mat(8);
    return w;
}

// The result refers into `file`'s tensor table, never into `name`, which is only the lookup key.
// Taking a string_view (not const std::string&) also means callers passing a temporary name
// (layer_tensor(...), a string literal) bind no temporary to a reference parameter, which is
// what GCC's -Wdangling-reference heuristic keys on.
const TensorDescriptor& require(const SafetensorsFile& file, std::string_view name) {
    const TensorDescriptor* d = file->find(name);
    if (d == nullptr) {
        throw std::invalid_argument("checkpoint lacks tensor '" + std::string(name) + "'");
    }
    return *d;
}

/// splitmix64: fast, deterministic, good enough for synthetic weights.
struct Rng {
    std::uint64_t state;
    std::uint64_t next() noexcept {
        std::uint64_t z = (state += 0x9E37'79B9'7F4A'7C15ull);
        z = (z ^ (z >> 30)) * 0xBF58'476D'1CE4'E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D0'49BB'1331'11EBull;
        return z ^ (z >> 31);
    }
    float uniform() noexcept {  // [-1, 1)
        return static_cast<float>(static_cast<double>(next() >> 11) * 0x1.0p-52 - 1.0);
    }
};

}  // namespace

std::vector<LayerSpec> layer_specs(const ModelConfig& config) {
    std::vector<LayerSpec> specs;
    for (std::uint32_t l = 0; l < config.layers; ++l) {
        LayerSpec spec;
        spec.name = "layer" + std::to_string(l);
        for (const char* suffix : kLayerSuffixes) {
            spec.tensors.push_back(layer_tensor(l, suffix));
        }
        specs.push_back(std::move(spec));
    }
    return specs;
}

void write_synthetic_model(const std::filesystem::path& path, const ModelConfig& config, DType dtype,
                           std::uint64_t seed) {
    config.validate();
    if (dtype != DType::F32 && dtype != DType::BF16 && dtype != DType::F16) {
        throw std::invalid_argument("write_synthetic_model: dtype must be F32, BF16 or F16");
    }
    Rng rng{seed};
    std::vector<std::vector<std::byte>> buffers;
    std::vector<TensorSource> sources;
    const auto matrix = [&](std::string name, std::uint32_t rows, std::uint32_t cols) {
        const float scale = 1.0f / std::sqrt(static_cast<float>(cols));
        const std::size_t n = std::size_t{rows} * cols;
        const std::size_t width = dtype == DType::F32 ? 4 : 2;
        std::vector<std::byte> bytes(n * width);
        for (std::size_t i = 0; i < n; ++i) {
            const float v = rng.uniform() * scale;
            if (dtype == DType::F32) {
                std::memcpy(bytes.data() + i * 4, &v, 4);
            } else {
                const std::uint16_t h = dtype == DType::BF16 ? kernels::f32_to_bf16(v) : kernels::f32_to_f16(v);
                std::memcpy(bytes.data() + i * 2, &h, 2);
            }
        }
        buffers.push_back(std::move(bytes));
        sources.push_back({std::move(name), dtype, {rows, cols}, buffers.back()});
    };
    const auto norm = [&](std::string name) {
        std::vector<std::byte> bytes(std::size_t{config.dim} * 4);
        for (std::uint32_t i = 0; i < config.dim; ++i) {
            const float v = 1.0f + 0.1f * rng.uniform();
            std::memcpy(bytes.data() + std::size_t{i} * 4, &v, 4);
        }
        buffers.push_back(std::move(bytes));
        sources.push_back({std::move(name), DType::F32, {config.dim}, buffers.back()});
    };
    buffers.reserve(config.layers * 9 + 3);  // Stable addresses for the spans in `sources`.
    const auto shapes = layer_shapes(config);
    matrix("model.embed_tokens.weight", config.vocab, config.dim);
    for (std::uint32_t l = 0; l < config.layers; ++l) {
        for (std::size_t i = 0; i < 9; ++i) {
            if (shapes[i].cols == 0) {
                norm(layer_tensor(l, kLayerSuffixes[i]));
            } else {
                matrix(layer_tensor(l, kLayerSuffixes[i]), shapes[i].rows, shapes[i].cols);
            }
        }
    }
    norm("model.norm.weight");
    if (!config.tie_embeddings) {
        matrix("lm_head.weight", config.vocab, config.dim);
    }
    save_safetensors(path, sources, config.to_metadata());
}

// ------------------------------------------------------------------------------ weight sources

ResidentWeights::ResidentWeights(const SafetensorsFile& file, const ModelConfig& config) {
    config.validate();
    for (std::uint32_t l = 0; l < config.layers; ++l) {
        layers_.push_back(build_layer(config, [&](std::size_t i) {
            const TensorDescriptor& d = require(file, layer_tensor(l, kLayerSuffixes[i]));
            return std::pair{&d, d.bytes};
        }));
    }
}

std::error_code ResidentWeights::acquire_layer(std::uint32_t layer, LayerWeights& out) noexcept {
    if (layer >= layers_.size()) {
        return std::make_error_code(std::errc::invalid_argument);
    }
    out = layers_[layer];
    return {};
}

StreamedWeights::StreamedWeights(const SafetensorsFile& file, const ModelConfig& config, BlockReader& reader,
                                 StreamingConfig streaming)
    : config_(config) {
    config.validate();
    // Validate every layer's names, shapes and dtypes up front against the checkpoint.
    for (std::uint32_t l = 0; l < config.layers; ++l) {
        (void)build_layer(config, [&](std::size_t i) {
            const TensorDescriptor& d = require(file, layer_tensor(l, kLayerSuffixes[i]));
            return std::pair{&d, d.bytes};
        });
    }
    streaming.passes = 0;  // One pass per forward, forever.
    const std::vector<LayerSpec> specs = layer_specs(config);
    streamer_ = std::make_unique<WeightStreamer>(file, specs, reader, streaming);
}

std::error_code StreamedWeights::acquire_layer(std::uint32_t layer, LayerWeights& out) noexcept {
    if (const std::error_code ec = streamer_->next(lease_)) {
        return ec;
    }
    if (lease_.layer() != layer) {
        lease_.release();
        return std::make_error_code(std::errc::invalid_argument);  // Out-of-order request.
    }
    // Shapes were validated at construction; the lease lists tensors in kLayerSuffixes order.
    const std::span<const StreamedTensor> t = lease_.tensors();
    const auto shapes = layer_shapes(config_);
    const auto mat = [&](std::size_t i) {
        return kernels::Matrix{t[i].bytes.data(), t[i].source->dtype, shapes[i].rows, shapes[i].cols};
    };
    const auto vec = [&](std::size_t i) { return static_cast<const float*>(static_cast<const void*>(t[i].bytes.data())); };
    out.attn_norm = vec(0);
    out.wq = mat(1);
    out.wk = mat(2);
    out.wv = mat(3);
    out.wo = mat(4);
    out.mlp_norm = vec(5);
    out.gate = mat(6);
    out.up = mat(7);
    out.down = mat(8);
    return {};
}

void StreamedWeights::release_layer(std::uint32_t) noexcept { lease_.release(); }

// ------------------------------------------------------------------------------- transformer

namespace {

std::uint32_t validated_head_dim(const ModelConfig& config) {
    config.validate();
    return config.head_dim();
}

}  // namespace

Transformer::Transformer(const ModelConfig& config, const SafetensorsFile& file, PagedKvCache& cache, ThreadPool* pool,
                         std::uint32_t max_batch)
    : config_(config),
      cache_(cache),
      pool_(pool),
      max_batch_(max_batch),
      rope_(validated_head_dim(config), cache.max_context(), config.rope_theta) {
    if (max_batch == 0) {
        throw std::invalid_argument("Transformer: max_batch must be positive");
    }
    const KvCacheConfig& kc = cache.config();
    if (kc.layers != config.layers || kc.kv_heads != config.kv_heads || kc.head_dim != config.head_dim()) {
        throw std::invalid_argument("Transformer: KV cache geometry does not match the model");
    }
    const TensorDescriptor& embed = require(file, "model.embed_tokens.weight");
    embed_ = as_matrix(embed, embed.bytes, {config.vocab, config.dim});
    if (config.tie_embeddings) {
        if (file->find("lm_head.weight") != nullptr) {
            throw std::invalid_argument("checkpoint has tied embeddings but also carries 'lm_head.weight'");
        }
        lm_head_ = embed_;
    } else {
        const TensorDescriptor& head = require(file, "lm_head.weight");
        lm_head_ = as_matrix(head, head.bytes, {config.vocab, config.dim});
    }
    const TensorDescriptor& norm = require(file, "model.norm.weight");
    final_norm_ = as_vector(norm, norm.bytes, config.dim);

    const std::size_t b = max_batch;
    const std::size_t qd = std::size_t{config.heads} * config.head_dim();
    const std::size_t sizes[] = {b * config.dim, b * config.dim, b * qd, b * config.kv_dim(), b * config.kv_dim(),
                                 b * qd, b * config.dim, b * config.ffn, b * config.ffn,
                                 std::size_t{config.heads} * cache.max_context()};
    std::size_t total = 0;
    for (const std::size_t s : sizes) {
        total += (s + 15) / 16 * 16;  // 64-byte aligned sub-buffers.
    }
    scratch_.assign(total, 0.0f);
    float* p = scratch_.data();
    float** slots[] = {&x_, &xn_, &q_, &k_, &v_, &att_, &proj_, &gate_, &up_, &scores_};
    for (std::size_t i = 0; i < 10; ++i) {
        *slots[i] = p;
        p += (sizes[i] + 15) / 16 * 16;
    }
}

std::uint32_t Transformer::argmax(std::span<const float> logits) noexcept {
    std::uint32_t best = 0;
    for (std::uint32_t i = 1; i < logits.size(); ++i) {
        if (logits[i] > logits[best]) {
            best = i;
        }
    }
    return best;
}

std::error_code Transformer::forward(SeqId seq, std::span<const std::uint32_t> tokens, WeightSource& weights,
                                     std::span<float> logits) noexcept {
    if (!cache_.valid(seq)) {
        return KvErrc::invalid_sequence;
    }
    if (tokens.empty() || logits.size() < config_.vocab) {
        return std::make_error_code(std::errc::invalid_argument);
    }
    for (const std::uint32_t t : tokens) {
        if (t >= config_.vocab) {
            return std::make_error_code(std::errc::invalid_argument);
        }
    }
    const std::uint32_t original = cache_.length(seq);
    for (std::size_t done = 0; done < tokens.size(); done += max_batch_) {
        const std::size_t n = std::min<std::size_t>(max_batch_, tokens.size() - done);
        if (const std::error_code ec = run_chunk(seq, tokens.subspan(done, n), weights, logits)) {
            cache_.truncate(seq, original);
            return ec;
        }
    }
    return {};
}

std::error_code Transformer::run_chunk(SeqId seq, std::span<const std::uint32_t> tokens, WeightSource& weights,
                                       std::span<float> logits) noexcept {
    const std::size_t batch = tokens.size();
    const std::size_t dim = config_.dim;
    const std::size_t qd = std::size_t{config_.heads} * config_.head_dim();
    const std::size_t kvd = config_.kv_dim();
    const std::size_t ffn = config_.ffn;
    const std::uint32_t start = cache_.length(seq);
    if (const std::error_code ec = cache_.append(seq, static_cast<std::uint32_t>(batch))) {
        return ec;
    }
    for (std::size_t b = 0; b < batch; ++b) {
        kernels::row_to_f32(embed_, tokens[b], x_ + b * dim);
    }
    for (std::uint32_t layer = 0; layer < config_.layers; ++layer) {
        LayerWeights w;
        if (const std::error_code ec = weights.acquire_layer(layer, w)) {
            return ec;
        }
        // Attention block.
        for (std::size_t b = 0; b < batch; ++b) {
            kernels::rmsnorm(x_ + b * dim, w.attn_norm, xn_ + b * dim, dim, config_.norm_eps);
        }
        kernels::gemm(w.wq, xn_, batch, q_, pool_);
        kernels::gemm(w.wk, xn_, batch, k_, pool_);
        kernels::gemm(w.wv, xn_, batch, v_, pool_);
        for (std::size_t b = 0; b < batch; ++b) {
            const std::uint32_t pos = start + static_cast<std::uint32_t>(b);
            kernels::rope(q_ + b * qd, config_.heads, pos, rope_);
            kernels::rope(k_ + b * kvd, config_.kv_heads, pos, rope_);
            std::memcpy(cache_.key(layer, seq, pos), k_ + b * kvd, kvd * sizeof(float));
            std::memcpy(cache_.value(layer, seq, pos), v_ + b * kvd, kvd * sizeof(float));
        }
        for (std::size_t b = 0; b < batch; ++b) {
            const std::uint32_t context = start + static_cast<std::uint32_t>(b) + 1;  // Causal.
            paged_gqa_attention(q_ + b * qd, cache_, layer, seq, context, config_.heads, att_ + b * qd, scores_, pool_);
        }
        kernels::gemm(w.wo, att_, batch, proj_, pool_);
        kernels::add(x_, proj_, batch * dim);
        // MLP block.
        for (std::size_t b = 0; b < batch; ++b) {
            kernels::rmsnorm(x_ + b * dim, w.mlp_norm, xn_ + b * dim, dim, config_.norm_eps);
        }
        kernels::gemm(w.gate, xn_, batch, gate_, pool_);
        kernels::gemm(w.up, xn_, batch, up_, pool_);
        kernels::swiglu(gate_, up_, batch * ffn);
        kernels::gemm(w.down, gate_, batch, proj_, pool_);
        kernels::add(x_, proj_, batch * dim);
        weights.release_layer(layer);
    }
    kernels::rmsnorm(x_ + (batch - 1) * dim, final_norm_, xn_, dim, config_.norm_eps);
    kernels::gemv(lm_head_, xn_, logits.data(), pool_);
    return {};
}

}  // namespace blackbox::runtime
