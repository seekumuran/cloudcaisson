// Strict YAML 1.2 subset parser producing a located Node tree. See document.hpp for the
// supported subset. Block structure is parsed line by line; flow collections and quoted
// scalars are parsed directly from the character stream and may span lines.

#include "blackbox/contracts/document.hpp"

#include "text.hpp"

#include <charconv>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

namespace blackbox::contracts {

namespace {

struct YamlFailure {
    Diagnostic diagnostic;
};

constexpr bool is_blank(char c) noexcept { return c == ' ' || c == '\t'; }
constexpr bool is_break(char c) noexcept { return c == '\n' || c == '\r'; }
constexpr bool is_digit(char c) noexcept { return c >= '0' && c <= '9'; }
constexpr bool is_octal(char c) noexcept { return c >= '0' && c <= '7'; }
constexpr bool is_hex(char c) noexcept {
    return is_digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}
constexpr bool is_flow_indicator(char c) noexcept {
    return c == ',' || c == '[' || c == ']' || c == '{' || c == '}';
}

unsigned hex_value(char c) noexcept {
    if (is_digit(c)) {
        return static_cast<unsigned>(c - '0');
    }
    if (c >= 'a' && c <= 'f') {
        return static_cast<unsigned>(c - 'a' + 10);
    }
    return static_cast<unsigned>(c - 'A' + 10);
}

bool all_of(std::string_view text, bool (*predicate)(char) noexcept) noexcept {
    if (text.empty()) {
        return false;
    }
    for (const char c : text) {
        if (!predicate(c)) {
            return false;
        }
    }
    return true;
}

bool is_decimal_integer(std::string_view text) noexcept {
    if (!text.empty() && (text.front() == '+' || text.front() == '-')) {
        text.remove_prefix(1);
    }
    return all_of(text, is_digit);
}

// YAML 1.2 core schema float: [-+]?(\.[0-9]+|[0-9]+(\.[0-9]*)?)([eE][-+]?[0-9]+)?
// (integers are matched earlier, so a '.' or an exponent is required here).
bool is_core_float(std::string_view text) noexcept {
    std::size_t i = 0;
    const std::size_t n = text.size();
    if (i < n && (text[i] == '+' || text[i] == '-')) {
        ++i;
    }
    std::size_t integer_digits = 0;
    while (i < n && is_digit(text[i])) {
        ++i;
        ++integer_digits;
    }
    bool dot = false;
    std::size_t fraction_digits = 0;
    if (i < n && text[i] == '.') {
        dot = true;
        ++i;
        while (i < n && is_digit(text[i])) {
            ++i;
            ++fraction_digits;
        }
    }
    if (integer_digits == 0 && fraction_digits == 0) {
        return false;
    }
    bool exponent = false;
    if (i < n && (text[i] == 'e' || text[i] == 'E')) {
        exponent = true;
        ++i;
        if (i < n && (text[i] == '+' || text[i] == '-')) {
            ++i;
        }
        std::size_t exponent_digits = 0;
        while (i < n && is_digit(text[i])) {
            ++i;
            ++exponent_digits;
        }
        if (exponent_digits == 0) {
            return false;
        }
    }
    return i == n && (dot || exponent);
}

std::string_view trim_trailing_blanks(std::string_view text) noexcept {
    while (!text.empty() && is_blank(text.back())) {
        text.remove_suffix(1);
    }
    return text;
}

class YamlParser {
public:
    explicit YamlParser(std::string_view text) : text_(text), index_(text) {}

    DocumentResult run() {
        DocumentResult result;
        if (const auto bad = detail::find_invalid_utf8(text_)) {
            result.diagnostics.push_back(Diagnostic{Severity::error, DiagnosticCode::invalid_encoding, {},
                                                    "input is not valid UTF-8", index_.locate(*bad),
                                                    "save the file with UTF-8 encoding"});
            return result;
        }
        try {
            check_characters();
            build_lines();
            result.root = parse_document();
        } catch (const YamlFailure& failure) {
            result.diagnostics.push_back(failure.diagnostic);
        }
        return result;
    }

private:
    struct Line {
        std::size_t begin{0};    // first byte of the line (after a BOM on line 0)
        std::size_t end{0};      // one past the last byte, excluding the terminator
        std::size_t content{0};  // first significant byte; moved forward for compact "- key:" entries
        bool blank{true};        // empty, whitespace-only or comment-only
        bool tab_indent{false};  // a tab appears in the indentation before content
    };

    // ---------------------------------------------------------------- utilities

    [[noreturn]] void fail(DiagnosticCode code, std::size_t offset, std::string message,
                           std::string hint = {}) const {
        throw YamlFailure{Diagnostic{Severity::error, code, {}, std::move(message), index_.locate(offset),
                                     std::move(hint)}};
    }

