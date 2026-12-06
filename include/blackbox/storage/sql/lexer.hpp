#pragma once

// SQL lexer: turns SQL text into tokens. Zero-copy: every token's lexeme is a view into the
// input, which must outlive the tokens.
//
// Lexical rules:
//   * Whitespace is space, \t, \n, \r, \f and \v. Comments are `-- ...` to end of line and
//     `/* ... */` (not nested). Both are skipped.
//   * Unquoted names: [A-Za-z_\x80-\xFF][A-Za-z0-9_$\x80-\xFF]*. A name that spells a reserved
//     keyword (any case) becomes that keyword's token.
//   * Quoted names: "..." or `...`, with the quote doubled to escape it. Never keywords.
//   * Strings: '...' with '' as an escaped quote. May span lines.
//   * Blobs: X'..' or x'..' holding an even number of hex digits.
//   * Numbers: digits [. digits] [e [+-] digits], or . digits [exponent]. A number with a '.'
//     or an exponent is a float_literal. A number may not run straight into a name (`12ab`).
//     Range checks happen in the parser.
//   * `?` is a positional parameter.

#include "blackbox/storage/sql/token.hpp"

#include <string_view>
#include <vector>

namespace blackbox::storage::sql {

class Lexer {
public:
    explicit Lexer(std::string_view sql) noexcept : sql_(sql) {}

    /// The next token. After the input is exhausted, returns end_of_input forever.
    [[nodiscard]] SqlResult<Token> next();

private:
    [[nodiscard]] char peek(std::size_t ahead = 0) const noexcept;
    void advance(std::size_t count = 1) noexcept;
    [[nodiscard]] SourcePos here() const noexcept { return {line_, column_, offset_}; }
    [[nodiscard]] Token make(TokenKind kind, SourcePos start) const noexcept;

    /// Skips whitespace and comments. Returns an error for an unterminated block comment.
    [[nodiscard]] bool skip_trivia(SqlError& error);
    [[nodiscard]] SqlResult<Token> lex_number(SourcePos start);
    [[nodiscard]] SqlResult<Token> lex_quoted(SourcePos start, char quote, TokenKind kind, SqlErrc unterminated);
    [[nodiscard]] SqlResult<Token> lex_blob(SourcePos start);

    std::string_view sql_;
    std::size_t offset_{0};
    std::uint32_t line_{1};
    std::uint32_t column_{1};
};

/// Tokenizes the whole input. On success the last token is end_of_input.
[[nodiscard]] SqlResult<std::vector<Token>> tokenize(std::string_view sql);

}  // namespace blackbox::storage::sql
