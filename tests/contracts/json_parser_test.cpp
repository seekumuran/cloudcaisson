#include "blackbox/contracts/document.hpp"

#include "test_support.hpp"

#include <gtest/gtest.h>

#include <cmath>
#include <stdexcept>
#include <string>

namespace {

using namespace blackbox::contracts;
using blackbox::contracts::testing::render;

Node parse_ok(std::string_view text) {
    DocumentResult result = parse_json(text);
    EXPECT_TRUE(result.root.has_value()) << render(result.diagnostics, text);
    EXPECT_TRUE(result.diagnostics.empty());
    return result.root ? std::move(*result.root) : Node{};
}

Diagnostic parse_error(std::string_view text) {
    DocumentResult result = parse_json(text);
    EXPECT_FALSE(result.root.has_value()) << "expected a parse error for: " << text;
    EXPECT_EQ(result.diagnostics.size(), 1u);
    return result.diagnostics.empty() ? Diagnostic{} : result.diagnostics.front();
}

TEST(JsonParser, ParsesAllValueKinds) {
    const Node root = parse_ok(R"({"n": null, "t": true, "f": false, "i": -42, "d": 2.5e-3, "s": "x",
                                   "a": [1, [2]], "o": {"k": {}}})");
    ASSERT_TRUE(root.is(NodeKind::mapping));
    EXPECT_TRUE(root.find("n")->is(NodeKind::null));
    EXPECT_TRUE(root.find("t")->as_bool());
    EXPECT_FALSE(root.find("f")->as_bool());
    EXPECT_EQ(root.find("i")->as_integer(), -42);
    EXPECT_DOUBLE_EQ(root.find("d")->as_float(), 0.0025);
    EXPECT_EQ(root.find("s")->as_string(), "x");
    EXPECT_EQ(root.find("a")->items().size(), 2u);
    EXPECT_EQ(root.find("a")->items()[1].items()[0].as_integer(), 2);
    EXPECT_TRUE(root.find("o")->find("k")->members().empty());
    EXPECT_EQ(root.find("missing"), nullptr);
}

TEST(JsonParser, PreservesMemberOrder) {
    const Node root = parse_ok(R"({"z": 1, "a": 2, "m": 3})");
    ASSERT_EQ(root.members().size(), 3u);
    EXPECT_EQ(root.members()[0].key, "z");
    EXPECT_EQ(root.members()[1].key, "a");
    EXPECT_EQ(root.members()[2].key, "m");
}

TEST(JsonParser, DecodesEscapes) {
    const Node root = parse_ok(R"(["\"\\\/\b\f\n\r\t", "\u00e9", "\ud83d\ude00", "\u0000"])");
    EXPECT_EQ(root.items()[0].as_string(), "\"\\/\b\f\n\r\t");
    EXPECT_EQ(root.items()[1].as_string(), "\xC3\xA9");
    EXPECT_EQ(root.items()[2].as_string(), "\xF0\x9F\x98\x80");
    EXPECT_EQ(root.items()[3].as_string(), std::string(1, '\0'));
}

TEST(JsonParser, HandlesIntegerLimits) {
    EXPECT_EQ(parse_ok("9223372036854775807").as_integer(), INT64_MAX);
    EXPECT_EQ(parse_ok("-9223372036854775808").as_integer(), INT64_MIN);
    EXPECT_EQ(parse_error("9223372036854775808").code, DiagnosticCode::out_of_range);
    EXPECT_EQ(parse_error("1e400").code, DiagnosticCode::out_of_range);
}

TEST(JsonParser, RecordsSourceLocations) {
    const Node root = parse_ok("{\n  \"a\": [1,\n    \"two\"]\n}");
    EXPECT_EQ(root.location().line, 1u);
    const Member& a = root.members()[0];
    EXPECT_EQ(a.key_location.line, 2u);
    EXPECT_EQ(a.key_location.column, 3u);
    const Node& two = a.value.items()[1];
    EXPECT_EQ(two.location().line, 3u);
    EXPECT_EQ(two.location().column, 5u);
}

TEST(JsonParser, CountsColumnsInCodePoints) {
    const Node root = parse_ok("{\"\xC3\xA9\xC3\xA9\": 1}");
    EXPECT_EQ(root.members()[0].value.location().column, 8u);
}

TEST(JsonParser, SkipsByteOrderMark) {
    const Node root = parse_ok("\xEF\xBB\xBF{\"a\": 1}");
    EXPECT_EQ(root.location().column, 1u);
}

