#include "text.hpp"

#include <cstddef>

namespace blackbox::nl2sql::detail {

std::string lower(std::string_view text) {
    std::string out(text);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return out;
}

std::string normalize_phrase(std::string_view text) {
    std::string out;
    bool space = false;
    for (const char raw : text) {
        const char c = (raw >= 'A' && raw <= 'Z') ? static_cast<char>(raw - 'A' + 'a') : raw;
        if (c == '_' || c == ' ' || c == '\t' || c == '\n' || c == '\r') {
            space = !out.empty();
            continue;
        }
        if (space) {
            out.push_back(' ');
            space = false;
        }
        out.push_back(c);
    }
    return out;
}

namespace {

bool vowel(char c) noexcept { return c == 'a' || c == 'e' || c == 'i' || c == 'o' || c == 'u'; }

bool ends_with(std::string_view s, std::string_view suffix) noexcept {
    return s.size() >= suffix.size() && s.substr(s.size() - suffix.size()) == suffix;
}

/// Applies `f` to the last word of `phrase`.
template <typename F>
std::string on_last_word(std::string_view phrase, F&& f) {
    const std::size_t space = phrase.rfind(' ');
    const std::size_t start = space == std::string_view::npos ? 0 : space + 1;
    return std::string(phrase.substr(0, start)) + f(phrase.substr(start));
}

}  // namespace

std::string singular(std::string_view phrase) {
    return on_last_word(phrase, [](std::string_view w) -> std::string {
        if (w.size() > 3 && ends_with(w, "ies") && !vowel(w[w.size() - 4])) {
            return std::string(w.substr(0, w.size() - 3)) + "y";
        }
        for (const std::string_view suffix : {"sses", "shes", "ches", "xes", "zes", "uses"}) {
            if (w.size() > suffix.size() && ends_with(w, suffix)) {
                return std::string(w.substr(0, w.size() - 2));
            }
        }
        if (w.size() > 1 && ends_with(w, "s") && !ends_with(w, "ss") && !ends_with(w, "us") && !ends_with(w, "is")) {
            return std::string(w.substr(0, w.size() - 1));
        }
        return std::string(w);
    });
}

std::string plural(std::string_view phrase) {
    return on_last_word(phrase, [](std::string_view w) -> std::string {
        if (w.empty()) {
            return std::string(w);
        }
        if (w.size() > 1 && ends_with(w, "y") && !vowel(w[w.size() - 2])) {
            return std::string(w.substr(0, w.size() - 1)) + "ies";
        }
        for (const std::string_view suffix : {"s", "x", "z", "ch", "sh"}) {
            if (ends_with(w, suffix)) {
                return std::string(w) + "es";
            }
        }
        return std::string(w) + "s";
    });
}

std::vector<std::string> words(std::string_view phrase) {
    std::vector<std::string> out;
    std::size_t start = 0;
    while (start <= phrase.size()) {
        const std::size_t space = phrase.find(' ', start);
        const std::size_t end = space == std::string_view::npos ? phrase.size() : space;
        if (end > start) {
            out.emplace_back(phrase.substr(start, end - start));
        }
        if (space == std::string_view::npos) {
            break;
        }
        start = space + 1;
    }
    return out;
}

}  // namespace blackbox::nl2sql::detail
