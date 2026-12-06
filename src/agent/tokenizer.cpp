// bb-agent Tokenizer: .bbtok I/O and byte-level BPE, mirroring python/bb_lm/tokenizer.

#include "blackbox/agent/tokenizer.hpp"

#include "blackbox/saga/idempotency.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <fstream>
#include <iterator>
#include <set>

namespace blackbox::agent {

namespace {

constexpr std::array<char, 8> kMagic = {'B', 'B', 'T', 'O', 'K', '\0', '\r', '\n'};
constexpr std::uint32_t kFormatVersion = 1;
constexpr std::size_t kHeaderSize = 32;
constexpr std::size_t kDigestSize = 32;
constexpr std::uint32_t kByteTokens = 256;

[[noreturn]] void fail(const std::string& message) { throw TokenizerError("tokenizer: " + message); }

std::uint32_t read_u32(std::span<const std::byte> b, std::size_t at) {
    std::uint32_t v = 0;
    for (std::size_t i = 0; i < 4; ++i) {
        v |= static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(b[at + i])) << (8 * i);
    }
    return v;
}

void put_u32(std::vector<std::byte>& out, std::uint32_t v) {
    for (std::size_t i = 0; i < 4; ++i) {
        out.push_back(static_cast<std::byte>((v >> (8 * i)) & 0xFF));
    }
}

/// "<|" [A-Za-z0-9_/]{1,48} "|>", as python special_tokens.is_valid_special_name.
bool valid_special_name(std::string_view name) {
    if (name.size() < 5 || name.size() > 52 || name.substr(0, 2) != "<|" || name.substr(name.size() - 2) != "|>") {
        return false;
    }
    for (const char c : name.substr(2, name.size() - 4)) {
        const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' ||
                        c == '/';
        if (!ok) {
            return false;
        }
    }
    return true;
}

std::uint64_t pair_key(std::uint32_t left, std::uint32_t right) noexcept {
    return (static_cast<std::uint64_t>(left) << 32) | right;
}

}  // namespace

// --------------------------------------------------------------------------- construction / IO

Tokenizer::Tokenizer(std::vector<std::string> special_tokens, std::vector<std::pair<std::uint32_t, std::uint32_t>> merges,
                     Normalization normalization)
    : specials_(std::move(special_tokens)), merges_(std::move(merges)), normalization_(normalization) {
    build();
}

void Tokenizer::build() {
    if (normalization_ == Normalization::nfkc) {
        fail("NFKC normalization is not supported by the C++ runtime (retrain with NFC or NONE)");
    }
    if (normalization_ != Normalization::none && normalization_ != Normalization::nfc) {
        fail("unknown normalization form");
    }
    if (specials_.empty() || specials_.size() > 255) {
        fail("need 1..255 special tokens");
    }
    std::set<std::string_view> seen;
    for (const std::string& name : specials_) {
        if (!valid_special_name(name)) {
            fail("invalid special token name '" + name + "'");
        }
        if (!seen.insert(name).second) {
            fail("duplicate special token '" + name + "'");
        }
    }
    for (const std::string& a : specials_) {
        for (const std::string& b : specials_) {
            if (a != b && b.find(a) != std::string::npos) {
                fail("special token '" + a + "' is a substring of '" + b + "'");
            }
        }
    }
    byte_base_ = static_cast<std::uint32_t>(specials_.size());
    vocab_.clear();
    vocab_.reserve(specials_.size() + kByteTokens + merges_.size());
    for (const std::string& name : specials_) {
        vocab_.push_back(name);
    }
    for (std::uint32_t b = 0; b < kByteTokens; ++b) {
        vocab_.emplace_back(1, static_cast<char>(b));
    }
    ranks_.clear();
    ranks_.reserve(merges_.size() * 2);
    const std::uint32_t merge_base = byte_base_ + kByteTokens;
    for (std::size_t rank = 0; rank < merges_.size(); ++rank) {
        const auto [left, right] = merges_[rank];
        const std::uint64_t limit = std::uint64_t{merge_base} + rank;
        for (const std::uint32_t operand : {left, right}) {
            if (operand < byte_base_ || operand >= limit) {
                fail("merge " + std::to_string(rank) + " operand " + std::to_string(operand) +
                     " is not a byte or earlier merge token");
            }
        }
        if (!ranks_.emplace(pair_key(left, right), static_cast<std::uint32_t>(rank)).second) {
            fail("merge " + std::to_string(rank) + " duplicates an earlier merge");
        }
        vocab_.push_back(vocab_[left] + vocab_[right]);
    }
}

