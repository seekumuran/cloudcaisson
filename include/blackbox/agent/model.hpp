#pragma once

// bb-agent model interface: what the agent loop needs from a language model, and the
// implementation that runs a bb-lm checkpoint on bb-runtime's Transformer.

#include "blackbox/runtime/kv_cache.hpp"
#include "blackbox/runtime/safetensors.hpp"
#include "blackbox/runtime/transformer.hpp"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <system_error>
#include <vector>

namespace blackbox::runtime {
class ThreadPool;
}

namespace blackbox::agent {

/// A single autoregressive sequence: tokens are appended, and after every append the logits
/// for the next token are available.
class LanguageModel {
public:
    LanguageModel() = default;
    LanguageModel(const LanguageModel&) = delete;
    LanguageModel& operator=(const LanguageModel&) = delete;
    virtual ~LanguageModel() = default;

    [[nodiscard]] virtual std::uint32_t vocab_size() const noexcept = 0;
    [[nodiscard]] virtual std::uint32_t max_context() const noexcept = 0;
    /// Tokens in the sequence so far.
    [[nodiscard]] virtual std::uint32_t position() const noexcept = 0;
    /// Empties the sequence.
    [[nodiscard]] virtual std::error_code reset() noexcept = 0;
    /// Appends `tokens` (non-empty) and writes the next-token logits (vocab_size() floats).
    /// On failure the sequence is unchanged.
    [[nodiscard]] virtual std::error_code append(std::span<const std::uint32_t> tokens, std::span<float> logits) noexcept = 0;
};

/// A bb-lm safetensors checkpoint on the bb-runtime engine (resident weights, paged KV cache).
class RuntimeLanguageModel final : public LanguageModel {
public:
    /// Throws (std::invalid_argument / SafetensorsError) for an unloadable checkpoint.
    RuntimeLanguageModel(const std::filesystem::path& checkpoint, runtime::ThreadPool* pool, std::uint32_t max_batch = 64);
    ~RuntimeLanguageModel() override;

    [[nodiscard]] std::uint32_t vocab_size() const noexcept override { return config_.vocab; }
    [[nodiscard]] std::uint32_t max_context() const noexcept override { return config_.max_context; }
    [[nodiscard]] std::uint32_t position() const noexcept override;
    [[nodiscard]] std::error_code reset() noexcept override;
    [[nodiscard]] std::error_code append(std::span<const std::uint32_t> tokens, std::span<float> logits) noexcept override;

    [[nodiscard]] const runtime::ModelConfig& config() const noexcept { return config_; }

private:
    runtime::SafetensorsFile file_;
    runtime::ModelConfig config_;
    std::unique_ptr<runtime::PagedKvCache> cache_;
    std::unique_ptr<runtime::ResidentWeights> weights_;
    std::unique_ptr<runtime::Transformer> engine_;
    runtime::SeqId seq_{0};
};

struct SamplingOptions {
    float temperature{0.0f};   ///< 0: greedy (argmax, lowest id on ties).
    std::uint32_t top_k{0};    ///< 0: all tokens.
    std::uint64_t seed{0};
};

/// Deterministic next-token choice: the same options and logits always give the same token.
class Sampler {
public:
    explicit Sampler(SamplingOptions options);
    /// Picks among ids < `allowed` (the tokenizer's vocabulary may be smaller than the model's).
    [[nodiscard]] std::uint32_t sample(std::span<const float> logits, std::uint32_t allowed);

private:
    [[nodiscard]] double uniform() noexcept;
    SamplingOptions options_;
    std::uint64_t state_;
    std::vector<std::pair<float, std::uint32_t>> scratch_;
};

}  // namespace blackbox::agent
