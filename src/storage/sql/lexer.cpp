#include "blackbox/storage/sql/lexer.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <string>
#include <utility>

namespace blackbox::storage::sql {
namespace {

struct KeywordEntry {
    std::string_view word;  // Upper case.
    TokenKind kind;
};

// Sorted by word, for binary search.
constexpr std::array<KeywordEntry, 55> kKeywords{{
    {"ALL", TokenKind::kw_all},
    {"AND", TokenKind::kw_and},
    {"AS", TokenKind::kw_as},
    {"ASC", TokenKind::kw_asc},
    {"BETWEEN", TokenKind::kw_between},
    {"BY", TokenKind::kw_by},
    {"CASE", TokenKind::kw_case},
    {"CAST", TokenKind::kw_cast},
    {"CHECK", TokenKind::kw_check},
    {"CONSTRAINT", TokenKind::kw_constraint},
    {"CREATE", TokenKind::kw_create},
    {"CROSS", TokenKind::kw_cross},
    {"DEFAULT", TokenKind::kw_default},
    {"DELETE", TokenKind::kw_delete},
    {"DESC", TokenKind::kw_desc},
    {"DISTINCT", TokenKind::kw_distinct},
    {"ELSE", TokenKind::kw_else},
    {"END", TokenKind::kw_end},
    {"EXISTS", TokenKind::kw_exists},
    {"FALSE", TokenKind::kw_false},
    {"FOREIGN", TokenKind::kw_foreign},
    {"FROM", TokenKind::kw_from},
    {"FULL", TokenKind::kw_full},
    {"GROUP", TokenKind::kw_group},
    {"HAVING", TokenKind::kw_having},
    {"IN", TokenKind::kw_in},
    {"INNER", TokenKind::kw_inner},
    {"INSERT", TokenKind::kw_insert},
    {"INTO", TokenKind::kw_into},
    {"IS", TokenKind::kw_is},
    {"JOIN", TokenKind::kw_join},
    {"LEFT", TokenKind::kw_left},
    {"LIKE", TokenKind::kw_like},
    {"LIMIT", TokenKind::kw_limit},
    {"NOT", TokenKind::kw_not},
    {"NULL", TokenKind::kw_null},
    {"OFFSET", TokenKind::kw_offset},
    {"ON", TokenKind::kw_on},
    {"OR", TokenKind::kw_or},
    {"ORDER", TokenKind::kw_order},
    {"OUTER", TokenKind::kw_outer},
    {"PRIMARY", TokenKind::kw_primary},
    {"REFERENCES", TokenKind::kw_references},
    {"RIGHT", TokenKind::kw_right},
    {"SELECT", TokenKind::kw_select},
    {"SET", TokenKind::kw_set},
    {"TABLE", TokenKind::kw_table},
    {"THEN", TokenKind::kw_then},
    {"TRUE", TokenKind::kw_true},
    {"UNIQUE", TokenKind::kw_unique},
    {"UPDATE", TokenKind::kw_update},
    {"USING", TokenKind::kw_using},
    {"VALUES", TokenKind::kw_values},
    {"WHEN", TokenKind::kw_when},
    {"WHERE", TokenKind::kw_where},
}};

static_assert(static_cast<std::size_t>(TokenKind::kw_where) - static_cast<std::size_t>(TokenKind::kw_all) + 1 ==
                  kKeywords.size(),
              "every keyword TokenKind needs a kKeywords entry");

constexpr bool keywords_sorted() {
    for (std::size_t i = 1; i < kKeywords.size(); ++i) {
        if (!(kKeywords[i - 1].word < kKeywords[i].word)) {
            return false;
        }
        if (static_cast<int>(kKeywords[i].kind) != static_cast<int>(kKeywords[i - 1].kind) + 1) {
            return false;
        }
    }
    return true;
}
static_assert(keywords_sorted(), "kKeywords must be sorted and in TokenKind order");

constexpr bool is_digit(char c) noexcept { return c >= '0' && c <= '9'; }
constexpr bool is_hex(char c) noexcept {
    return is_digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}
constexpr bool is_ident_start(char c) noexcept {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || static_cast<unsigned char>(c) >= 0x80;
}
constexpr bool is_ident_part(char c) noexcept { return is_ident_start(c) || is_digit(c) || c == '$'; }
constexpr bool is_space(char c) noexcept {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}
constexpr char to_upper(char c) noexcept { return (c >= 'a' && c <= 'z') ? static_cast<char>(c - 'a' + 'A') : c; }

std::string describe_byte(char c) {
    const auto byte = static_cast<unsigned char>(c);
    if (byte >= 0x20 && byte < 0x7F) {
        return std::string("'") + c + "'";
    }
    constexpr std::string_view digits = "0123456789ABCDEF";
    return std::string("byte 0x") + digits[byte >> 4] + digits[byte & 0x0F];
}

}  // namespace

std::string_view to_string(TokenKind kind) noexcept {
    switch (kind) {
        case TokenKind::end_of_input: return "end of input";
        case TokenKind::identifier: return "identifier";
        case TokenKind::quoted_identifier: return "quoted identifier";
        case TokenKind::integer_literal: return "integer literal";
        case TokenKind::float_literal: return "float literal";
        case TokenKind::string_literal: return "string literal";
        case TokenKind::blob_literal: return "blob literal";
        case TokenKind::parameter: return "'?'";
        case TokenKind::left_paren: return "'('";
        case TokenKind::right_paren: return "')'";
        case TokenKind::comma: return "','";
        case TokenKind::semicolon: return "';'";
        case TokenKind::dot: return "'.'";
        case TokenKind::star: return "'*'";
        case TokenKind::plus: return "'+'";
        case TokenKind::minus: return "'-'";
        case TokenKind::slash: return "'/'";
        case TokenKind::percent: return "'%'";
        case TokenKind::concat: return "'||'";
        case TokenKind::eq: return "'='";
        case TokenKind::neq: return "'<>'";
        case TokenKind::lt: return "'<'";
        case TokenKind::lt_eq: return "'<='";
        case TokenKind::gt: return "'>'";
        case TokenKind::gt_eq: return "'>='";
        default: break;
    }
    if (is_keyword(kind)) {
        const auto index = static_cast<std::size_t>(kind) - static_cast<std::size_t>(TokenKind::kw_all);
        return kKeywords[index].word;
    }
    return "unknown token";
}

TokenKind keyword_kind(std::string_view word) noexcept {
    constexpr std::size_t kLongest = 10;  // "CONSTRAINT", "REFERENCES"
    if (word.empty() || word.size() > kLongest) {
        return TokenKind::identifier;
    }
    std::array<char, kLongest> upper{};
    for (std::size_t i = 0; i < word.size(); ++i) {
        upper[i] = to_upper(word[i]);
    }
    const std::string_view key(upper.data(), word.size());
    const auto* const it = std::lower_bound(kKeywords.begin(), kKeywords.end(), key,
                                            [](const KeywordEntry& entry, std::string_view k) { return entry.word < k; });
    if (it != kKeywords.end() && it->word == key) {
        return it->kind;
    }
    return TokenKind::identifier;
}

std::string_view to_string(SqlErrc code) noexcept {
    switch (code) {
        case SqlErrc::unexpected_character: return "unexpected character";
        case SqlErrc::unterminated_string: return "unterminated string literal";
        case SqlErrc::unterminated_identifier: return "unterminated quoted identifier";
        case SqlErrc::unterminated_comment: return "unterminated block comment";
        case SqlErrc::empty_identifier: return "empty quoted identifier";
        case SqlErrc::invalid_number: return "invalid numeric literal";
        case SqlErrc::invalid_blob: return "invalid blob literal";
        case SqlErrc::unexpected_token: return "unexpected token";
        case SqlErrc::nesting_too_deep: return "nesting too deep";
        case SqlErrc::invalid_type: return "invalid type";
        case SqlErrc::arity_mismatch: return "arity mismatch";
        case SqlErrc::unknown_table: return "unknown table";
        case SqlErrc::unknown_column: return "unknown column";
        case SqlErrc::ambiguous_column: return "ambiguous column";
        case SqlErrc::duplicate_table: return "duplicate table";
        case SqlErrc::duplicate_column: return "duplicate column";
        case SqlErrc::duplicate_alias: return "duplicate alias";
        case SqlErrc::type_mismatch: return "type mismatch";
        case SqlErrc::invalid_value: return "invalid value";
        case SqlErrc::grouping_error: return "grouping error";
        case SqlErrc::aggregate_misuse: return "aggregate misuse";
        case SqlErrc::unknown_function: return "unknown function";
        case SqlErrc::invalid_arguments: return "invalid arguments";
        case SqlErrc::invalid_constraint: return "invalid constraint";
        case SqlErrc::not_null_violation: return "not-null violation";
        case SqlErrc::undetermined_parameter: return "undetermined parameter";
        case SqlErrc::unsupported: return "unsupported";
        case SqlErrc::dependent_objects: return "dependent objects";
        case SqlErrc::catalog_corrupt: return "catalog corrupt";
        case SqlErrc::unique_violation: return "unique violation";
        case SqlErrc::foreign_key_violation: return "foreign key violation";
        case SqlErrc::check_violation: return "check violation";
        case SqlErrc::division_by_zero: return "division by zero";
        case SqlErrc::cardinality_violation: return "cardinality violation";
        case SqlErrc::transaction_conflict: return "transaction conflict";
        case SqlErrc::transaction_state: return "invalid transaction state";
        case SqlErrc::storage_failure: return "storage failure";
        case SqlErrc::permission_denied: return "permission denied";
    }
    return "unknown error";
}

std::string format_error(const SqlError& error, std::string_view sql) {
    std::string out = std::to_string(error.pos.line) + ":" + std::to_string(error.pos.column) +
                      ": error: " + error.message;
    if (error.pos.offset > sql.size()) {
        return out;
    }
    std::size_t begin = error.pos.offset;
    while (begin > 0 && sql[begin - 1] != '\n') {
        --begin;
    }
    std::size_t end = error.pos.offset;
    while (end < sql.size() && sql[end] != '\n' && sql[end] != '\r') {
        ++end;
    }
    const std::string number = std::to_string(error.pos.line);
    const std::string gutter(number.size(), ' ');
    out += "\n " + number + " | ";
    out.append(sql.substr(begin, end - begin));
    out += "\n " + gutter + " | ";
    for (std::size_t i = begin; i < error.pos.offset; ++i) {
        out += sql[i] == '\t' ? '\t' : ' ';
    }
    out += '^';
    return out;
}

// ---------------------------------------------------------------------------------------------
// Lexer
// ---------------------------------------------------------------------------------------------

char Lexer::peek(std::size_t ahead) const noexcept {
    const std::size_t at = offset_ + ahead;
    return at < sql_.size() ? sql_[at] : '\0';
}

void Lexer::advance(std::size_t count) noexcept {
    for (std::size_t i = 0; i < count && offset_ < sql_.size(); ++i) {
        if (sql_[offset_] == '\n') {
            ++line_;
            column_ = 1;
        } else {
            ++column_;
        }
        ++offset_;
    }
}

Token Lexer::make(TokenKind kind, SourcePos start) const noexcept {
    return Token{kind, sql_.substr(start.offset, offset_ - start.offset), start};
}

bool Lexer::skip_trivia(SqlError& error) {
    while (offset_ < sql_.size()) {
        const char c = peek();
        if (is_space(c)) {
            advance();
        } else if (c == '-' && peek(1) == '-') {
            while (offset_ < sql_.size() && peek() != '\n') {
                advance();
            }
        } else if (c == '/' && peek(1) == '*') {
            const SourcePos start = here();
            advance(2);
            for (;;) {
                if (offset_ >= sql_.size()) {
                    error = SqlError{SqlErrc::unterminated_comment, "unterminated /* comment", start};
                    return false;
                }
                if (peek() == '*' && peek(1) == '/') {
                    advance(2);
                    break;
                }
                advance();
            }
        } else {
            break;
        }
    }
    return true;
}

SqlResult<Token> Lexer::lex_number(SourcePos start) {
    bool is_float = false;
    while (is_digit(peek())) {
        advance();
    }
    if (peek() == '.') {
        is_float = true;
        advance();
        while (is_digit(peek())) {
            advance();
        }
    }
    if (peek() == 'e' || peek() == 'E') {
        std::size_t ahead = 1;
        if (peek(1) == '+' || peek(1) == '-') {
            ahead = 2;
        }
        if (!is_digit(peek(ahead))) {
            advance(ahead);
            return SqlError{SqlErrc::invalid_number, "exponent has no digits", start};
        }
        is_float = true;
        advance(ahead);
        while (is_digit(peek())) {
            advance();
        }
    }
    if (is_ident_part(peek())) {
        return SqlError{SqlErrc::invalid_number,
                        "numeric literal runs into " + describe_byte(peek()) + "; separate it with a space",
                        start};
    }
    return make(is_float ? TokenKind::float_literal : TokenKind::integer_literal, start);
}

SqlResult<Token> Lexer::lex_quoted(SourcePos start, char quote, TokenKind kind, SqlErrc unterminated) {
    advance();  // Opening quote.
    for (;;) {
        if (offset_ >= sql_.size()) {
            const char* what = kind == TokenKind::string_literal ? "string literal" : "quoted identifier";
            return SqlError{unterminated, std::string("unterminated ") + what + "; missing closing " +
                                              std::string(1, quote),
                            start};
        }
        if (peek() == quote) {
            if (peek(1) == quote) {
                advance(2);  // Escaped quote.
                continue;
            }
            advance();
            break;
        }
        advance();
    }
    Token token = make(kind, start);
    if (kind == TokenKind::quoted_identifier && token.lexeme.size() == 2) {
        return SqlError{SqlErrc::empty_identifier, "quoted identifier is empty", start};
    }
    return token;
}

SqlResult<Token> Lexer::lex_blob(SourcePos start) {
    advance(2);  // X'
    std::size_t digits = 0;
    for (;;) {
        if (offset_ >= sql_.size()) {
            return SqlError{SqlErrc::unterminated_string, "unterminated blob literal; missing closing '", start};
        }
        const char c = peek();
        if (c == '\'') {
            advance();
            break;
        }
        if (!is_hex(c)) {
            const SourcePos bad = here();
            return SqlError{SqlErrc::invalid_blob, "blob literal contains " + describe_byte(c) + ", not a hex digit",
                            bad};
        }
        ++digits;
        advance();
    }
    if (digits % 2 != 0) {
        return SqlError{SqlErrc::invalid_blob, "blob literal has an odd number of hex digits", start};
    }
    return make(TokenKind::blob_literal, start);
}

SqlResult<Token> Lexer::next() {
    SqlError error;
    if (!skip_trivia(error)) {
        return error;
    }
    const SourcePos start = here();
    if (offset_ >= sql_.size()) {
        return make(TokenKind::end_of_input, start);
    }
    const char c = peek();

    if ((c == 'x' || c == 'X') && peek(1) == '\'') {
        return lex_blob(start);
    }
    if (is_ident_start(c)) {
        while (is_ident_part(peek())) {
            advance();
        }
        Token token = make(TokenKind::identifier, start);
        token.kind = keyword_kind(token.lexeme);
        return token;
    }
    if (is_digit(c) || (c == '.' && is_digit(peek(1)))) {
        return lex_number(start);
    }

    const auto single = [&](TokenKind kind) {
        advance();
        return make(kind, start);
    };
    const auto pair = [&](TokenKind kind) {
        advance(2);
        return make(kind, start);
    };

    switch (c) {
        case '\'': return lex_quoted(start, '\'', TokenKind::string_literal, SqlErrc::unterminated_string);
        case '"': return lex_quoted(start, '"', TokenKind::quoted_identifier, SqlErrc::unterminated_identifier);
        case '`': return lex_quoted(start, '`', TokenKind::quoted_identifier, SqlErrc::unterminated_identifier);
        case '(': return single(TokenKind::left_paren);
        case ')': return single(TokenKind::right_paren);
        case ',': return single(TokenKind::comma);
        case ';': return single(TokenKind::semicolon);
        case '.': return single(TokenKind::dot);
        case '*': return single(TokenKind::star);
        case '+': return single(TokenKind::plus);
        case '-': return single(TokenKind::minus);
        case '/': return single(TokenKind::slash);
        case '%': return single(TokenKind::percent);
        case '?': return single(TokenKind::parameter);
        case '=': return single(TokenKind::eq);
        case '|':
            if (peek(1) == '|') {
                return pair(TokenKind::concat);
            }
            break;
        case '!':
            if (peek(1) == '=') {
                return pair(TokenKind::neq);
            }
            break;
        case '<':
            if (peek(1) == '=') {
                return pair(TokenKind::lt_eq);
            }
            if (peek(1) == '>') {
                return pair(TokenKind::neq);
            }
            return single(TokenKind::lt);
        case '>':
            if (peek(1) == '=') {
                return pair(TokenKind::gt_eq);
            }
            return single(TokenKind::gt);
        default: break;
    }
    return SqlError{SqlErrc::unexpected_character, "unexpected " + describe_byte(c), start};
}

SqlResult<std::vector<Token>> tokenize(std::string_view sql) {
    Lexer lexer(sql);
    std::vector<Token> tokens;
    for (;;) {
        SqlResult<Token> token = lexer.next();
        if (!token) {
            return token.error();
        }
        const bool done = token.value().kind == TokenKind::end_of_input;
        tokens.push_back(token.value());
        if (done) {
            return tokens;
        }
    }
}

}  // namespace blackbox::storage::sql