Tokenizer Tokenizer::load(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        fail("cannot open " + path.string());
    }
    std::vector<char> raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    std::vector<std::byte> bytes(raw.size());
    std::memcpy(bytes.data(), raw.data(), raw.size());
    return from_bytes(bytes);
}

Tokenizer Tokenizer::from_bytes(std::span<const std::byte> bytes) {
    if (bytes.size() < kHeaderSize + kDigestSize) {
        fail("file too short");
    }
    const std::span<const std::byte> body = bytes.first(bytes.size() - kDigestSize);
    if (std::memcmp(body.data(), kMagic.data(), kMagic.size()) != 0) {
        fail("bad magic: not a .bbtok file (or text-mode corrupted)");
    }
    const saga::Digest digest = saga::sha256(body);
    if (std::memcmp(digest.data(), bytes.data() + body.size(), kDigestSize) != 0) {
        fail("SHA-256 mismatch: file is corrupt or truncated");
    }
    const std::uint32_t version = read_u32(body, 8);
    const auto form = std::to_integer<std::uint8_t>(body[12]);
    const auto pretokenizer = std::to_integer<std::uint8_t>(body[13]);
    const bool reserved16 = body[14] != std::byte{0} || body[15] != std::byte{0};
    const std::uint32_t n_special = read_u32(body, 16);
    const std::uint32_t n_merges = read_u32(body, 20);
    const std::uint32_t vocab_size = read_u32(body, 24);
    const std::uint32_t reserved32 = read_u32(body, 28);
    if (version != kFormatVersion) {
        fail("unsupported format version " + std::to_string(version));
    }
    if (reserved16 || reserved32 != 0) {
        fail("reserved header fields must be zero");
    }
    if (form > 2) {
        fail("unknown normalization form " + std::to_string(form));
    }
    if (pretokenizer != kPreTokenizerId) {
        fail("pre-tokenizer " + std::to_string(pretokenizer) + " is not supported");
    }
    if (n_special == 0 || std::uint64_t{vocab_size} != std::uint64_t{n_special} + kByteTokens + n_merges) {
        fail("vocab size does not equal specials + 256 + merges");
    }
    std::size_t pos = kHeaderSize;
    Tokenizer tok;
    for (std::uint32_t i = 0; i < n_special; ++i) {
        if (pos >= body.size()) {
            fail("truncated in special token " + std::to_string(i));
        }
        const std::size_t len = std::to_integer<std::size_t>(body[pos++]);
        if (pos + len > body.size()) {
            fail("truncated in special token " + std::to_string(i));
        }
        std::string name(len, '\0');
        std::memcpy(name.data(), body.data() + pos, len);
        pos += len;
        tok.specials_.push_back(std::move(name));
    }
    if (body.size() - pos != std::uint64_t{n_merges} * 8) {
        fail("merge table length does not match the header");
    }
    tok.merges_.reserve(n_merges);
    for (std::uint32_t i = 0; i < n_merges; ++i, pos += 8) {
        tok.merges_.emplace_back(read_u32(body, pos), read_u32(body, pos + 4));
    }
    tok.normalization_ = static_cast<Normalization>(form);
    tok.build();
    return tok;
}

std::vector<std::byte> Tokenizer::to_bytes() const {
    std::vector<std::byte> out;
    for (const char c : kMagic) {
        out.push_back(static_cast<std::byte>(c));
    }
    put_u32(out, kFormatVersion);
    out.push_back(static_cast<std::byte>(normalization_));
    out.push_back(static_cast<std::byte>(kPreTokenizerId));
    out.push_back(std::byte{0});
    out.push_back(std::byte{0});
    put_u32(out, byte_base_);
    put_u32(out, static_cast<std::uint32_t>(merges_.size()));
    put_u32(out, vocab_size());
    put_u32(out, 0);
    for (const std::string& name : specials_) {
        out.push_back(static_cast<std::byte>(name.size()));
        for (const char c : name) {
            out.push_back(static_cast<std::byte>(c));
        }
    }
    for (const auto& [left, right] : merges_) {
        put_u32(out, left);
        put_u32(out, right);
    }
    const saga::Digest digest = saga::sha256(out);
    out.insert(out.end(), digest.begin(), digest.end());
    return out;
}

// ---------------------------------------------------------------------------------- lookups

std::uint32_t Tokenizer::special_id(std::string_view name) const {
    for (std::size_t i = 0; i < specials_.size(); ++i) {
        if (specials_[i] == name) {
            return static_cast<std::uint32_t>(i);
        }
    }
    fail("unknown special token '" + std::string(name) + "'");
}

