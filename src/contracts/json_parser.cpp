// Strict RFC 8259 JSON parser producing a located Node tree.

#include "blackbox/contracts/document.hpp"

#include "text.hpp"

#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace blackbox::contracts {

namespace {

struct JsonFailure {
    Diagnostic diagnostic;
};

constexpr bool is_digit(char c) noexcept { return c >= '0' && c <= '9'; }

constexpr bool is_word_char(char c) noexcept {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || is_digit(c) || c == '_';
}

int hex_digit(char c) noexcept {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

class JsonParser {
public:
    explicit JsonParser(std::string_view text) : text_(text), index_(text) {}

    DocumentResult run() {
        DocumentResult result;
        if (const auto bad = detail::find_invalid_utf8(text_)) {
            result.diagnostics.push_back(Diagnostic{Severity::error, DiagnosticCode::invalid_encoding, {},
                                                    "input is not valid UTF-8", index_.locate(*bad),
                                                    "save the file with UTF-8 encoding"});
            return result;
        }
        try {
            pos_ = detail::has_bom(text_) ? 3 : 0;
            skip_whitespace();
            if (pos_ >= text_.size()) {
                fail(DiagnosticCode::syntax_error, pos_, "document is empty; expected a JSON value");
            }
            Node root = parse_value(0);
            skip_whitespace();
            if (pos_ < text_.size()) {
                fail(DiagnosticCode::syntax_error, pos_,
                     "unexpected " + describe(pos_) + " after the top-level value",
                     "a JSON document contains exactly one value");
            }
            result.root = std::move(root);
        } catch (const JsonFailure& failure) {
            result.diagnostics.push_back(failure.diagnostic);
        }
        return result;
    }

private:
    [[noreturn]] void fail(DiagnosticCode code, std::size_t offset, std::string message,
                           std::string hint = {}) const {
        throw JsonFailure{Diagnostic{Severity::error, code, {}, std::move(message), index_.locate(offset),
                                     std::move(hint)}};
    }

    [[nodiscard]] std::string describe(std::size_t offset) const { return detail::describe_char(text_, offset); }

    [[nodiscard]] std::string where(std::size_t offset) const {
        const SourceLocation location = index_.locate(offset);
        return "line " + std::to_string(location.line) + ", column " + std::to_string(location.column);
    }

    [[nodiscard]] char peek() const noexcept { return pos_ < text_.size() ? text_[pos_] : '\0'; }
    [[nodiscard]] bool at_end() const noexcept { return pos_ >= text_.size(); }

    void skip_whitespace() {
        while (pos_ < text_.size()) {
            const char c = text_[pos_];
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
                ++pos_;
                continue;
            }
            if (c == '/' && pos_ + 1 < text_.size() && (text_[pos_ + 1] == '/' || text_[pos_ + 1] == '*')) {
                fail(DiagnosticCode::syntax_error, pos_, "comments are not allowed in JSON",
                     "remove the comment or use the YAML format, which supports '#' comments");
            }
            break;
        }
    }

    Node parse_value(std::size_t depth) {
        if (depth > kMaxNestingDepth) {
            fail(DiagnosticCode::nesting_too_deep, pos_,
                 "document nesting exceeds the maximum depth of " + std::to_string(kMaxNestingDepth));
        }
        if (at_end()) {
            fail(DiagnosticCode::syntax_error, pos_, "unexpected end of input; expected a value");
        }
        const char c = peek();
        switch (c) {
            case '{':
                return parse_object(depth);
            case '[':
                return parse_array(depth);
            case '"': {
                const SourceLocation location = index_.locate(pos_);
                return Node::make_string(parse_string(), location);
            }
            case '\'':
                fail(DiagnosticCode::syntax_error, pos_, "strings must use double quotes in JSON");
            default:
                break;
        }
        if (c == '-' || is_digit(c)) {
            return parse_number();
        }
        if (is_word_char(c)) {
            return parse_literal();
        }
        fail(DiagnosticCode::syntax_error, pos_, "unexpected " + describe(pos_) + "; expected a value");
    }

    Node parse_literal() {
        const std::size_t start = pos_;
        while (pos_ < text_.size() && is_word_char(text_[pos_])) {
            ++pos_;
        }
        const std::string_view word = text_.substr(start, pos_ - start);
        const SourceLocation location = index_.locate(start);
        if (word == "true") {
            return Node::make_bool(true, location);
        }
        if (word == "false") {
            return Node::make_bool(false, location);
        }
        if (word == "null") {
            return Node::make_null(location);
        }
        fail(DiagnosticCode::syntax_error, start, "invalid literal '" + std::string(word) + "'",
             "JSON literals are lowercase 'true', 'false' and 'null'; strings must be double-quoted");
    }

    Node parse_number() {
        const std::size_t start = pos_;
        if (peek() == '-') {
            ++pos_;
        }
        if (!is_digit(peek())) {
            fail(DiagnosticCode::syntax_error, pos_, "expected a digit, found " + describe(pos_));
        }
        if (peek() == '0' && pos_ + 1 < text_.size() && is_digit(text_[pos_ + 1])) {
            fail(DiagnosticCode::syntax_error, pos_, "leading zeros are not allowed in JSON numbers");
        }
        while (is_digit(peek())) {
            ++pos_;
        }
        bool integral = true;
        if (peek() == '.') {
            integral = false;
            ++pos_;
            if (!is_digit(peek())) {
                fail(DiagnosticCode::syntax_error, pos_, "expected a digit after the decimal point");
            }
            while (is_digit(peek())) {
                ++pos_;
            }
        }
        if (peek() == 'e' || peek() == 'E') {
            integral = false;
            ++pos_;
            if (peek() == '+' || peek() == '-') {
                ++pos_;
            }
            if (!is_digit(peek())) {
                fail(DiagnosticCode::syntax_error, pos_, "expected a digit in the exponent");
            }
            while (is_digit(peek())) {
                ++pos_;
            }
        }
        const std::string_view token = text_.substr(start, pos_ - start);
        const SourceLocation location = index_.locate(start);
        if (integral) {
            if (const auto value = detail::parse_int64(token)) {
                return Node::make_integer(*value, location);
            }
            fail(DiagnosticCode::out_of_range, start,
                 "integer " + std::string(token) + " does not fit in a signed 64-bit integer");
        }
        if (const auto value = detail::parse_double(token)) {
            return Node::make_float(*value, location);
        }
        fail(DiagnosticCode::out_of_range, start,
             "number " + std::string(token) + " is outside the range of a 64-bit float");
    }

    std::uint32_t parse_hex4() {
        if (text_.size() - pos_ < 4) {
            fail(DiagnosticCode::syntax_error, pos_, "expected 4 hexadecimal digits after '\\u'");
        }
        std::uint32_t value = 0;
        for (std::size_t i = 0; i < 4; ++i) {
            const int digit = hex_digit(text_[pos_ + i]);
            if (digit < 0) {
                fail(DiagnosticCode::syntax_error, pos_ + i,
                     "expected a hexadecimal digit in '\\u' escape, found " + describe(pos_ + i));
            }
            value = (value << 4u) | static_cast<std::uint32_t>(digit);
        }
        pos_ += 4;
        return value;
    }

    std::string parse_string() {
        const std::size_t open = pos_;
        ++pos_;
        std::string out;
        while (true) {
            if (at_end()) {
                fail(DiagnosticCode::syntax_error, open, "unterminated string", "add the closing '\"'");
            }
            const char c = text_[pos_];
            if (c == '"') {
                ++pos_;
                return out;
            }
            if (static_cast<unsigned char>(c) < 0x20u) {
                fail(DiagnosticCode::syntax_error, pos_,
                     "control character " + describe(pos_) + " must be escaped inside strings",
                     c == '\n' ? "use '\\n' for a line break; JSON strings cannot span lines" : std::string{});
            }
            if (c != '\\') {
                out.push_back(c);
                ++pos_;
                continue;
            }
            const std::size_t escape = pos_;
            ++pos_;
            if (at_end()) {
                fail(DiagnosticCode::syntax_error, open, "unterminated string");
            }
            const char e = text_[pos_];
            ++pos_;
            switch (e) {
                case '"':
                    out.push_back('"');
                    break;
                case '\\':
                    out.push_back('\\');
                    break;
                case '/':
                    out.push_back('/');
                    break;
                case 'b':
                    out.push_back('\b');
                    break;
                case 'f':
                    out.push_back('\f');
                    break;
                case 'n':
                    out.push_back('\n');
                    break;
                case 'r':
                    out.push_back('\r');
                    break;
                case 't':
                    out.push_back('\t');
                    break;
                case 'u': {
                    std::uint32_t code_point = parse_hex4();
                    if (code_point >= 0xDC00u && code_point <= 0xDFFFu) {
                        fail(DiagnosticCode::syntax_error, escape, "unpaired low surrogate in '\\u' escape");
                    }
                    if (code_point >= 0xD800u && code_point <= 0xDBFFu) {
                        if (text_.substr(pos_, 2) != "\\u") {
                            fail(DiagnosticCode::syntax_error, escape,
                                 "high surrogate must be followed by a '\\u' low surrogate");
                        }
                        pos_ += 2;
                        const std::uint32_t low = parse_hex4();
                        if (low < 0xDC00u || low > 0xDFFFu) {
                            fail(DiagnosticCode::syntax_error, escape,
                                 "high surrogate must be followed by a low surrogate (\\uDC00-\\uDFFF)");
                        }
                        code_point = 0x10000u + ((code_point - 0xD800u) << 10u) + (low - 0xDC00u);
                    }
                    detail::append_utf8(out, static_cast<char32_t>(code_point));
                    break;
                }
                default:
                    fail(DiagnosticCode::syntax_error, escape,
                         "invalid escape sequence '\\" + std::string(1, e) + "'",
                         "valid escapes are \\\" \\\\ \\/ \\b \\f \\n \\r \\t and \\uXXXX");
            }
        }
    }

    Node parse_object(std::size_t depth) {
        const std::size_t open = pos_;
        const SourceLocation location = index_.locate(open);
        ++pos_;
        std::vector<Member> members;
        std::unordered_map<std::string, SourceLocation> seen;
        skip_whitespace();
        if (peek() == '}') {
            ++pos_;
            return Node::make_mapping(std::move(members), location);
        }
        while (true) {
            skip_whitespace();
            if (at_end()) {
                fail(DiagnosticCode::syntax_error, open, "unterminated object", "add the closing '}'");
            }
            if (peek() != '"') {
                if (peek() == '}' && !members.empty()) {
                    fail(DiagnosticCode::syntax_error, pos_, "trailing comma is not allowed in JSON",
                         "remove the ',' before '}'");
                }
                fail(DiagnosticCode::syntax_error, pos_,
                     "expected a double-quoted object key, found " + describe(pos_));
            }
            const std::size_t key_offset = pos_;
            const SourceLocation key_location = index_.locate(key_offset);
            std::string key = parse_string();
            if (const auto it = seen.find(key); it != seen.end()) {
                fail(DiagnosticCode::duplicate_key, key_offset, "duplicate object key '" + key + "'",
                     "first defined at line " + std::to_string(it->second.line) + ", column " +
                         std::to_string(it->second.column));
            }
            seen.emplace(key, key_location);
            skip_whitespace();
            if (peek() != ':') {
                fail(DiagnosticCode::syntax_error, pos_, "expected ':' after object key, found " + describe(pos_));
            }
            ++pos_;
            skip_whitespace();
            Node value = parse_value(depth + 1);
            members.push_back(Member{std::move(key), key_location, std::move(value)});
            skip_whitespace();
            if (peek() == ',') {
                ++pos_;
                continue;
            }
            if (peek() == '}') {
                ++pos_;
                break;
            }
            if (at_end()) {
                fail(DiagnosticCode::syntax_error, open, "unterminated object starting at " + where(open),
                     "add the closing '}'");
            }
            fail(DiagnosticCode::syntax_error, pos_, "expected ',' or '}' after object member, found " + describe(pos_));
        }
        return Node::make_mapping(std::move(members), location);
    }

    Node parse_array(std::size_t depth) {
        const std::size_t open = pos_;
        const SourceLocation location = index_.locate(open);
        ++pos_;
        std::vector<Node> items;
        skip_whitespace();
        if (peek() == ']') {
            ++pos_;
            return Node::make_sequence(std::move(items), location);
        }
        while (true) {
            skip_whitespace();
            if (at_end()) {
                fail(DiagnosticCode::syntax_error, open, "unterminated array", "add the closing ']'");
            }
            if (peek() == ']') {
                fail(DiagnosticCode::syntax_error, pos_, "trailing comma is not allowed in JSON",
                     "remove the ',' before ']'");
            }
            items.push_back(parse_value(depth + 1));
            skip_whitespace();
            if (peek() == ',') {
                ++pos_;
                continue;
            }
            if (peek() == ']') {
                ++pos_;
                break;
            }
            if (at_end()) {
                fail(DiagnosticCode::syntax_error, open, "unterminated array starting at " + where(open),
                     "add the closing ']'");
            }
            fail(DiagnosticCode::syntax_error, pos_, "expected ',' or ']' after array element, found " + describe(pos_));
        }
        return Node::make_sequence(std::move(items), location);
    }

    std::string_view text_;
    detail::LineIndex index_;
    std::size_t pos_{0};
};

}  // namespace

DocumentResult parse_json(std::string_view text) {
    return JsonParser(text).run();
}

}  // namespace blackbox::contracts