    [[nodiscard]] SourceLocation locate(std::size_t offset) const noexcept { return index_.locate(offset); }
    [[nodiscard]] std::string describe(std::size_t offset) const { return detail::describe_char(text_, offset); }
    [[nodiscard]] char at(std::size_t offset) const noexcept {
        return offset < text_.size() ? text_[offset] : '\0';
    }
    [[nodiscard]] bool ends_token(std::size_t offset) const noexcept {
        const char c = at(offset);
        return c == '\0' || is_blank(c) || is_break(c);
    }
    [[nodiscard]] static std::size_t indent_of(const Line& line) noexcept { return line.content - line.begin; }
    [[nodiscard]] bool at_end() const noexcept { return cur_ >= lines_.size(); }

    void check_depth(std::size_t depth, std::size_t offset) const {
        if (depth > kMaxNestingDepth) {
            fail(DiagnosticCode::nesting_too_deep, offset,
                 "document nesting exceeds the maximum depth of " + std::to_string(kMaxNestingDepth));
        }
    }

    void check_characters() const {
        for (std::size_t i = 0; i < text_.size(); ++i) {
            const auto c = static_cast<unsigned char>(text_[i]);
            if ((c < 0x20u && c != '\t' && c != '\n' && c != '\r') || c == 0x7Fu) {
                fail(DiagnosticCode::syntax_error, i, "control character " + describe(i) + " is not allowed in YAML",
                     "use a double-quoted string with an escape sequence instead");
            }
        }
    }

    void build_lines() {
        lines_.reserve(index_.line_count());
        for (std::size_t i = 0; i < index_.line_count(); ++i) {
            Line line;
            line.begin = index_.line_begin(i);
            line.end = index_.line_end(i);
            std::size_t spaces = line.begin;
            while (spaces < line.end && text_[spaces] == ' ') {
                ++spaces;
            }
            std::size_t content = spaces;
            while (content < line.end && is_blank(text_[content])) {
                ++content;
            }
            line.content = content;
            line.blank = content == line.end || text_[content] == '#';
            line.tab_indent = !line.blank && content != spaces;
            lines_.push_back(line);
        }
    }

    void skip_blank() {
        while (cur_ < lines_.size() && lines_[cur_].blank) {
            ++cur_;
        }
        if (cur_ < lines_.size() && lines_[cur_].tab_indent) {
            std::size_t tab = lines_[cur_].begin;
            while (text_[tab] == ' ') {
                ++tab;
            }
            fail(DiagnosticCode::syntax_error, tab, "tab characters are not allowed in indentation",
                 "indent with spaces only");
        }
    }

    [[nodiscard]] bool is_marker(const Line& line, std::string_view marker) const noexcept {
        return line.content == line.begin && text_.substr(line.begin, 3) == marker &&
               (line.begin + 3 == line.end || is_blank(text_[line.begin + 3]));
    }

    [[nodiscard]] bool is_any_marker(const Line& line) const noexcept {
        return is_marker(line, "---") || is_marker(line, "...");
    }

    // A document marker at the start of a physical line (used inside multi-line flow/quoted scalars).
    [[nodiscard]] bool marker_at(std::size_t offset) const noexcept {
        if (offset != 0 && !is_break(text_[offset - 1])) {
            return false;
        }
        const std::string_view head = text_.substr(offset, 3);
        return (head == "---" || head == "...") && ends_token(offset + 3);
    }

    [[nodiscard]] bool is_dash_entry(std::size_t offset) const noexcept {
        return at(offset) == '-' && ends_token(offset + 1);
    }

    // Rejects node starts that are unsupported or invalid in this YAML subset.
    void check_node_start(std::size_t offset) const {
        switch (at(offset)) {
            case '&':
                fail(DiagnosticCode::unsupported_feature, offset, "anchors ('&name') are not supported",
                     "repeat the value instead of anchoring it");
            case '*':
                fail(DiagnosticCode::unsupported_feature, offset, "aliases ('*name') are not supported",
                     "repeat the value instead of referencing an anchor");
            case '!':
                fail(DiagnosticCode::unsupported_feature, offset, "tags ('!tag') are not supported",
                     "remove the tag; values are typed by the contract schema");
            case '?':
                if (ends_token(offset + 1)) {
                    fail(DiagnosticCode::unsupported_feature, offset, "complex mapping keys ('? ') are not supported");
                }
                break;
            case '@':
            case '`':
                fail(DiagnosticCode::syntax_error, offset,
                     describe(offset) + " is a reserved indicator and cannot start a plain scalar",
                     "quote the value");
            case '%':
                fail(DiagnosticCode::syntax_error, offset, "a plain scalar cannot start with '%'", "quote the value");
            case ']':
            case '}':
            case ',':
                fail(DiagnosticCode::syntax_error, offset, "unexpected " + describe(offset));
            case ':':
                if (ends_token(offset + 1)) {
                    fail(DiagnosticCode::syntax_error, offset, "missing mapping key before ':'");
                }
                break;
            default:
                break;
        }
    }

    // Offset of the closing quote of a quoted scalar starting at `offset`, if it closes on this line.
    [[nodiscard]] std::optional<std::size_t> find_quote_end_on_line(std::size_t offset, std::size_t end) const {
        const char quote = text_[offset];
        for (std::size_t q = offset + 1; q < end; ++q) {
            const char c = text_[q];
            if (quote == '"' && c == '\\') {
                ++q;
                continue;
            }
            if (c == quote) {
                if (quote == '\'' && q + 1 < end && text_[q + 1] == '\'') {
                    ++q;
                    continue;
                }
                return q;
            }
        }
        return std::nullopt;
    }

