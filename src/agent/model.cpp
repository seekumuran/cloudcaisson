// bb-agent: RuntimeLanguageModel (bb-runtime Transformer behind the LanguageModel interface)
// and the deterministic sampler.

#include "blackbox/agent/model.hpp"

#include "blackbox/runtime/thread_pool.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>

namespace blackbox::agent {

namespace {

runtime::KvCacheConfig cache_config(const runtime::ModelConfig& c) {
    constexpr std::uint32_t kBlock = 16;
    runtime::KvCacheConfig k;
    k.layers = c.layers;
    k.kv_heads = c.kv_heads;
    k.head_dim = c.head_dim();
    k.block_tokens = kBlock;
    k.max_blocks_per_sequence = (c.max_context + kBlock - 1) / kBlock;
    k.max_sequences = 1;
    k.num_blocks = k.max_blocks_per_sequence;
    return k;
}

}  // namespace

RuntimeLanguageModel::RuntimeLanguageModel(const std::filesystem::path& checkpoint, runtime::ThreadPool* pool,
                                           std::uint32_t max_batch)
    : file_(runtime::SafetensorsFile::open(checkpoint)),
      config_(runtime::ModelConfig::from_metadata(file_.view())),
      cache_(std::make_unique<runtime::PagedKvCache>(cache_config(config_))),
      weights_(std::make_unique<runtime::ResidentWeights>(file_, config_)),
      engine_(std::make_unique<runtime::Transformer>(config_, file_, *cache_, pool, max_batch)) {
    if (const std::error_code ec = cache_->create(seq_)) {
        throw std::system_error(ec, "RuntimeLanguageModel: cannot create the sequence");
    }
}

RuntimeLanguageModel::~RuntimeLanguageModel() = default;

std::uint32_t RuntimeLanguageModel::position() const noexcept { return cache_->length(seq_); }

std::error_code RuntimeLanguageModel::reset() noexcept {
    cache_->truncate(seq_, 0);
    return {};
}

std::error_code RuntimeLanguageModel::append(std::span<const std::uint32_t> tokens, std::span<float> logits) noexcept {
    if (tokens.empty() || logits.size() < config_.vocab) {
        return std::make_error_code(std::errc::invalid_argument);
    }
    if (std::uint64_t{position()} + tokens.size() > config_.max_context) {
        return std::make_error_code(std::errc::no_buffer_space);
    }
    return engine_->forward(seq_, tokens, *weights_, logits);
}

// ---------------------------------------------------------------------------------- sampler

Sampler::Sampler(SamplingOptions options) : options_(options), state_(options.seed ^ 0x6A09E667F3BCC909ull) {}

double Sampler::uniform() noexcept {  // splitmix64 -> [0, 1)
    std::uint64_t z = (state_ += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    z ^= z >> 31;
    return static_cast<double>(z >> 11) * 0x1.0p-53;
}

std::uint32_t Sampler::sample(std::span<const float> logits, std::uint32_t allowed) {
    const std::uint32_t n = std::min<std::uint32_t>(allowed, static_cast<std::uint32_t>(logits.size()));
    if (n == 0) {
        throw std::invalid_argument("Sampler: no tokens to choose from");
    }
    if (options_.temperature <= 0.0f) {
        std::uint32_t best = 0;
        for (std::uint32_t i = 1; i < n; ++i) {
            if (logits[i] > logits[best]) {
                best = i;
            }
        }
        return best;
    }
    scratch_.clear();
    for (std::uint32_t i = 0; i < n; ++i) {
        if (std::isfinite(logits[i])) {
            scratch_.emplace_back(logits[i], i);
        }
    }
    if (scratch_.empty()) {
        return 0;
    }
    // Highest first, lowest id on ties: a total order, so the choice is deterministic.
    std::sort(scratch_.begin(), scratch_.end(), [](const auto& a, const auto& b) {
        return a.first != b.first ? a.first > b.first : a.second < b.second;
    });
    if (options_.top_k > 0 && scratch_.size() > options_.top_k) {
        scratch_.resize(options_.top_k);
    }
    const double max = static_cast<double>(scratch_.front().first);
    double total = 0.0;
    std::vector<double> weights(scratch_.size());
    for (std::size_t i = 0; i < scratch_.size(); ++i) {
        weights[i] = std::exp((static_cast<double>(scratch_[i].first) - max) / static_cast<double>(options_.temperature));
        total += weights[i];
    }
    double r = uniform() * total;
    for (std::size_t i = 0; i < scratch_.size(); ++i) {
        r -= weights[i];
        if (r < 0.0) {
            return scratch_[i].second;
        }
    }
    return scratch_.back().second;
}

}  // namespace blackbox::agent
