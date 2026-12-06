// Unicode text handling for the bb-agent tokenizer: strict UTF-8, NFC (UAX #15) and the
// GPT-4-style pre-tokenizer, all driven by tables generated from Python's unicodedata so the
// C++ and Python tokenizers split and normalize identically.

#include "blackbox/agent/tokenizer.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <iterator>

namespace blackbox::agent {

namespace {

struct CodePointRange {
    char32_t first;
    char32_t last;
};

struct CombiningClassRange {
    char32_t first;
    char32_t last;
    std::uint8_t ccc;
};

struct Decomposition {
    char32_t code_point;
    std::uint32_t offset;
    std::uint32_t length;
};

struct Composition {
    char32_t first;
    char32_t second;
    char32_t composite;
};

#include "unicode_tables.inc"

template <std::size_t N>
bool in_ranges(const CodePointRange (&table)[N], char32_t cp) noexcept {
    const auto* it = std::upper_bound(std::begin(table), std::end(table), cp,
                                      [](char32_t v, const CodePointRange& r) { return v < r.first; });
    return it != std::begin(table) && cp <= std::prev(it)->last;
}

bool is_letter(char32_t cp) noexcept { return in_ranges(kLetterRanges, cp); }
bool is_number(char32_t cp) noexcept { return in_ranges(kNumberRanges, cp); }
bool is_space(char32_t cp) noexcept {
    return std::binary_search(std::begin(kSpaceCodePoints), std::end(kSpaceCodePoints), cp);
}
bool is_other(char32_t cp) noexcept { return !is_letter(cp) && !is_number(cp) && !is_space(cp); }
bool is_newline(char32_t cp) noexcept { return cp == U'\r' || cp == U'\n'; }

std::uint8_t combining_class(char32_t cp) noexcept {
    if (cp < 0x300) {
        return 0;
    }
    const auto* it = std::upper_bound(std::begin(kCombiningClasses), std::end(kCombiningClasses), cp,
                                      [](char32_t v, const CombiningClassRange& r) { return v < r.first; });
    if (it == std::begin(kCombiningClasses)) {
        return 0;
    }
    --it;
    return cp <= it->last ? it->ccc : 0;
}

// Hangul syllable algorithm (Unicode ch. 3.12).
constexpr char32_t kSBase = 0xAC00, kLBase = 0x1100, kVBase = 0x1161, kTBase = 0x11A7;
constexpr char32_t kLCount = 19, kVCount = 21, kTCount = 28, kNCount = kVCount * kTCount, kSCount = kLCount * kNCount;

void decompose_into(char32_t cp, std::u32string& out) {
    if (cp >= kSBase && cp < kSBase + kSCount) {
        const char32_t s = cp - kSBase;
        out.push_back(kLBase + s / kNCount);
        out.push_back(kVBase + (s % kNCount) / kTCount);
        if (s % kTCount != 0) {
            out.push_back(kTBase + s % kTCount);
        }
        return;
    }
    const auto* it = std::lower_bound(std::begin(kDecompositions), std::end(kDecompositions), cp,
                                      [](const Decomposition& d, char32_t v) { return d.code_point < v; });
    if (it != std::end(kDecompositions) && it->code_point == cp) {
        out.append(kDecompPool + it->offset, kDecompPool + it->offset + it->length);
    } else {
        out.push_back(cp);
    }
}

/// The primary composite of (a, b), or 0.
char32_t compose(char32_t a, char32_t b) noexcept {
    if (a >= kLBase && a < kLBase + kLCount && b >= kVBase && b < kVBase + kVCount) {
        return kSBase + ((a - kLBase) * kVCount + (b - kVBase)) * kTCount;
    }
    if (a >= kSBase && a < kSBase + kSCount && (a - kSBase) % kTCount == 0 && b > kTBase && b < kTBase + kTCount) {
        return a + (b - kTBase);
    }
    const auto* it = std::lower_bound(std::begin(kCompositions), std::end(kCompositions), std::pair{a, b},
                                      [](const Composition& c, const std::pair<char32_t, char32_t>& key) {
                                          return c.first != key.first ? c.first < key.first : c.second < key.second;
                                      });
    if (it != std::end(kCompositions) && it->first == a && it->second == b) {
        return it->composite;
    }
    return 0;
}

}  // namespace

std::string_view unicode_version() noexcept { return kUnicodeVersion; }

// ------------------------------------------------------------------------------------- UTF-8

bool utf8_decode(std::string_view utf8, std::u32string& out) {
    out.clear();
    out.reserve(utf8.size());
    const auto* s = reinterpret_cast<const unsigned char*>(utf8.data());
    const std::size_t n = utf8.size();
    std::size_t i = 0;
    while (i < n) {
        const unsigned char b = s[i];
        if (b < 0x80) {
            out.push_back(b);
            ++i;
            continue;
        }
        std::size_t need = 0;
        unsigned char lo = 0x80, hi = 0xBF;
        char32_t cp = 0;
        if (b >= 0xC2 && b <= 0xDF) {
            need = 1;
            cp = b & 0x1F;
        } else if (b >= 0xE0 && b <= 0xEF) {
            need = 2;
            cp = b & 0x0F;
            if (b == 0xE0) {
                lo = 0xA0;
            } else if (b == 0xED) {
                hi = 0x9F;  // excludes surrogates
            }
        } else if (b >= 0xF0 && b <= 0xF4) {
            need = 3;
            cp = b & 0x07;
            if (b == 0xF0) {
                lo = 0x90;
            } else if (b == 0xF4) {
                hi = 0x8F;
            }
        } else {
            return false;
        }
        for (std::size_t k = 1; k <= need; ++k) {
            if (i + k >= n) {
                return false;
            }
            const unsigned char c = s[i + k];
            const unsigned char l = k == 1 ? lo : 0x80;
            const unsigned char h = k == 1 ? hi : 0xBF;
            if (c < l || c > h) {
                return false;
            }
            cp = (cp << 6) | (c & 0x3F);
        }
        out.push_back(cp);
        i += need + 1;
    }
    return true;
}

void utf8_append(std::string& out, char32_t cp) {
    if (cp < 0x80) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

std::string utf8_sanitize(std::string_view bytes) {
    std::string out;
    out.reserve(bytes.size());
    const auto* s = reinterpret_cast<const unsigned char*>(bytes.data());
    const std::size_t n = bytes.size();
    std::size_t i = 0;
    const auto replacement = [&] { utf8_append(out, 0xFFFD); };
    while (i < n) {
        const unsigned char b = s[i];
        if (b < 0x80) {
            out.push_back(static_cast<char>(b));
            ++i;
            continue;
        }
        std::size_t need = 0;
        unsigned char lo = 0x80, hi = 0xBF;
        if (b >= 0xC2 && b <= 0xDF) {
            need = 1;
        } else if (b >= 0xE0 && b <= 0xEF) {
            need = 2;
            lo = b == 0xE0 ? 0xA0 : 0x80;
            hi = b == 0xED ? 0x9F : 0xBF;
        } else if (b >= 0xF0 && b <= 0xF4) {
            need = 3;
            lo = b == 0xF0 ? 0x90 : 0x80;
            hi = b == 0xF4 ? 0x8F : 0xBF;
        } else {
            replacement();
            ++i;
            continue;
        }
        // Consume the longest valid prefix of the sequence; a complete one is copied, an
        // incomplete one (the maximal ill-formed subpart) becomes a single U+FFFD.
        std::size_t j = i + 1;
        std::size_t k = 0;
        while (k < need && j < n) {
            const unsigned char c = s[j];
            const unsigned char l = k == 0 ? lo : 0x80;
            const unsigned char h = k == 0 ? hi : 0xBF;
            if (c < l || c > h) {
                break;
            }
            ++j;
            ++k;
        }
        if (k == need) {
            out.append(bytes.substr(i, j - i));
        } else {
            replacement();
        }
        i = j;
    }
    return out;
}

// --------------------------------------------------------------------------------------- NFC

std::u32string normalize_nfc(const std::u32string& text) {
    // 1. Full canonical decomposition.
    std::u32string buf;
    buf.reserve(text.size() + text.size() / 4);
    for (const char32_t cp : text) {
        decompose_into(cp, buf);
    }
    // 2. Canonical ordering: stable sort of each run of non-starters by combining class.
    std::vector<std::uint8_t> cls(buf.size());
    for (std::size_t i = 0; i < buf.size(); ++i) {
        cls[i] = combining_class(buf[i]);
    }
    for (std::size_t i = 1; i < buf.size(); ++i) {
        if (cls[i] == 0) {
            continue;
        }
        std::size_t j = i;
        while (j > 0 && cls[j - 1] > cls[j]) {
            std::swap(buf[j - 1], buf[j]);
            std::swap(cls[j - 1], cls[j]);
            --j;
        }
    }
    if (buf.empty()) {
        return buf;
    }
    // 3. Canonical composition (the Unicode sample algorithm).
    std::size_t starter_pos = 0;
    char32_t starter = buf[0];
    int last_class = cls[0] == 0 ? 0 : 256;
    std::size_t out = 1;
    for (std::size_t i = 1; i < buf.size(); ++i) {
        const char32_t ch = buf[i];
        const int ch_class = cls[i];
        const char32_t composite = compose(starter, ch);
        if (composite != 0 && (last_class < ch_class || last_class == 0)) {
            buf[starter_pos] = composite;
            starter = composite;
            continue;
        }
        if (ch_class == 0) {
            starter_pos = out;
            starter = ch;
        }
        last_class = ch_class;
        buf[out++] = ch;
    }
    buf.resize(out);
    return buf;
}

// ----------------------------------------------------------------------------- pre-tokenizer

std::vector<std::pair<std::size_t, std::size_t>> pretokenize(const std::u32string& text) {
    std::vector<std::pair<std::size_t, std::size_t>> chunks;
    const std::size_t n = text.size();
    const auto run = [&](std::size_t i, auto pred) {
        while (i < n && pred(text[i])) {
            ++i;
        }
        return i;
    };
    std::size_t i = 0;
    while (i < n) {
        const char32_t ch = text[i];
        std::size_t end = 0;
        // 1. Contractions 's 't 're 've 'm 'll 'd, ASCII case-insensitive, first in that order.
        if (ch == U'\'') {
            static constexpr std::array<std::u32string_view, 7> kSuffixes = {U"s", U"t", U"re", U"ve", U"m", U"ll",
                                                                            U"d"};
            for (const std::u32string_view suffix : kSuffixes) {
                if (i + 1 + suffix.size() > n) {
                    continue;
                }
                bool match = true;
                for (std::size_t k = 0; k < suffix.size(); ++k) {
                    const char32_t c = text[i + 1 + k];
                    const char32_t lower = (c >= U'A' && c <= U'Z') ? c + 32 : c;
                    if (lower != suffix[k]) {
                        match = false;
                        break;
                    }
                }
                if (match) {
                    end = i + 1 + suffix.size();
                    break;
                }
            }
        }
        if (end == 0) {
            if (is_letter(ch)) {
                // 2a. A letter run.
                end = run(i, is_letter);
            } else if (!is_newline(ch) && !is_number(ch) && i + 1 < n && is_letter(text[i + 1])) {
                // 2b. One non-letter, non-digit, non-newline prefix, then letters.
                end = run(i + 1, is_letter);
            } else if (is_number(ch)) {
                // 3. One to three digits.
                end = i;
                while (end < n && end - i < 3 && is_number(text[end])) {
                    ++end;
                }
            } else {
                // 4. Optional space, symbols, then newlines.
                const std::size_t start = (ch == U' ' && i + 1 < n && is_other(text[i + 1])) ? i + 1 : i;
                if (is_other(text[start])) {
                    end = run(run(start, is_other), is_newline);
                } else {
                    // Whitespace rules 5-7.
                    const std::size_t j = run(i, is_space);
                    std::size_t last_newline = n;
                    for (std::size_t k = i; k < j; ++k) {
                        if (is_newline(text[k])) {
                            last_newline = k;
                        }
                    }
                    if (last_newline != n) {
                        end = last_newline + 1;  // 5. \s*[\r\n]+
                    } else if (j == n) {
                        end = j;                 // 6. trailing whitespace
                    } else if (j - 1 > i) {
                        end = j - 1;             // 6. leave the last space to prefix the next chunk
                    } else {
                        end = j;                 // 7. \s+
                    }
                }
            }
        }
        chunks.emplace_back(i, end);
        i = end;
    }
    return chunks;
}

}  // namespace blackbox::agent