    // Offset of the ':' that makes the text at `offset` an implicit mapping key, if any.
    [[nodiscard]] std::optional<std::size_t> find_mapping_colon(std::size_t offset, std::size_t end) const {
        const char first = text_[offset];
        if (first == '"' || first == '\'') {
            const auto close = find_quote_end_on_line(offset, end);
            if (!close) {
                return std::nullopt;
            }
            std::size_t q = *close + 1;
            while (q < end && is_blank(text_[q])) {
                ++q;
            }
            if (q < end && text_[q] == ':' && (q + 1 == end || is_blank(text_[q + 1]))) {
                return q;
            }
            return std::nullopt;
        }
        if (first == '[' || first == '{') {
            return std::nullopt;
        }
        for (std::size_t q = offset; q < end; ++q) {
            const char c = text_[q];
            if (c == '#' && q > offset && is_blank(text_[q - 1])) {
                return std::nullopt;
            }
            if (c == ':' && (q + 1 == end || is_blank(text_[q + 1]))) {
                return q;
            }
        }
        return std::nullopt;
    }

    // ---------------------------------------------------------------- document

    Node parse_document() {
        skip_blank();
        if (!at_end()) {
            const Line& first = lines_[cur_];
            if (indent_of(first) == 0 && text_[first.content] == '%') {
                fail(DiagnosticCode::unsupported_feature, first.content,
                     "YAML directives ('%YAML', '%TAG') are not supported", "remove the directive line");
            }
            if (is_marker(first, "---")) {
                expect_rest_empty(first.begin + 3, first.end,
                                  "content on the '---' line is not supported; start the document on the next line");
                ++cur_;
                skip_blank();
            }
        }

        Node root;
        if (at_end() || is_any_marker(lines_[cur_])) {
            root = Node::make_null(locate(at_end() ? text_.size() : lines_[cur_].begin));
        } else {
            root = parse_block_node(0, 0);
        }

        skip_blank();
        if (at_end()) {
            return root;
        }
        const Line& line = lines_[cur_];
        if (is_marker(line, "...")) {
            expect_rest_empty(line.begin + 3, line.end, "unexpected content after '...'");
            ++cur_;
            skip_blank();
            if (at_end()) {
                return root;
            }
            if (is_marker(lines_[cur_], "---")) {
                fail(DiagnosticCode::unsupported_feature, lines_[cur_].begin,
                     "multiple documents in one stream are not supported", "split the documents into separate files");
            }
            fail(DiagnosticCode::syntax_error, lines_[cur_].content, "unexpected content after the document end marker '...'");
        }
        if (is_marker(line, "---")) {
            fail(DiagnosticCode::unsupported_feature, line.begin, "multiple documents in one stream are not supported",
                 "split the documents into separate files");
        }
        fail(DiagnosticCode::syntax_error, line.content, "unexpected content; check the indentation of this line",
             "this line is indented less than the block it follows but does not continue an enclosing block");
    }

    void expect_rest_empty(std::size_t offset, std::size_t end, std::string message) const {
        while (offset < end && is_blank(text_[offset])) {
            ++offset;
        }
        if (offset < end && text_[offset] != '#') {
            fail(DiagnosticCode::unsupported_feature, offset, std::move(message));
        }
    }

    // ---------------------------------------------------------------- block structure

    Node parse_block_node(std::size_t min_indent, std::size_t depth) {
        skip_blank();
        if (at_end()) {
            return Node::make_null(locate(text_.size()));
        }
        Line& line = lines_[cur_];
        if (is_any_marker(line) || indent_of(line) < min_indent) {
            return Node::make_null(locate(line.begin));
        }
        check_depth(depth, line.content);
        const std::size_t indent = indent_of(line);
        if (is_dash_entry(line.content)) {
            return parse_block_sequence(indent, depth);
        }
        check_node_start(line.content);
        if (find_mapping_colon(line.content, line.end)) {
            return parse_block_mapping(indent, depth);
        }
        return parse_inline_value(line.content, indent, false, depth);
    }

