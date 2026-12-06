#pragma once

// bb-agent tokenizer: the C++ twin of python/bb_lm/tokenizer, so a model trained with bb-lm
// can be prompted, and its output parsed, inside bb-runtime with no Python in the loop.
//
// It reads the canonical .bbtok file (layout in python/bb_lm/tokenizer/serialization.py:
// magic "BBTOK\0\r\n", header, special names, merge table, SHA-256 trailer) with the same
// strict validation, and it encodes byte-for-byte like the Python tokenizer:
//
//   text --split on allowed special spellings--> segments
//        --normalize (NFC or none)--> --pre-tokenize (GPT-4-style rules)--> chunks
//        --byte-level BPE (lowest-rank pair first)--> ids
//
// The Unicode data (letter / number / whitespace classes, canonical decompositions,
// compositions and combining classes) is generated from Python's unicodedata into
// src/agent/unicode_tables.inc, and python/tests/test_agent_parity.py fuzzes both encoders
// against each other. NFKC tokenizers are refused at load time (the compatibility tables are
// not carried); NFC and NONE are supported.
//
// Encoding takes UTF-8 and rejects ill-formed input (overlongs, surrogates, truncated
// sequences) rather than guessing. decode() returns raw bytes, since a model can emit any id
// sequence; decode_text() replaces ill-formed bytes with U+FFFD the way Python's "replace"
// error handler does (one U+FFFD per maximal ill-formed subpart).
//
// Thread-safe: a Tokenizer is immutable after construction.

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace blackbox::agent {

class TokenizerError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

enum class Normalization : std::uint8_t { none = 0, nfc = 1, nfkc = 2 };

/// How encode() treats text that spells a special token ("<|tool_call|>").
enum class SpecialMode : std::uint8_t {
    as_text,  ///< Encode it as ordinary bytes (never a control token). Untrusted text.
    reject,   ///< Throw TokenizerError. For text that must not mention control tokens.
    allow,    ///< Emit the special id. Only for trusted, template-built text.
};

class Tokenizer {
public:
    static constexpr std::uint32_t kPreTokenizerId = 1;

    /// Reads and validates a .bbtok file. Throws TokenizerError.
    [[nodiscard]] static Tokenizer load(const std::filesystem::path& path);
    [[nodiscard]] static Tokenizer from_bytes(std::span<const std::byte> bytes);
    /// Builds a tokenizer directly (validated like a loaded file).
    Tokenizer(std::vector<std::string> special_tokens, std::vector<std::pair<std::uint32_t, std::uint32_t>> merges,
              Normalization normalization);

    /// The canonical .bbtok bytes (deterministic; from_bytes(to_bytes()) is identical).
    [[nodiscard]] std::vector<std::byte> to_bytes() const;

    [[nodiscard]] std::uint32_t vocab_size() const noexcept { return static_cast<std::uint32_t>(vocab_.size()); }
    [[nodiscard]] std::uint32_t byte_base() const noexcept { return byte_base_; }
    [[nodiscard]] Normalization normalization() const noexcept { return normalization_; }
    [[nodiscard]] const std::vector<std::string>& special_tokens() const noexcept { return specials_; }
    [[nodiscard]] const std::vector<std::pair<std::uint32_t, std::uint32_t>>& merges() const noexcept { return merges_; }

    [[nodiscard]] bool is_special(std::uint32_t id) const noexcept { return id < byte_base_; }
    /// Id of a special token name; throws TokenizerError if this tokenizer lacks it.
    [[nodiscard]] std::uint32_t special_id(std::string_view name) const;
    [[nodiscard]] bool has_special(std::string_view name) const noexcept;
    /// Raw bytes of a token (a special token's bytes are its name). Throws for an invalid id.
    [[nodiscard]] std::string_view token_bytes(std::uint32_t id) const;

    /// Throws TokenizerError for ill-formed UTF-8, or a special spelling under SpecialMode::reject.
    [[nodiscard]] std::vector<std::uint32_t> encode(std::string_view utf8, SpecialMode mode) const;

    /// Concatenated token bytes (may be ill-formed UTF-8). Throws for an id outside the vocabulary.
    [[nodiscard]] std::string decode(std::span<const std::uint32_t> ids, bool skip_special = false) const;
    /// decode() with ill-formed UTF-8 replaced by U+FFFD.
    [[nodiscard]] std::string decode_text(std::span<const std::uint32_t> ids, bool skip_special = false) const;

private:
    Tokenizer() = default;
    void build();
    void encode_segment(std::string_view utf8, std::vector<std::uint32_t>& out) const;
    void bpe(std::string_view chunk, std::vector<std::uint32_t>& out) const;

    std::vector<std::string> specials_;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> merges_;
    Normalization normalization_{Normalization::nfc};
    std::uint32_t byte_base_{0};
    std::vector<std::string> vocab_;
    std::unordered_map<std::uint64_t, std::uint32_t> ranks_;  ///< (left << 32 | right) -> rank
};

// ------------------------------------------------------------------------------- text primitives
// Exposed for tests and for callers that need the same text handling as the tokenizer.

/// Strict UTF-8 -> code points; nullopt-like failure is reported by returning false.
[[nodiscard]] bool utf8_decode(std::string_view utf8, std::u32string& out);
void utf8_append(std::string& out, char32_t cp);
/// Python bytes.decode("utf-8", errors="replace").
[[nodiscard]] std::string utf8_sanitize(std::string_view bytes);
/// Canonical composition (NFC), as unicodedata.normalize("NFC", ...).
[[nodiscard]] std::u32string normalize_nfc(const std::u32string& text);
/// Pre-tokenizer chunks as [begin, end) offsets into `text`.
[[nodiscard]] std::vector<std::pair<std::size_t, std::size_t>> pretokenize(const std::u32string& text);
/// The Unicode version the tables were generated from.
[[nodiscard]] std::string_view unicode_version() noexcept;

}  // namespace blackbox::agent
