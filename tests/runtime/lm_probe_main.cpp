// blackbox_lm_probe: drives bb-runtime from the Python bb_lm test-suite, so checkpoints exported
// by PyTorch are checked against the real C++ loader, writer and inference engine.
//
//   blackbox_lm_probe info <model.safetensors>
//       Prints the parsed ModelConfig and parameter count, one "key=value" per line.
//   blackbox_lm_probe logits <model.safetensors> <out.f32> <token>...
//       Writes (n + 1) x vocab little-endian float32 rows: rows 0..n-1 are the logits after each
//       token fed one at a time (decode path); row n is the logits of the last token from one
//       batched forward over all tokens in a fresh sequence (prefill path).
//   blackbox_lm_probe reserialize <in.safetensors> <out.safetensors>
//       Parses <in> and writes every tensor and metadata entry back with save_safetensors().
//
// Exit status: 0 success, 1 runtime failure (message on stderr), 2 usage error.

#include "blackbox/runtime/kv_cache.hpp"
#include "blackbox/runtime/safetensors.hpp"
#include "blackbox/runtime/thread_pool.hpp"
#include "blackbox/runtime/transformer.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <fstream>
#include <iostream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace {

using namespace blackbox::runtime;

int usage() {
    std::cerr << "usage: blackbox_lm_probe info <model>\n"
                 "       blackbox_lm_probe logits <model> <out.f32> <token>...\n"
                 "       blackbox_lm_probe reserialize <in> <out>\n";
    return 2;
}

int info(const std::string& model) {
    const SafetensorsFile file = SafetensorsFile::open(model);
    const ModelConfig c = ModelConfig::from_metadata(file.view());
    std::cout << "vocab=" << c.vocab << "\ndim=" << c.dim << "\nlayers=" << c.layers << "\nheads=" << c.heads
              << "\nkv_heads=" << c.kv_heads << "\nffn=" << c.ffn << "\nmax_context=" << c.max_context
              << "\ntie_embeddings=" << (c.tie_embeddings ? "true" : "false") << "\nparameters=" << c.parameters()
              << "\ntensors=" << file->tensors().size() << "\n";
    return 0;
}

int logits(const std::string& model, const std::string& out_path, const std::vector<std::uint32_t>& tokens) {
    const SafetensorsFile file = SafetensorsFile::open(model);
    const ModelConfig config = ModelConfig::from_metadata(file.view());
    if (tokens.empty() || tokens.size() > config.max_context) {
        std::cerr << "need 1.." << config.max_context << " tokens\n";
        return 2;
    }
    constexpr std::uint32_t kBlock = 16;
    KvCacheConfig kc;
    kc.layers = config.layers;
    kc.kv_heads = config.kv_heads;
    kc.head_dim = config.head_dim();
    kc.block_tokens = kBlock;
    kc.max_blocks_per_sequence = (config.max_context + kBlock - 1) / kBlock;
    kc.max_sequences = 2;
    kc.num_blocks = 2 * kc.max_blocks_per_sequence;
    PagedKvCache cache(kc);
    ThreadPool pool(2);
    Transformer engine(config, file, cache, &pool, static_cast<std::uint32_t>(tokens.size()));
    ResidentWeights weights(file, config);

    std::vector<float> rows;
    std::vector<float> logits(config.vocab);
    SeqId stepped = 0;
    if (const std::error_code ec = cache.create(stepped)) {
        throw std::system_error(ec);
    }
    for (const std::uint32_t t : tokens) {
        const std::uint32_t one[] = {t};
        if (const std::error_code ec = engine.forward(stepped, one, weights, logits)) {
            throw std::system_error(ec);
        }
        rows.insert(rows.end(), logits.begin(), logits.end());
    }
    SeqId batched = 0;
    if (const std::error_code ec = cache.create(batched)) {
        throw std::system_error(ec);
    }
    if (const std::error_code ec = engine.forward(batched, tokens, weights, logits)) {
        throw std::system_error(ec);
    }
    rows.insert(rows.end(), logits.begin(), logits.end());

    std::ofstream out(out_path, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(rows.data()), static_cast<std::streamsize>(rows.size() * sizeof(float)));
    if (!out) {
        std::cerr << "cannot write " << out_path << "\n";
        return 1;
    }
    return 0;
}

int reserialize(const std::string& in, const std::string& out) {
    const SafetensorsFile file = SafetensorsFile::open(in);
    std::vector<TensorSource> sources;
    for (const TensorDescriptor& t : file->tensors()) {
        sources.push_back({std::string(t.name), t.dtype, t.shape, t.bytes});
    }
    std::vector<std::pair<std::string, std::string>> metadata;
    for (const auto& [key, value] : file->metadata()) {
        metadata.emplace_back(std::string(key), std::string(value));
    }
    save_safetensors(out, sources, metadata);
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    const std::vector<std::string> args(argv + 1, argv + argc);
    try {
        if (args.size() == 2 && args[0] == "info") {
            return info(args[1]);
        }
        if (args.size() >= 4 && args[0] == "logits") {
            std::vector<std::uint32_t> tokens;
            for (std::size_t i = 3; i < args.size(); ++i) {
                char* end = nullptr;
                const unsigned long v = std::strtoul(args[i].c_str(), &end, 10);
                if (end == args[i].c_str() || *end != '\0' || v > 0xFFFF'FFFFul) {
                    return usage();
                }
                tokens.push_back(static_cast<std::uint32_t>(v));
            }
            return logits(args[1], args[2], tokens);
        }
        if (args.size() == 3 && args[0] == "reserialize") {
            return reserialize(args[1], args[2]);
        }
    } catch (const std::exception& e) {
        std::cerr << "error: " << e.what() << "\n";
        return 1;
    }
    return usage();
}