    Node parse_block_mapping(std::size_t indent, std::size_t depth) {
        const SourceLocation location = locate(lines_[cur_].content);
        std::vector<Member> members;
        std::unordered_map<std::string, SourceLocation> seen;
        while (true) {
            skip_blank();
            if (at_end()) {
                break;
            }
            const Line& line = lines_[cur_];
            if (is_any_marker(line) || indent_of(line) < indent) {
                break;
            }
            if (indent_of(line) > indent) {
                fail(DiagnosticCode::syntax_error, line.content, "unexpected indentation",
                     "this line is indented more than the mapping keys above it; multi-line plain values are not "
                     "supported, so keep the value on one line or quote it");
            }
            const std::size_t start = line.content;
            if (is_dash_entry(start)) {
                fail(DiagnosticCode::syntax_error, start, "expected a mapping entry ('key: value'), found a sequence entry",
                     "a block cannot mix 'key: value' entries and '- ' entries at the same indentation");
            }
            check_node_start(start);
            const auto colon = find_mapping_colon(start, line.end);
            if (!colon) {
                fail(DiagnosticCode::syntax_error, start, "expected a mapping entry ('key: value')",
                     "every line of a mapping must have the form 'key: value' (with a space after ':')");
            }

            const SourceLocation key_location = locate(start);
            std::string key;
            const char first = text_[start];
            if (first == '"' || first == '\'') {
                std::size_t pos = start;
                key = parse_quoted(pos);
            } else {
                key = std::string(trim_trailing_blanks(text_.substr(start, *colon - start)));
                if (key == "<<") {
                    fail(DiagnosticCode::unsupported_feature, start, "merge keys ('<<') are not supported",
                         "write the merged fields out explicitly");
                }
            }
            if (const auto it = seen.find(key); it != seen.end()) {
                fail(DiagnosticCode::duplicate_key, start, "duplicate mapping key '" + key + "'",
                     "first defined at line " + std::to_string(it->second.line) + ", column " +
                         std::to_string(it->second.column));
            }
            seen.emplace(key, key_location);

            Node value = parse_inline_value(*colon + 1, indent, true, depth + 1);
            members.push_back(Member{std::move(key), key_location, std::move(value)});
        }
        return Node::make_mapping(std::move(members), location);
    }

    Node parse_block_sequence(std::size_t indent, std::size_t depth) {
        const SourceLocation location = locate(lines_[cur_].content);
        std::vector<Node> items;
        while (true) {
            skip_blank();
            if (at_end()) {
                break;
            }
            Line& line = lines_[cur_];
            if (is_any_marker(line) || indent_of(line) < indent) {
                break;
            }
            if (indent_of(line) > indent) {
                fail(DiagnosticCode::syntax_error, line.content, "unexpected indentation",
                     "this line is indented more than the '- ' entries above it; multi-line plain values are not "
                     "supported, so keep the value on one line or quote it");
            }
            if (!is_dash_entry(line.content)) {
                break;  // A sibling mapping key at the same indentation ends a compact sequence.
            }
            std::size_t value = line.content + 1;
            while (value < line.end && is_blank(text_[value])) {
                ++value;
            }
            bool nested_block = false;
            if (value < line.end && text_[value] != '#') {
                if (is_dash_entry(value)) {
                    nested_block = true;
                } else {
                    check_node_start(value);
                    nested_block = find_mapping_colon(value, line.end).has_value();
                }
            }
            if (nested_block) {
                // Compact form ("- key: v" or "- - x"): reparse the rest of the line as if it
                // started a new, more deeply indented line.
                line.content = value;
                items.push_back(parse_block_node(indent_of(line), depth + 1));
            } else {
                items.push_back(parse_inline_value(line.content + 1, indent, false, depth + 1));
            }
        }
        return Node::make_sequence(std::move(items), location);
    }

    // Parses the value that follows a ':' or '-' indicator (or a standalone value) on the current line.
    Node parse_inline_value(std::size_t offset, std::size_t owner_indent, bool mapping_value, std::size_t depth) {
        check_depth(depth, offset);
        const Line& line = lines_[cur_];
        std::size_t start = offset;
        while (start < line.end && is_blank(text_[start])) {
            ++start;
        }

        if (start == line.end || text_[start] == '#') {
            // The value, if any, is a block node on the following lines.
            const SourceLocation location = locate(offset);
            ++cur_;
            skip_blank();
            if (!at_end() && !is_any_marker(lines_[cur_])) {
                const Line& next = lines_[cur_];
                const std::size_t next_indent = indent_of(next);
                if (next_indent > owner_indent) {
                    return parse_block_node(next_indent, depth);
                }
                if (mapping_value && next_indent == owner_indent && is_dash_entry(next.content)) {
                    return parse_block_sequence(next_indent, depth);
                }
            }
            return Node::make_null(location);
        }

        check_node_start(start);
        const char c = text_[start];
        if (c == '|' || c == '>') {
            return parse_block_scalar(start, owner_indent);
        }
        if (c == '[' || c == '{') {
            std::size_t pos = start;
            Node node = parse_flow_node(pos, depth);
            finish_inline(pos);
            return node;
        }
        if (c == '"' || c == '\'') {
            std::size_t pos = start;
            const SourceLocation location = locate(start);
            std::string value = parse_quoted(pos);
            finish_inline(pos);
            return Node::make_string(std::move(value), location);
        }
        if (mapping_value && is_dash_entry(start)) {
            fail(DiagnosticCode::syntax_error, start, "a block sequence cannot start on the same line as its key",
                 "move each '- ' entry to its own line below the key");
        }

        std::size_t end = start;
        while (end < line.end && !(text_[end] == '#' && is_blank(text_[end - 1]))) {
            ++end;
        }
        const std::string_view raw = trim_trailing_blanks(text_.substr(start, end - start));
        if (mapping_value) {
            for (std::size_t i = 0; i < raw.size(); ++i) {
                if (raw[i] == ':' && (i + 1 == raw.size() || is_blank(raw[i + 1]))) {
                    fail(DiagnosticCode::syntax_error, start + i, "mapping values are not allowed on this line",
                         "quote the value if the ':' is part of it, or move the nested mapping to its own indented "
                         "lines");
                }
            }
        }
        ++cur_;
        return resolve_plain(raw, start);
    }