TEST(JsonParser, ReportsSyntaxErrorsWithLocation) {
    struct Case {
        const char* input;
        DiagnosticCode code;
        std::uint32_t line;
        std::uint32_t column;
        const char* message_fragment;
    };
    const Case cases[] = {
        {"", DiagnosticCode::syntax_error, 1, 1, "document is empty"},
        {"{\"a\": 1,}", DiagnosticCode::syntax_error, 1, 9, "trailing comma"},
        {"[1, 2,]", DiagnosticCode::syntax_error, 1, 7, "trailing comma"},
        {"{\"a\": 1 // note\n}", DiagnosticCode::syntax_error, 1, 9, "comments are not allowed"},
        {"{\"a\": 1, \"a\": 2}", DiagnosticCode::duplicate_key, 1, 10, "duplicate object key 'a'"},
        {"{\n  \"a\": tru\n}", DiagnosticCode::syntax_error, 2, 8, "invalid literal 'tru'"},
        {"[True]", DiagnosticCode::syntax_error, 1, 2, "invalid literal 'True'"},
        {"[01]", DiagnosticCode::syntax_error, 1, 2, "leading zeros"},
        {"[1.]", DiagnosticCode::syntax_error, 1, 4, "after the decimal point"},
        {"[1e]", DiagnosticCode::syntax_error, 1, 4, "exponent"},
        {"[-]", DiagnosticCode::syntax_error, 1, 3, "expected a digit"},
        {"[\"abc", DiagnosticCode::syntax_error, 1, 2, "unterminated string"},
        {"[\"a\nb\"]", DiagnosticCode::syntax_error, 1, 4, "must be escaped"},
        {"[\"\\q\"]", DiagnosticCode::syntax_error, 1, 3, "invalid escape sequence '\\q'"},
        {"[\"\\u12G4\"]", DiagnosticCode::syntax_error, 1, 7, "hexadecimal digit"},
        {"[\"\\udc00\"]", DiagnosticCode::syntax_error, 1, 3, "unpaired low surrogate"},
        {"[\"\\ud800x\"]", DiagnosticCode::syntax_error, 1, 3, "high surrogate"},
        {"['a']", DiagnosticCode::syntax_error, 1, 2, "double quotes"},
        {"{a: 1}", DiagnosticCode::syntax_error, 1, 2, "double-quoted object key"},
        {"{\"a\" 1}", DiagnosticCode::syntax_error, 1, 6, "expected ':'"},
        {"{\"a\": 1 \"b\": 2}", DiagnosticCode::syntax_error, 1, 9, "expected ',' or '}'"},
        {"[1 2]", DiagnosticCode::syntax_error, 1, 4, "expected ',' or ']'"},
        {"{\"a\": [1, 2}", DiagnosticCode::syntax_error, 1, 12, "expected ',' or ']'"},
        {"{\"a\": 1", DiagnosticCode::syntax_error, 1, 1, "unterminated object"},
        {"[1, 2", DiagnosticCode::syntax_error, 1, 1, "unterminated array"},
        {"{} {}", DiagnosticCode::syntax_error, 1, 4, "after the top-level value"},
        {"[@]", DiagnosticCode::syntax_error, 1, 2, "unexpected '@'"},
        {"[\"\xC3\x28\"]", DiagnosticCode::invalid_encoding, 1, 3, "not valid UTF-8"},
    };
    for (const Case& c : cases) {
        const Diagnostic d = parse_error(c.input);
        EXPECT_EQ(d.code, c.code) << c.input << "\n" << render({d}, c.input);
        EXPECT_EQ(d.location.line, c.line) << c.input << "\n" << render({d}, c.input);
        EXPECT_EQ(d.location.column, c.column) << c.input << "\n" << render({d}, c.input);
        EXPECT_NE(d.message.find(c.message_fragment), std::string::npos) << c.input << "\n" << render({d}, c.input);
        EXPECT_EQ(d.severity, Severity::error);
    }
}

TEST(JsonParser, DuplicateKeyHintPointsAtFirstDefinition) {
    const Diagnostic d = parse_error("{\n  \"a\": 1,\n  \"a\": 2\n}");
    EXPECT_EQ(d.location.line, 3u);
    EXPECT_EQ(d.hint, "first defined at line 2, column 3");
}

TEST(JsonParser, LimitsNestingDepth) {
    const std::string ok = std::string(kMaxNestingDepth, '[') + std::string(kMaxNestingDepth, ']');
    EXPECT_TRUE(parse_json(ok).root.has_value());
    const std::string deep(100'000, '[');
    EXPECT_EQ(parse_error(deep).code, DiagnosticCode::nesting_too_deep);
}

TEST(Node, TypedAccessorsRejectWrongKind) {
    const Node node = parse_ok("\"text\"");
    EXPECT_THROW((void)node.as_integer(), std::logic_error);
    EXPECT_THROW((void)node.members(), std::logic_error);
    EXPECT_EQ(node.find("x"), nullptr);
}

}  // namespace
