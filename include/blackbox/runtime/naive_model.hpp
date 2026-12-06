#pragma once

// bb-runtime NaiveSequentialModel: the baseline every optimization is measured against, and the
// independent oracle the optimized transformer is tested against.
//
// It is the straightforward implementation: for every token it walks the checkpoint front to
// back with std::ifstream — the embedding row, each layer's nine tensors, the final norm and the
// LM head — reading each tensor into a freshly allocated std::vector<float> (converting BF16/F16
// element by element), computing with plain scalar loops, and throwing the weights away. Its KV
// cache is one contiguous std::vector per layer sized for max_context up front. Nothing overlaps
// I/O with compute, nothing is vectorized, nothing is reused between tokens.
//
// It shares no code with the optimized path beyond the safetensors header parser (used only to
// learn tensor offsets) and the exact scalar BF16/F16 decoders.

#include "blackbox/runtime/safetensors.hpp"
#include "blackbox/runtime/transformer.hpp"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace blackbox::runtime {

class NaiveSequentialModel {
public:
    /// Throws std::system_error / std::invalid_argument when the file cannot be used.
    NaiveSequentialModel(const std::filesystem::path& path, const ModelConfig& config);

    /// Runs one token at the next position; returns the logits.
    [[nodiscard]] std::vector<float> forward(std::uint32_t token);
    void reset() noexcept { position_ = 0; }
    [[nodiscard]] std::uint32_t position() const noexcept { return position_; }
    [[nodiscard]] std::uint64_t bytes_read() const noexcept { return bytes_read_; }
    [[nodiscard]] std::uint64_t kv_bytes() const noexcept;

private:
    [[nodiscard]] std::vector<float> load(const std::string& name);
    [[nodiscard]] std::vector<float> load_row(const std::string& name, std::uint64_t row, std::uint64_t cols);
    [[nodiscard]] std::vector<float> decode(const TensorDescriptor& d, std::uint64_t first, std::uint64_t count);

    ModelConfig config_;
    SafetensorsFile index_;     ///< Header only: where each tensor lives.
    std::ifstream file_;
    std::vector<std::vector<float>> k_cache_;  ///< Per layer: [max_context, kv_dim].
    std::vector<std::vector<float>> v_cache_;
    std::uint32_t position_ = 0;
    std::uint64_t bytes_read_ = 0;
};

}  // namespace blackbox::runtime