    // After a quoted or flow value: only a comment may follow on the line where it ended.
    void finish_inline(std::size_t end_offset) {
        const std::size_t line_index = index_.line_of(end_offset);
        const Line& line = lines_[line_index];
        std::size_t pos = end_offset;
        while (pos < line.end && is_blank(text_[pos])) {
            ++pos;
        }
        if (pos < line.end && !(text_[pos] == '#' && pos > end_offset)) {
            fail(DiagnosticCode::syntax_error, pos, "unexpected " + describe(pos) + " after the value",
                 "only a comment (preceded by a space) may follow a quoted or flow value on the same line");
        }
        cur_ = line_index + 1;
    }

    Node parse_block_scalar(std::size_t offset, std::size_t owner_indent) {
        const Line& header_line = lines_[cur_];
        const SourceLocation location = locate(offset);
        const bool folded = text_[offset] == '>';

        char chomping = 'c';  // 'c'lip, '-' strip, '+' keep
        std::size_t explicit_indent = 0;
        std::size_t h = offset + 1;
        for (int k = 0; k < 2 && h < header_line.end; ++k) {
            const char c = text_[h];
            if ((c == '+' || c == '-') && chomping == 'c') {
                chomping = c;
                ++h;
            } else if (c >= '1' && c <= '9' && explicit_indent == 0) {
                explicit_indent = static_cast<std::size_t>(c - '0');
                ++h;
            } else {
                break;
            }
        }
        std::size_t rest = h;
        while (rest < header_line.end && is_blank(text_[rest])) {
            ++rest;
        }
        if (rest < header_line.end && !(text_[rest] == '#' && rest > h)) {
            fail(DiagnosticCode::syntax_error, h, "invalid block scalar header",
                 "expected '|' or '>' optionally followed by a chomping indicator ('+' or '-') and an indentation "
                 "indicator (1-9), then a line break");
        }

        auto leading_spaces = [this](const Line& line) {
            std::size_t p = line.begin;
            while (p < line.end && text_[p] == ' ') {
                ++p;
            }
            return p - line.begin;
        };
        auto whitespace_only = [this](const Line& line) {
            for (std::size_t p = line.begin; p < line.end; ++p) {
                if (!is_blank(text_[p])) {
                    return false;
                }
            }
            return true;
        };

        std::size_t i = cur_ + 1;
        std::size_t content_indent = 0;
        if (explicit_indent != 0) {
            content_indent = owner_indent + explicit_indent;
        } else {
            for (std::size_t j = i; j < lines_.size(); ++j) {
                if (!whitespace_only(lines_[j])) {
                    content_indent = leading_spaces(lines_[j]);
                    break;
                }
            }
            if (content_indent <= owner_indent) {
                content_indent = 0;  // No content lines: the scalar is empty.
            }
        }

        std::vector<std::string_view> body;
        if (content_indent != 0) {
            for (; i < lines_.size(); ++i) {
                const Line& line = lines_[i];
                const std::size_t spaces = leading_spaces(line);
                if (whitespace_only(line)) {
                    body.push_back(spaces > content_indent
                                       ? text_.substr(line.begin + content_indent, line.end - line.begin - content_indent)
                                       : std::string_view{});
                    continue;
                }
                if (spaces < content_indent) {
                    break;
                }
                body.push_back(text_.substr(line.begin + content_indent, line.end - line.begin - content_indent));
            }
        }
        cur_ = i;

        std::size_t last = body.size();
        while (last > 0 && body[last - 1].empty()) {
            --last;
        }
        const std::size_t trailing = body.size() - last;

        std::string out;
        if (!folded) {
            for (std::size_t k = 0; k < last; ++k) {
                if (k > 0) {
                    out += '\n';
                }
                out += body[k];
            }
        } else {
            bool have_text = false;
            bool previous_more_indented = false;
            std::size_t empty_lines = 0;
            for (std::size_t k = 0; k < last; ++k) {
                const std::string_view text = body[k];
                if (text.empty()) {
                    ++empty_lines;
                    continue;
                }
                const bool more_indented = is_blank(text.front());
                if (have_text) {
                    if (more_indented || previous_more_indented) {
                        out.append(empty_lines + 1, '\n');
                    } else if (empty_lines == 0) {
                        out += ' ';
                    } else {
                        out.append(empty_lines, '\n');
                    }
                } else {
                    out.append(empty_lines, '\n');
                }
                out += text;
                have_text = true;
                previous_more_indented = more_indented;
                empty_lines = 0;
            }
        }

        if (last > 0) {
            if (chomping == 'c') {
                out += '\n';
            } else if (chomping == '+') {
                out.append(trailing + 1, '\n');
            }
        } else if (chomping == '+') {
            out.append(trailing, '\n');
        }
        return Node::make_string(std::move(out), location);
    }

