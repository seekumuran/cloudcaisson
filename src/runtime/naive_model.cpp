#include "blackbox/runtime/naive_model.hpp"

#include "blackbox/runtime/kernels.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <stdexcept>
#include <system_error>

namespace blackbox::runtime {

namespace {

/// y[rows] = W[rows, cols] x
std::vector<float> matvec(const std::vector<float>& w, const std::vector<float>& x, std::size_t rows) {
    const std::size_t cols = x.size();
    std::vector<float> y(rows, 0.0f);
    for (std::size_t r = 0; r < rows; ++r) {
        float s = 0.0f;
        for (std::size_t c = 0; c < cols; ++c) {
            s += w[r * cols + c] * x[c];
        }
        y[r] = s;
    }
    return y;
}

std::vector<float> rmsnorm(const std::vector<float>& x, const std::vector<float>& w, float eps) {
    float ss = 0.0f;
    for (const float v : x) {
        ss += v * v;
    }
    const float scale = 1.0f / std::sqrt(ss / static_cast<float>(x.size()) + eps);
    std::vector<float> out(x.size());
    for (std::size_t i = 0; i < x.size(); ++i) {
        out[i] = x[i] * scale * w[i];
    }
    return out;
}

/// Rotate-half RoPE, angles computed directly (no table).
void rotate(std::vector<float>& v, std::size_t heads, std::size_t head_dim, std::uint32_t pos, float theta) {
    const std::size_t half = head_dim / 2;
    for (std::size_t h = 0; h < heads; ++h) {
        for (std::size_t i = 0; i < half; ++i) {
            const double freq = std::pow(static_cast<double>(theta), -2.0 * static_cast<double>(i) / static_cast<double>(head_dim));
            const double angle = static_cast<double>(pos) * freq;
            const auto c = static_cast<float>(std::cos(angle));
            const auto s = static_cast<float>(std::sin(angle));
            float& lo = v[h * head_dim + i];
            float& hi = v[h * head_dim + i + half];
            const float x0 = lo;
            const float x1 = hi;
            lo = x0 * c - x1 * s;
            hi = x0 * s + x1 * c;
        }
    }
}

}  // namespace

NaiveSequentialModel::NaiveSequentialModel(const std::filesystem::path& path, const ModelConfig& config)
    : config_(config), index_(SafetensorsFile::open(path)), file_(path, std::ios::binary) {
    config_.validate();
    if (!file_) {
        throw std::system_error(std::make_error_code(std::errc::no_such_file_or_directory),
                                "cannot open '" + path.string() + "'");
    }
    const std::size_t per_layer = std::size_t{config_.max_context} * config_.kv_dim();
    k_cache_.assign(config_.layers, std::vector<float>(per_layer, 0.0f));
    v_cache_.assign(config_.layers, std::vector<float>(per_layer, 0.0f));
}

std::uint64_t NaiveSequentialModel::kv_bytes() const noexcept {
    return 2ull * config_.layers * config_.max_context * config_.kv_dim() * sizeof(float);
}

std::vector<float> NaiveSequentialModel::decode(const TensorDescriptor& d, std::uint64_t first, std::uint64_t count) {
    const std::uint64_t width = d.dtype == DType::F32 ? 4 : 2;
    std::vector<char> raw(static_cast<std::size_t>(count * width));
    file_.seekg(static_cast<std::streamoff>(d.file_offset + first * width));
    file_.read(raw.data(), static_cast<std::streamsize>(raw.size()));
    if (!file_) {
        throw std::system_error(std::make_error_code(std::errc::io_error), "short read of '" + std::string(d.name) + "'");
    }
    bytes_read_ += raw.size();
    std::vector<float> out(static_cast<std::size_t>(count));
    for (std::size_t i = 0; i < out.size(); ++i) {
        if (d.dtype == DType::F32) {
            std::memcpy(&out[i], raw.data() + i * 4, 4);
        } else {
            std::uint16_t bits = 0;
            std::memcpy(&bits, raw.data() + i * 2, 2);
            out[i] = d.dtype == DType::BF16 ? kernels::bf16_to_f32(bits) : kernels::f16_to_f32(bits);
        }
    }
    return out;
}

std::vector<float> NaiveSequentialModel::load(const std::string& name) {
    const TensorDescriptor& d = index_->at(name);
    return decode(d, 0, d.numel());
}

std::vector<float> NaiveSequentialModel::load_row(const std::string& name, std::uint64_t row, std::uint64_t cols) {
    return decode(index_->at(name), row * cols, cols);
}

std::vector<float> NaiveSequentialModel::forward(std::uint32_t token) {
    if (token >= config_.vocab || position_ >= config_.max_context) {
        throw std::invalid_argument("NaiveSequentialModel: token or position out of range");
    }
    const std::size_t dim = config_.dim;
    const std::size_t hd = config_.head_dim();
    const std::size_t heads = config_.heads;
    const std::size_t kv_heads = config_.kv_heads;
    const std::size_t kvd = config_.kv_dim();
    const std::uint32_t pos = position_;

    std::vector<float> x = load_row("model.embed_tokens.weight", token, dim);
    for (std::uint32_t l = 0; l < config_.layers; ++l) {
        // Attention.
        const std::vector<float> xn = rmsnorm(x, load(layer_tensor(l, "input_layernorm.weight")), config_.norm_eps);
        std::vector<float> q = matvec(load(layer_tensor(l, "self_attn.q_proj.weight")), xn, heads * hd);
        std::vector<float> k = matvec(load(layer_tensor(l, "self_attn.k_proj.weight")), xn, kvd);
        const std::vector<float> v = matvec(load(layer_tensor(l, "self_attn.v_proj.weight")), xn, kvd);
        rotate(q, heads, hd, pos, config_.rope_theta);
        rotate(k, kv_heads, hd, pos, config_.rope_theta);
        std::copy(k.begin(), k.end(), k_cache_[l].begin() + static_cast<std::ptrdiff_t>(pos * kvd));
        std::copy(v.begin(), v.end(), v_cache_[l].begin() + static_cast<std::ptrdiff_t>(pos * kvd));

        std::vector<float> att(heads * hd, 0.0f);
        const std::size_t group = heads / kv_heads;
        const float scale = 1.0f / std::sqrt(static_cast<float>(hd));
        for (std::size_t h = 0; h < heads; ++h) {
            const std::size_t kvh = h / group;
            std::vector<float> scores(pos + 1);
            for (std::size_t t = 0; t <= pos; ++t) {
                float s = 0.0f;
                for (std::size_t i = 0; i < hd; ++i) {
                    s += q[h * hd + i] * k_cache_[l][t * kvd + kvh * hd + i];
                }
                scores[t] = s * scale;
            }
            const float mx = *std::max_element(scores.begin(), scores.end());
            float sum = 0.0f;
            for (float& s : scores) {
                s = std::exp(s - mx);
                sum += s;
            }
            for (std::size_t t = 0; t <= pos; ++t) {
                const float p = scores[t] / sum;
                for (std::size_t i = 0; i < hd; ++i) {
                    att[h * hd + i] += p * v_cache_[l][t * kvd + kvh * hd + i];
                }
            }
        }
        const std::vector<float> o = matvec(load(layer_tensor(l, "self_attn.o_proj.weight")), att, dim);
        for (std::size_t i = 0; i < dim; ++i) {
            x[i] += o[i];
        }
        // MLP.
        const std::vector<float> xm = rmsnorm(x, load(layer_tensor(l, "post_attention_layernorm.weight")), config_.norm_eps);
        std::vector<float> g = matvec(load(layer_tensor(l, "mlp.gate_proj.weight")), xm, config_.ffn);
        const std::vector<float> u = matvec(load(layer_tensor(l, "mlp.up_proj.weight")), xm, config_.ffn);
        for (std::size_t i = 0; i < g.size(); ++i) {
            g[i] = g[i] / (1.0f + std::exp(-g[i])) * u[i];
        }
        const std::vector<float> d = matvec(load(layer_tensor(l, "mlp.down_proj.weight")), g, dim);
        for (std::size_t i = 0; i < dim; ++i) {
            x[i] += d[i];
        }
    }
    const std::vector<float> xf = rmsnorm(x, load("model.norm.weight"), config_.norm_eps);
    ++position_;
    return matvec(load(config_.tie_embeddings ? "model.embed_tokens.weight" : "lm_head.weight"), xf, config_.vocab);
}

}  // namespace blackbox::runtime
