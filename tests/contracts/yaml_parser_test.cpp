#include "blackbox/contracts/document.hpp"

#include "test_support.hpp"

#include <gtest/gtest.h>

#include <cmath>
#include <string>

namespace {

using namespace blackbox::contracts;
using blackbox::contracts::testing::render;

Node parse_ok(std::string_view text) {
    DocumentResult result = parse_yaml(text);
    EXPECT_TRUE(result.root.has_value()) << render(result.diagnostics, text);
    EXPECT_TRUE(result.diagnostics.empty());
    return result.root ? std::move(*result.root) : Node{};
}

Diagnostic parse_error(std::string_view text) {
    DocumentResult result = parse_yaml(text);
    EXPECT_FALSE(result.root.has_value()) << "expected a parse error for:\n" << text;
    EXPECT_EQ(result.diagnostics.size(), 1u);
    return result.diagnostics.empty() ? Diagnostic{} : result.diagnostics.front();
}

const Node& at(const Node& node, std::string_view key) {
    const Node* child = node.find(key);
    EXPECT_NE(child, nullptr) << "missing key " << key;
    static const Node kNull;
    return child != nullptr ? *child : kNull;
}

TEST(YamlParser, ParsesNestedBlockCollections) {
    const Node root = parse_ok(R"yaml(
server:
  name: api
  ports:
    - 80
    - 443
  limits:
    cpu: 2
)yaml");
    const Node& server = at(root, "server");
    EXPECT_EQ(at(server, "name").as_string(), "api");
    ASSERT_EQ(at(server, "ports").items().size(), 2u);
    EXPECT_EQ(at(server, "ports").items()[1].as_integer(), 443);
    EXPECT_EQ(at(at(server, "limits"), "cpu").as_integer(), 2);
}

TEST(YamlParser, ParsesCompactSequenceEntries) {
    const Node root = parse_ok(R"yaml(
ports:
- name: http
  port: 80
- name: https
  port: 443
-   - nested
    - pair
after: done
)yaml");
    const auto& ports = at(root, "ports").items();
    ASSERT_EQ(ports.size(), 3u);
    EXPECT_EQ(at(ports[0], "name").as_string(), "http");
    EXPECT_EQ(at(ports[1], "port").as_integer(), 443);
    ASSERT_TRUE(ports[2].is(NodeKind::sequence));
    EXPECT_EQ(ports[2].items()[1].as_string(), "pair");
    EXPECT_EQ(at(root, "after").as_string(), "done");
}

TEST(YamlParser, EmptyValuesAreNull) {
    const Node root = parse_ok("a:\nb: ~\nc: # comment only\nlist:\n  -\n  - x\n");
    EXPECT_TRUE(at(root, "a").is(NodeKind::null));
    EXPECT_TRUE(at(root, "b").is(NodeKind::null));
    EXPECT_TRUE(at(root, "c").is(NodeKind::null));
    const auto& list = at(root, "list").items();
    ASSERT_EQ(list.size(), 2u);
    EXPECT_TRUE(list[0].is(NodeKind::null));
    EXPECT_EQ(list[1].as_string(), "x");
}

TEST(YamlParser, ResolvesCoreSchemaScalars) {
    const Node root = parse_ok(
        "[~, null, NULL, true, False, 42, -7, +3, 016, 0x1F, 0o17, 1.5, 1e3, 3., .5, .inf, -.Inf, .nan,"
        " no, yes, 1_000, 0x, 10s, \"42\", '~']");
    const auto& v = root.items();
    ASSERT_EQ(v.size(), 25u);
    EXPECT_TRUE(v[0].is(NodeKind::null));
    EXPECT_TRUE(v[1].is(NodeKind::null));
    EXPECT_TRUE(v[2].is(NodeKind::null));
    EXPECT_TRUE(v[3].as_bool());
    EXPECT_FALSE(v[4].as_bool());
    EXPECT_EQ(v[5].as_integer(), 42);
    EXPECT_EQ(v[6].as_integer(), -7);
    EXPECT_EQ(v[7].as_integer(), 3);
    EXPECT_EQ(v[8].as_integer(), 16);
    EXPECT_EQ(v[9].as_integer(), 31);
    EXPECT_EQ(v[10].as_integer(), 15);
    EXPECT_DOUBLE_EQ(v[11].as_float(), 1.5);
    EXPECT_DOUBLE_EQ(v[12].as_float(), 1000.0);
    EXPECT_DOUBLE_EQ(v[13].as_float(), 3.0);
    EXPECT_DOUBLE_EQ(v[14].as_float(), 0.5);
    EXPECT_TRUE(std::isinf(v[15].as_float()) && v[15].as_float() > 0);
    EXPECT_TRUE(std::isinf(v[16].as_float()) && v[16].as_float() < 0);
    EXPECT_TRUE(std::isnan(v[17].as_float()));
    EXPECT_EQ(v[18].as_string(), "no");    // YAML 1.2: no "Norway problem"
    EXPECT_EQ(v[19].as_string(), "yes");
    EXPECT_EQ(v[20].as_string(), "1_000");
    EXPECT_EQ(v[21].as_string(), "0x");
    EXPECT_EQ(v[22].as_string(), "10s");
    EXPECT_EQ(v[23].as_string(), "42");     // quoted scalars are always strings
    EXPECT_EQ(v[24].as_string(), "~");
}

TEST(YamlParser, ParsesQuotedScalars) {
    const Node root = parse_ok(R"yaml(
double: "tab\tquote\" e\u00e9 \x41 \U0001F600 \\"
single: 'it''s a \n literal'
url: http://example.com/a#b
hash: value # trailing comment
spaced: "  padded  "
)yaml");
    EXPECT_EQ(at(root, "double").as_string(), "tab\tquote\" e\xC3\xA9 A \xF0\x9F\x98\x80 \\");
    EXPECT_EQ(at(root, "single").as_string(), "it's a \\n literal");
    EXPECT_EQ(at(root, "url").as_string(), "http://example.com/a#b");
    EXPECT_EQ(at(root, "hash").as_string(), "value");
    EXPECT_EQ(at(root, "spaced").as_string(), "  padded  ");
}

TEST(YamlParser, FoldsMultiLineQuotedScalars) {
    const Node root = parse_ok("msg: \"first   \n  second\n\n  third \\\n  joined\"\nother: 'a\n  b'\n");
    EXPECT_EQ(at(root, "msg").as_string(), "first second\nthird joined");
    EXPECT_EQ(at(root, "other").as_string(), "a b");
}

TEST(YamlParser, ParsesFlowCollections) {
    const Node root = parse_ok(R"yaml(
list: [1, two, "three", [4], {five: 5},]
map: {a: 1, "b": [x, y], c:, d}
multi: [
  alpha,   # comment inside flow
  beta
]
empty: [[], {}]
)yaml");
    const auto& list = at(root, "list").items();
    ASSERT_EQ(list.size(), 5u);
    EXPECT_EQ(list[1].as_string(), "two");
    EXPECT_EQ(list[3].items()[0].as_integer(), 4);
    EXPECT_EQ(at(list[4], "five").as_integer(), 5);
    const Node& map = at(root, "map");
    EXPECT_EQ(at(map, "a").as_integer(), 1);
    EXPECT_EQ(at(map, "b").items()[1].as_string(), "y");
    EXPECT_TRUE(at(map, "c").is(NodeKind::null));
    EXPECT_TRUE(at(map, "d").is(NodeKind::null));
    ASSERT_EQ(at(root, "multi").items().size(), 2u);
    EXPECT_EQ(at(root, "multi").items()[1].as_string(), "beta");
    EXPECT_TRUE(at(root, "empty").items()[1].members().empty());
}

TEST(YamlParser, ParsesLiteralBlockScalarsWithChomping) {
    const Node root = parse_ok("clip: |\n  one\n  two\n\nstrip: |-\n  one\n\nkeep: |+\n  one\n\n\nlast: x\n");
    EXPECT_EQ(at(root, "clip").as_string(), "one\ntwo\n");
    EXPECT_EQ(at(root, "strip").as_string(), "one");
    EXPECT_EQ(at(root, "keep").as_string(), "one\n\n\n");
    EXPECT_EQ(at(root, "last").as_string(), "x");
}

TEST(YamlParser, ParsesFoldedBlockScalars) {
    const Node root = parse_ok(
        "text: >\n  folded\n  line\n\n  next para\n    indented\n  end\nexplicit: |2\n    leading\n  base\n");
    EXPECT_EQ(at(root, "text").as_string(), "folded line\nnext para\n  indented\nend\n");
    EXPECT_EQ(at(root, "explicit").as_string(), "  leading\nbase\n");
}

TEST(YamlParser, BlockScalarInSequence) {
    const Node root = parse_ok("cmds:\n  - |\n    echo hi\n  - plain\n");
    const auto& cmds = at(root, "cmds").items();
    ASSERT_EQ(cmds.size(), 2u);
    EXPECT_EQ(cmds[0].as_string(), "echo hi\n");
    EXPECT_EQ(cmds[1].as_string(), "plain");
}

TEST(YamlParser, AcceptsDocumentMarkersCrlfAndBom) {
    const Node root = parse_ok("\xEF\xBB\xBF# header\r\n---\r\na: 1\r\nb:\r\n  - x\r\n...\r\n# trailer\r\n");
    EXPECT_EQ(at(root, "a").as_integer(), 1);
    EXPECT_EQ(at(root, "b").items()[0].as_string(), "x");
    EXPECT_EQ(root.location().line, 3u);
    EXPECT_EQ(root.location().column, 1u);
}

TEST(YamlParser, EmptyDocumentIsNull) {
    EXPECT_TRUE(parse_ok("").is(NodeKind::null));
    EXPECT_TRUE(parse_ok("# only a comment\n\n").is(NodeKind::null));
    EXPECT_TRUE(parse_ok("---\n...\n").is(NodeKind::null));
}

TEST(YamlParser, RecordsSourceLocations) {
    const Node root = parse_ok("a:\n  b: [1, 2]\n  c: hello\nlist:\n  - k: v\n");
    const Node& a = at(root, "a");
    EXPECT_EQ(a.location().line, 2u);
    EXPECT_EQ(a.location().column, 3u);
    EXPECT_EQ(at(a, "b").items()[1].location().column, 10u);
    EXPECT_EQ(at(a, "c").location().line, 3u);
    EXPECT_EQ(at(a, "c").location().column, 6u);
    const Node& entry = at(root, "list").items()[0];
    EXPECT_EQ(entry.members()[0].key_location.line, 5u);
    EXPECT_EQ(entry.members()[0].key_location.column, 5u);
}

TEST(YamlParser, ReportsErrorsWithLocation) {
    struct Case {
        const char* input;
        DiagnosticCode code;
        std::uint32_t line;
        std::uint32_t column;
        const char* message_fragment;
    };
    const Case cases[] = {
        {"a:\n\tb: 1\n", DiagnosticCode::syntax_error, 2, 1, "tab characters"},
        {"a: 1\n  b: 2\n", DiagnosticCode::syntax_error, 2, 3, "unexpected indentation"},
        {"a: 1\nb: 2\na: 3\n", DiagnosticCode::duplicate_key, 3, 1, "duplicate mapping key 'a'"},
        {"key: a: b\n", DiagnosticCode::syntax_error, 1, 7, "mapping values are not allowed"},
        {"key: - a\n", DiagnosticCode::syntax_error, 1, 6, "cannot start on the same line"},
        {"a: 1\n- b\n", DiagnosticCode::syntax_error, 2, 1, "found a sequence entry"},
        {"a: 1\njust text\n", DiagnosticCode::syntax_error, 2, 1, "expected a mapping entry"},
        {"a: &x 1\n", DiagnosticCode::unsupported_feature, 1, 4, "anchors"},
        {"a: *x\n", DiagnosticCode::unsupported_feature, 1, 4, "aliases"},
        {"a: !!str 1\n", DiagnosticCode::unsupported_feature, 1, 4, "tags"},
        {"<<: {a: 1}\n", DiagnosticCode::unsupported_feature, 1, 1, "merge keys"},
        {"%YAML 1.2\n---\na: 1\n", DiagnosticCode::unsupported_feature, 1, 1, "directives"},
        {"a: 1\n---\nb: 2\n", DiagnosticCode::unsupported_feature, 2, 1, "multiple documents"},
        {"? complex\n: value\n", DiagnosticCode::unsupported_feature, 1, 1, "complex mapping keys"},
        {"--- a: 1\n", DiagnosticCode::unsupported_feature, 1, 5, "content on the '---' line"},
        {"a: \"open\n", DiagnosticCode::syntax_error, 1, 4, "unterminated double-quoted string"},
        {"a: 'open\n", DiagnosticCode::syntax_error, 1, 4, "unterminated single-quoted string"},
        {"a: [1, 2\n", DiagnosticCode::syntax_error, 1, 4, "unterminated flow sequence"},
        {"a: {x: 1\n", DiagnosticCode::syntax_error, 1, 4, "unterminated flow mapping"},
        {"a: [x: 1]\n", DiagnosticCode::unsupported_feature, 1, 5, "single-pair mappings"},
        {"a: [[1] 2]\n", DiagnosticCode::syntax_error, 1, 9, "expected ',' or ']'"},
        {"a: [1,,2]\n", DiagnosticCode::syntax_error, 1, 7, "expected a value before ','"},
        {"a: {x: 1, x: 2}\n", DiagnosticCode::duplicate_key, 1, 11, "duplicate mapping key 'x'"},
        {"a: \"bad \\q\"\n", DiagnosticCode::syntax_error, 1, 9, "invalid escape sequence"},
        {"a: \"\\ud800\"\n", DiagnosticCode::syntax_error, 1, 5, "invalid Unicode code point"},
        {"a: \"x\" trailing\n", DiagnosticCode::syntax_error, 1, 8, "after the value"},
        {"a: |x\n  text\n", DiagnosticCode::syntax_error, 1, 5, "invalid block scalar header"},
        {"a: @x\n", DiagnosticCode::syntax_error, 1, 4, "reserved indicator"},
        {"a: [|]\n", DiagnosticCode::syntax_error, 1, 5, "block scalars are not allowed inside flow"},
        {"a: 99999999999999999999\n", DiagnosticCode::out_of_range, 1, 4, "does not fit"},
        {"a: 1\x01\n", DiagnosticCode::syntax_error, 1, 5, "control character"},
        {"a: \xFF\n", DiagnosticCode::invalid_encoding, 1, 4, "not valid UTF-8"},
        {"a:\n  b: 1\n c: 2\n", DiagnosticCode::syntax_error, 3, 2, "unexpected indentation"},
        {"  a: 1\nb: 2\n", DiagnosticCode::syntax_error, 2, 1, "check the indentation"},
        {"a: 1\n...\nb: 2\n", DiagnosticCode::syntax_error, 3, 1, "after the document end marker"},
    };
    for (const Case& c : cases) {
        const Diagnostic d = parse_error(c.input);
        const std::string context = std::string("input:\n") + c.input + "\n" + render({d}, c.input);
        EXPECT_EQ(d.code, c.code) << context;
        EXPECT_EQ(d.location.line, c.line) << context;
        EXPECT_EQ(d.location.column, c.column) << context;
        EXPECT_NE(d.message.find(c.message_fragment), std::string::npos) << context;
    }
}

TEST(YamlParser, DuplicateKeyHintPointsAtFirstDefinition) {
    const Diagnostic d = parse_error("spec:\n  name: a\n  name: b\n");
    EXPECT_EQ(d.hint, "first defined at line 2, column 3");
}

TEST(YamlParser, LimitsNestingDepth) {
    EXPECT_EQ(parse_error(std::string(10'000, '[')).code, DiagnosticCode::nesting_too_deep);

    std::string block;
    for (std::size_t i = 0; i < kMaxNestingDepth + 10; ++i) {
        block += std::string(i, ' ') + "k:\n";
    }
    EXPECT_EQ(parse_error(block).code, DiagnosticCode::nesting_too_deep);

    std::string dashes;
    for (std::size_t i = 0; i < kMaxNestingDepth + 10; ++i) {
        dashes += "- ";
    }
    EXPECT_EQ(parse_error(dashes + "x\n").code, DiagnosticCode::nesting_too_deep);
}

TEST(YamlParser, JsonIsAcceptedAsFlowYaml) {
    const Node root = parse_ok(R"({"a": [1, 2.5, "x", true, null], "b": {"c": "d"}})");
    EXPECT_EQ(at(root, "a").items()[1].as_float(), 2.5);
    EXPECT_EQ(at(at(root, "b"), "c").as_string(), "d");
}

}  // namespace