    // ---------------------------------------------------------------- flow collections

    void skip_flow_space(std::size_t& pos, std::size_t open) const {
        while (pos < text_.size()) {
            const char c = text_[pos];
            if (is_break(c)) {
                ++pos;
                if (pos < text_.size() && marker_at(pos)) {
                    fail(DiagnosticCode::syntax_error, open, "unterminated flow collection",
                         "close it with the matching ']' or '}'");
                }
                continue;
            }
            if (is_blank(c)) {
                ++pos;
                continue;
            }
            if (c == '#' && pos > 0 && (is_blank(text_[pos - 1]) || is_break(text_[pos - 1]))) {
                while (pos < text_.size() && !is_break(text_[pos])) {
                    ++pos;
                }
                continue;
            }
            break;
        }
    }

    std::string_view scan_flow_plain(std::size_t& pos) const {
        const std::size_t start = pos;
        while (pos < text_.size()) {
            const char c = text_[pos];
            if (is_flow_indicator(c) || is_break(c)) {
                break;
            }
            if (c == ':') {
                const char next = at(pos + 1);
                if (next == '\0' || is_blank(next) || is_break(next) || is_flow_indicator(next)) {
                    break;
                }
            }
            if (c == '#' && pos > start && is_blank(text_[pos - 1])) {
                break;
            }
            ++pos;
        }
        return trim_trailing_blanks(text_.substr(start, pos - start));
    }

    Node parse_flow_node(std::size_t& pos, std::size_t depth) {
        check_depth(depth, pos);
        if (pos >= text_.size()) {
            fail(DiagnosticCode::syntax_error, pos, "unexpected end of input; expected a value");
        }
        const char c = text_[pos];
        if (c == '[') {
            return parse_flow_sequence(pos, depth);
        }
        if (c == '{') {
            return parse_flow_mapping(pos, depth);
        }
        if (c == '"' || c == '\'') {
            const SourceLocation location = locate(pos);
            std::string value = parse_quoted(pos);
            return Node::make_string(std::move(value), location);
        }
        if (c == '|' || c == '>') {
            fail(DiagnosticCode::syntax_error, pos, "block scalars are not allowed inside flow collections",
                 "use a quoted string instead");
        }
        if (c == '#') {
            fail(DiagnosticCode::syntax_error, pos, "unexpected '#'; a comment must be preceded by whitespace");
        }
        check_node_start(pos);
        const std::size_t start = pos;
        const std::string_view raw = scan_flow_plain(pos);
        if (raw.empty()) {
            fail(DiagnosticCode::syntax_error, start, "expected a value, found " + describe(start));
        }
        return resolve_plain(raw, start);
    }

    Node parse_flow_sequence(std::size_t& pos, std::size_t depth) {
        const std::size_t open = pos;
        const SourceLocation location = locate(open);
        ++pos;
        std::vector<Node> items;
        while (true) {
            skip_flow_space(pos, open);
            if (pos >= text_.size()) {
                fail(DiagnosticCode::syntax_error, open, "unterminated flow sequence", "add the closing ']'");
            }
            if (text_[pos] == ']') {
                ++pos;
                break;
            }
            if (text_[pos] == ',') {
                fail(DiagnosticCode::syntax_error, pos, "expected a value before ','");
            }
            const std::size_t item_start = pos;
            Node item = parse_flow_node(pos, depth + 1);
            skip_flow_space(pos, open);
            if (pos < text_.size() && text_[pos] == ':') {
                fail(DiagnosticCode::unsupported_feature, item_start,
                     "single-pair mappings inside flow sequences are not supported",
                     "wrap the pair in braces: [{key: value}]");
            }
            items.push_back(std::move(item));
            if (pos >= text_.size()) {
                fail(DiagnosticCode::syntax_error, open, "unterminated flow sequence", "add the closing ']'");
            }
            if (text_[pos] == ',') {
                ++pos;
                continue;
            }
            if (text_[pos] == ']') {
                ++pos;
                break;
            }
            fail(DiagnosticCode::syntax_error, pos, "expected ',' or ']' in flow sequence, found " + describe(pos));
        }
        return Node::make_sequence(std::move(items), location);
    }