bool Tokenizer::has_special(std::string_view name) const noexcept {
    return std::find(specials_.begin(), specials_.end(), name) != specials_.end();
}

std::string_view Tokenizer::token_bytes(std::uint32_t id) const {
    if (id >= vocab_.size()) {
        fail("token id " + std::to_string(id) + " outside the vocabulary of " + std::to_string(vocab_.size()));
    }
    return vocab_[id];
}

// --------------------------------------------------------------------------------- encoding

void Tokenizer::bpe(std::string_view chunk, std::vector<std::uint32_t>& out) const {
    std::vector<std::uint32_t> ids;
    ids.reserve(chunk.size());
    for (const char c : chunk) {
        ids.push_back(byte_base_ + static_cast<unsigned char>(c));
    }
    const std::uint32_t merge_base = byte_base_ + kByteTokens;
    std::vector<std::uint32_t> next;
    while (ids.size() >= 2) {
        std::uint32_t best = UINT32_MAX;
        for (std::size_t i = 0; i + 1 < ids.size(); ++i) {
            const auto it = ranks_.find(pair_key(ids[i], ids[i + 1]));
            if (it != ranks_.end() && it->second < best) {
                best = it->second;
            }
        }
        if (best == UINT32_MAX) {
            break;
        }
        const auto [left, right] = merges_[best];
        next.clear();
        for (std::size_t i = 0; i < ids.size();) {
            if (i + 1 < ids.size() && ids[i] == left && ids[i + 1] == right) {
                next.push_back(merge_base + best);
                i += 2;
            } else {
                next.push_back(ids[i]);
                ++i;
            }
        }
        ids.swap(next);
    }
    out.insert(out.end(), ids.begin(), ids.end());
}

void Tokenizer::encode_segment(std::string_view utf8, std::vector<std::uint32_t>& out) const {
    if (utf8.empty()) {
        return;
    }
    std::u32string text;
    if (!utf8_decode(utf8, text)) {
        fail("input is not well-formed UTF-8");
    }
    const bool ascii = std::all_of(text.begin(), text.end(), [](char32_t c) { return c < 0x80; });
    if (normalization_ == Normalization::nfc && !ascii) {
        text = normalize_nfc(text);
    }
    std::string chunk;
    for (const auto& [begin, end] : pretokenize(text)) {
        chunk.clear();
        for (std::size_t i = begin; i < end; ++i) {
            utf8_append(chunk, text[i]);
        }
        bpe(chunk, out);
    }
}

std::vector<std::uint32_t> Tokenizer::encode(std::string_view utf8, SpecialMode mode) const {
    std::vector<std::uint32_t> out;
    std::u32string check;
    if (!utf8_decode(utf8, check)) {
        fail("input is not well-formed UTF-8");
    }
    // Leftmost special spelling, longest at a position (names are never substrings of each
    // other, so at most one matches anyway).
    std::size_t pos = 0;
    std::size_t scan = 0;
    while (true) {
        const std::size_t at = utf8.find("<|", scan);
        if (at == std::string_view::npos) {
            break;
        }
        std::size_t matched = 0;
        std::uint32_t id = 0;
        for (std::size_t i = 0; i < specials_.size(); ++i) {
            if (utf8.substr(at, specials_[i].size()) == specials_[i] && specials_[i].size() > matched) {
                matched = specials_[i].size();
                id = static_cast<std::uint32_t>(i);
            }
        }
        if (matched == 0) {
            scan = at + 1;
            continue;
        }
        if (mode == SpecialMode::reject) {
            fail("text contains the special token " + specials_[id] + " at byte " + std::to_string(at));
        }
        if (mode == SpecialMode::allow) {
            encode_segment(utf8.substr(pos, at - pos), out);
            out.push_back(id);
            pos = at + matched;
        }
        scan = at + matched;
    }
    encode_segment(utf8.substr(pos), out);
    return out;
}

// --------------------------------------------------------------------------------- decoding

std::string Tokenizer::decode(std::span<const std::uint32_t> ids, bool skip_special) const {
    std::string out;
    for (const std::uint32_t id : ids) {
        const std::string_view bytes = token_bytes(id);
        if (skip_special && is_special(id)) {
            continue;
        }
        out.append(bytes);
    }
    return out;
}

std::string Tokenizer::decode_text(std::span<const std::uint32_t> ids, bool skip_special) const {
    return utf8_sanitize(decode(ids, skip_special));
}

}  // namespace blackbox::agent
