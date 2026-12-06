#include "blackbox/storage/sql/lexer.hpp"

#include <gtest/gtest.h>

#include <string>
#include <vector>

namespace blackbox::storage::sql {
namespace {

std::vector<TokenKind> kinds(std::string_view sql) {
    SqlResult<std::vector<Token>> tokens = tokenize(sql);
    EXPECT_TRUE(tokens.ok()) << (tokens.ok() ? "" : format_error(tokens.error(), sql));
    std::vector<TokenKind> out;
    if (tokens.ok()) {
        for (const Token& token : tokens.value()) {
            out.push_back(token.kind);
        }
    }
    return out;
}

SqlError lex_error(std::string_view sql) {
    SqlResult<std::vector<Token>> tokens = tokenize(sql);
    EXPECT_FALSE(tokens.ok()) << "expected a lexer error for: " << sql;
    return tokens.ok() ? SqlError{} : tokens.error();
}

using K = TokenKind;

TEST(SqlLexer, EmptyInputYieldsEndOfInput) {
    EXPECT_EQ(kinds(""), std::vector<K>{K::end_of_input});
    EXPECT_EQ(kinds("  \t\r\n -- only a comment\n /* block */ "), std::vector<K>{K::end_of_input});
}

TEST(SqlLexer, KeywordsAreCaseInsensitive) {
    EXPECT_EQ(kinds("select SeLeCt SELECT"),
              (std::vector<K>{K::kw_select, K::kw_select, K::kw_select, K::end_of_input}));
    EXPECT_EQ(keyword_kind("where"), K::kw_where);
    EXPECT_EQ(keyword_kind("References"), K::kw_references);
    EXPECT_EQ(keyword_kind("referencesx"), K::identifier);
    EXPECT_EQ(keyword_kind("key"), K::identifier);  // contextual, not reserved
    EXPECT_EQ(keyword_kind(""), K::identifier);
}

TEST(SqlLexer, EveryKeywordRoundTripsThroughItsName) {
    for (auto k = static_cast<int>(K::kw_all); k <= static_cast<int>(K::kw_where); ++k) {
        const auto kind = static_cast<K>(k);
        EXPECT_EQ(keyword_kind(to_string(kind)), kind) << to_string(kind);
    }
}

TEST(SqlLexer, OperatorsAndPunctuation) {
    EXPECT_EQ(kinds("( ) , ; . * + - / % || = <> != < <= > >= ?"),
              (std::vector<K>{K::left_paren, K::right_paren, K::comma, K::semicolon, K::dot, K::star, K::plus,
                              K::minus, K::slash, K::percent, K::concat, K::eq, K::neq, K::neq, K::lt, K::lt_eq,
                              K::gt, K::gt_eq, K::parameter, K::end_of_input}));
    // No whitespace needed between operators.
    EXPECT_EQ(kinds("a<=b<>c"), (std::vector<K>{K::identifier, K::lt_eq, K::identifier, K::neq, K::identifier,
                                                 K::end_of_input}));
}

TEST(SqlLexer, Numbers) {
    EXPECT_EQ(kinds("0 42 18446744073709551616"),
              (std::vector<K>{K::integer_literal, K::integer_literal, K::integer_literal, K::end_of_input}));
    EXPECT_EQ(kinds("1.5 .5 3. 1e9 1E+9 2.5e-3"),
              (std::vector<K>{K::float_literal, K::float_literal, K::float_literal, K::float_literal,
                              K::float_literal, K::float_literal, K::end_of_input}));
    // A dot not followed by a digit is punctuation: t.c
    EXPECT_EQ(kinds("t.c"), (std::vector<K>{K::identifier, K::dot, K::identifier, K::end_of_input}));
    EXPECT_EQ(lex_error("12abc").code, SqlErrc::invalid_number);
    EXPECT_EQ(lex_error("1e").code, SqlErrc::invalid_number);
    EXPECT_EQ(lex_error("1e+").code, SqlErrc::invalid_number);
}

TEST(SqlLexer, StringsAndQuotedIdentifiers) {
    const auto tokens = tokenize("'it''s' \"Mixed \"\"Case\"\"\" `back``tick` 'multi\nline'");
    ASSERT_TRUE(tokens.ok());
    const auto& t = tokens.value();
    ASSERT_EQ(t.size(), 5U);
    EXPECT_EQ(t[0].kind, K::string_literal);
    EXPECT_EQ(t[0].lexeme, "'it''s'");
    EXPECT_EQ(t[1].kind, K::quoted_identifier);
    EXPECT_EQ(t[1].lexeme, "\"Mixed \"\"Case\"\"\"");
    EXPECT_EQ(t[2].kind, K::quoted_identifier);
    EXPECT_EQ(t[3].kind, K::string_literal);
    EXPECT_EQ(kinds("\"select\""), (std::vector<K>{K::quoted_identifier, K::end_of_input}));  // never a keyword

    EXPECT_EQ(lex_error("'abc").code, SqlErrc::unterminated_string);
    EXPECT_EQ(lex_error("'abc''").code, SqlErrc::unterminated_string);
    EXPECT_EQ(lex_error("\"abc").code, SqlErrc::unterminated_identifier);
    EXPECT_EQ(lex_error("`abc").code, SqlErrc::unterminated_identifier);
    EXPECT_EQ(lex_error("\"\"").code, SqlErrc::empty_identifier);
}

TEST(SqlLexer, BlobLiterals) {
    EXPECT_EQ(kinds("X'00ff' x'' xavier"),
              (std::vector<K>{K::blob_literal, K::blob_literal, K::identifier, K::end_of_input}));
    EXPECT_EQ(lex_error("X'abc'").code, SqlErrc::invalid_blob);
    EXPECT_EQ(lex_error("X'zz'").code, SqlErrc::invalid_blob);
    EXPECT_EQ(lex_error("X'00").code, SqlErrc::unterminated_string);
}

TEST(SqlLexer, Comments) {
    EXPECT_EQ(kinds("a -- comment ; b\n c /* x ; y */ d"),
              (std::vector<K>{K::identifier, K::identifier, K::identifier, K::end_of_input}));
    EXPECT_EQ(kinds("a/**/b"), (std::vector<K>{K::identifier, K::identifier, K::end_of_input}));
    EXPECT_EQ(kinds("1 - -2"), (std::vector<K>{K::integer_literal, K::minus, K::minus, K::integer_literal,
                                                K::end_of_input}));
    EXPECT_EQ(lex_error("a /* never closed").code, SqlErrc::unterminated_comment);
}

TEST(SqlLexer, IdentifierCharacters) {
    EXPECT_EQ(kinds("_a1$ b_2 caf\xC3\xA9"),
              (std::vector<K>{K::identifier, K::identifier, K::identifier, K::end_of_input}));
    const SqlError error = lex_error("a @ b");
    EXPECT_EQ(error.code, SqlErrc::unexpected_character);
    EXPECT_EQ(error.pos.column, 3U);
    EXPECT_EQ(lex_error(std::string_view("a\0b", 3)).code, SqlErrc::unexpected_character);
    EXPECT_EQ(lex_error("a | b").code, SqlErrc::unexpected_character);
    EXPECT_EQ(lex_error("a ! b").code, SqlErrc::unexpected_character);
}

TEST(SqlLexer, PositionsTrackLinesAndColumns) {
    const auto tokens = tokenize("SELECT a,\n  bb\r\n\tFROM t");
    ASSERT_TRUE(tokens.ok());
    const auto& t = tokens.value();
    ASSERT_EQ(t.size(), 7U);
    EXPECT_EQ(t[0].pos, (SourcePos{1, 1, 0}));
    EXPECT_EQ(t[1].pos, (SourcePos{1, 8, 7}));
    EXPECT_EQ(t[3].pos, (SourcePos{2, 3, 12}));
    EXPECT_EQ(t[3].lexeme, "bb");
    EXPECT_EQ(t[4].pos.line, 3U);
    EXPECT_EQ(t[4].pos.column, 2U);
    EXPECT_EQ(t[4].kind, K::kw_from);
    EXPECT_EQ(t[6].kind, K::end_of_input);
    EXPECT_EQ(t[6].pos.offset, 23U);
}

TEST(SqlLexer, NextKeepsReturningEndOfInput) {
    Lexer lexer("x");
    EXPECT_EQ(lexer.next().value().kind, K::identifier);
    EXPECT_EQ(lexer.next().value().kind, K::end_of_input);
    EXPECT_EQ(lexer.next().value().kind, K::end_of_input);
}

TEST(SqlLexer, FormatErrorDrawsCaret) {
    const std::string sql = "SELECT 1\nFROM t WHERE @";
    const SqlError error = lex_error(sql);
    EXPECT_EQ(format_error(error, sql), "2:14: error: unexpected '@'\n 2 | FROM t WHERE @\n   | " + std::string(13, ' ') + "^");
}

}  // namespace
}  // namespace blackbox::storage::sql