    Node parse_flow_mapping(std::size_t& pos, std::size_t depth) {
        const std::size_t open = pos;
        const SourceLocation location = locate(open);
        ++pos;
        std::vector<Member> members;
        std::unordered_map<std::string, SourceLocation> seen;
        while (true) {
            skip_flow_space(pos, open);
            if (pos >= text_.size()) {
                fail(DiagnosticCode::syntax_error, open, "unterminated flow mapping", "add the closing '}'");
            }
            if (text_[pos] == '}') {
                ++pos;
                break;
            }
            if (text_[pos] == ',') {
                fail(DiagnosticCode::syntax_error, pos, "expected a key before ','");
            }
            const std::size_t key_start = pos;
            const SourceLocation key_location = locate(key_start);
            std::string key;
            const char first = text_[pos];
            if (first == '[' || first == '{') {
                fail(DiagnosticCode::unsupported_feature, pos, "collections cannot be used as mapping keys");
            }
            if (first == '"' || first == '\'') {
                key = parse_quoted(pos);
            } else {
                if (first == '#') {
                    fail(DiagnosticCode::syntax_error, pos, "unexpected '#'; a comment must be preceded by whitespace");
                }
                check_node_start(pos);
                key = std::string(scan_flow_plain(pos));
                if (key.empty()) {
                    fail(DiagnosticCode::syntax_error, key_start, "expected a mapping key, found " + describe(key_start));
                }
            }
            if (const auto it = seen.find(key); it != seen.end()) {
                fail(DiagnosticCode::duplicate_key, key_start, "duplicate mapping key '" + key + "'",
                     "first defined at line " + std::to_string(it->second.line) + ", column " +
                         std::to_string(it->second.column));
            }
            seen.emplace(key, key_location);

            skip_flow_space(pos, open);
            Node value;
            if (pos < text_.size() && text_[pos] == ':') {
                const std::size_t colon = pos;
                ++pos;
                skip_flow_space(pos, open);
                if (pos < text_.size() && (text_[pos] == ',' || text_[pos] == '}')) {
                    value = Node::make_null(locate(colon));
                } else {
                    value = parse_flow_node(pos, depth + 1);
                }
            } else if (pos < text_.size() && (text_[pos] == ',' || text_[pos] == '}')) {
                value = Node::make_null(key_location);
            } else if (pos >= text_.size()) {
                fail(DiagnosticCode::syntax_error, open, "unterminated flow mapping", "add the closing '}'");
            } else {
                fail(DiagnosticCode::syntax_error, pos, "expected ':' after mapping key, found " + describe(pos));
            }
            members.push_back(Member{std::move(key), key_location, std::move(value)});

            skip_flow_space(pos, open);
            if (pos >= text_.size()) {
                fail(DiagnosticCode::syntax_error, open, "unterminated flow mapping", "add the closing '}'");
            }
            if (text_[pos] == ',') {
                ++pos;
                continue;
            }
            if (text_[pos] == '}') {
                ++pos;
                break;
            }
            fail(DiagnosticCode::syntax_error, pos, "expected ',' or '}' in flow mapping, found " + describe(pos));
        }
        return Node::make_mapping(std::move(members), location);
    }

    // ---------------------------------------------------------------- scalars

    // Folds a line break inside a quoted scalar: one break becomes a space, N+1 breaks become N newlines.
    void fold_quoted_break(std::size_t& pos, std::string& out, std::size_t open) const {
        std::size_t breaks = 0;
        while (true) {
            if (text_[pos] == '\r' && pos + 1 < text_.size() && text_[pos + 1] == '\n') {
                pos += 2;
            } else {
                ++pos;
            }
            ++breaks;
            if (pos < text_.size() && marker_at(pos)) {
                fail(DiagnosticCode::syntax_error, open, "unterminated quoted string", "add the closing quote");
            }
            while (pos < text_.size() && is_blank(text_[pos])) {
                ++pos;
            }
            if (pos < text_.size() && is_break(text_[pos])) {
                continue;
            }
            break;
        }
        if (breaks == 1) {
            out += ' ';
        } else {
            out.append(breaks - 1, '\n');
        }
    }

    void parse_escape(std::size_t& pos, std::string& out) const {
        const std::size_t escape = pos;
        ++pos;
        if (pos >= text_.size()) {
            fail(DiagnosticCode::syntax_error, escape, "unterminated escape sequence");
        }
        const char e = text_[pos];
        ++pos;
        std::size_t hex_digits = 0;
        switch (e) {
            case '0':
                out.push_back('\0');
                return;
            case 'a':
                out.push_back('\a');
                return;
            case 'b':
                out.push_back('\b');
                return;
            case 't':
            case '\t':
                out.push_back('\t');
                return;
            case 'n':
                out.push_back('\n');
                return;
            case 'v':
                out.push_back('\v');
                return;
            case 'f':
                out.push_back('\f');
                return;
            case 'r':
                out.push_back('\r');
                return;
            case 'e':
                out.push_back('\x1B');
                return;
            case ' ':
            case '"':
            case '/':
            case '\\':
                out.push_back(e);
                return;
            case 'N':
                detail::append_utf8(out, 0x85);
                return;
            case '_':
                detail::append_utf8(out, 0xA0);
                return;
            case 'L':
                detail::append_utf8(out, 0x2028);
                return;
            case 'P':
                detail::append_utf8(out, 0x2029);
                return;
            case '\r':
            case '\n':
                // Escaped line break: join lines without inserting a space.
                if (e == '\r' && pos < text_.size() && text_[pos] == '\n') {
                    ++pos;
                }
                while (pos < text_.size() && is_blank(text_[pos])) {
                    ++pos;
                }
                return;
            case 'x':
                hex_digits = 2;
                break;
            case 'u':
                hex_digits = 4;
                break;
            case 'U':
                hex_digits = 8;
                break;
            default:
                fail(DiagnosticCode::syntax_error, escape, "invalid escape sequence '\\" + std::string(1, e) + "'",
                     "use a single-quoted string if backslashes should be literal");
        }
        std::uint32_t code_point = 0;
        for (std::size_t i = 0; i < hex_digits; ++i) {
            if (pos >= text_.size() || !is_hex(text_[pos])) {
                fail(DiagnosticCode::syntax_error, escape,
                     "expected " + std::to_string(hex_digits) + " hexadecimal digits after '\\" + std::string(1, e) + "'");
            }
            code_point = (code_point << 4u) | hex_value(text_[pos]);
            ++pos;
        }
        if (code_point > 0x10FFFFu || (code_point >= 0xD800u && code_point <= 0xDFFFu)) {
            fail(DiagnosticCode::syntax_error, escape, "escape sequence encodes an invalid Unicode code point");
        }
        detail::append_utf8(out, static_cast<char32_t>(code_point));
    }

    std::string parse_quoted(std::size_t& pos) const {
        const std::size_t open = pos;
        const char quote = text_[pos];
        ++pos;
        std::string out;
        std::string pending_blanks;
        while (true) {
            if (pos >= text_.size()) {
                fail(DiagnosticCode::syntax_error, open,
                     quote == '"' ? "unterminated double-quoted string" : "unterminated single-quoted string",
                     std::string("add the closing ") + (quote == '"' ? "'\"'" : "\"'\""));
            }
            const char c = text_[pos];
            if (c == quote) {
                if (quote == '\'' && pos + 1 < text_.size() && text_[pos + 1] == '\'') {
                    out += pending_blanks;
                    pending_blanks.clear();
                    out += '\'';
                    pos += 2;
                    continue;
                }
                out += pending_blanks;
                ++pos;
                return out;
            }
            if (is_break(c)) {
                pending_blanks.clear();  // Trailing whitespace before a folded break is dropped.
                fold_quoted_break(pos, out, open);
                continue;
            }
            if (is_blank(c)) {
                pending_blanks += c;
                ++pos;
                continue;
            }
            out += pending_blanks;
            pending_blanks.clear();
            if (quote == '"' && c == '\\') {
                parse_escape(pos, out);
                continue;
            }
            out += c;
            ++pos;
        }
    }

    // Resolves a plain scalar using the YAML 1.2 core schema.
    Node resolve_plain(std::string_view raw, std::size_t offset) const {
        const SourceLocation location = locate(offset);
        if (raw == "~" || raw == "null" || raw == "Null" || raw == "NULL") {
            return Node::make_null(location);
        }
        if (raw == "true" || raw == "True" || raw == "TRUE") {
            return Node::make_bool(true, location);
        }
        if (raw == "false" || raw == "False" || raw == "FALSE") {
            return Node::make_bool(false, location);
        }
        if (is_decimal_integer(raw)) {
            if (const auto value = detail::parse_int64(raw)) {
                return Node::make_integer(*value, location);
            }
            fail(DiagnosticCode::out_of_range, offset,
                 "integer " + std::string(raw) + " does not fit in a signed 64-bit integer",
                 "quote the value to keep it as a string");
        }
        const bool octal = raw.size() > 2 && raw.substr(0, 2) == "0o" && all_of(raw.substr(2), is_octal);
        const bool hex = raw.size() > 2 && raw.substr(0, 2) == "0x" && all_of(raw.substr(2), is_hex);
        if (octal || hex) {
            const std::string_view digits = raw.substr(2);
            std::uint64_t value = 0;
            const char* const last = digits.data() + digits.size();
            const auto [ptr, ec] = std::from_chars(digits.data(), last, value, octal ? 8 : 16);
            if (ec != std::errc{} || ptr != last ||
                value > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
                fail(DiagnosticCode::out_of_range, offset,
                     "integer " + std::string(raw) + " does not fit in a signed 64-bit integer",
                     "quote the value to keep it as a string");
            }
            return Node::make_integer(static_cast<std::int64_t>(value), location);
        }
        if (is_core_float(raw)) {
            if (const auto value = detail::parse_double(raw)) {
                return Node::make_float(*value, location);
            }
            fail(DiagnosticCode::out_of_range, offset,
                 "number " + std::string(raw) + " is outside the range of a 64-bit float");
        }
        if (raw == ".inf" || raw == ".Inf" || raw == ".INF" || raw == "+.inf" || raw == "+.Inf" || raw == "+.INF") {
            return Node::make_float(std::numeric_limits<double>::infinity(), location);
        }
        if (raw == "-.inf" || raw == "-.Inf" || raw == "-.INF") {
            return Node::make_float(-std::numeric_limits<double>::infinity(), location);
        }
        if (raw == ".nan" || raw == ".NaN" || raw == ".NAN") {
            return Node::make_float(std::numeric_limits<double>::quiet_NaN(), location);
        }
        return Node::make_string(std::string(raw), location);
    }

    std::string_view text_;
    detail::LineIndex index_;
    std::vector<Line> lines_;
    std::size_t cur_{0};
};

}  // namespace

DocumentResult parse_yaml(std::string_view text) {
    return YamlParser(text).run();
}

}  // namespace blackbox::contracts
