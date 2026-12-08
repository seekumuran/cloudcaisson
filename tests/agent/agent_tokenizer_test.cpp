// bb-agent tokenizer, Unicode primitives, chat template and tool contracts. Exact parity with
// the Python tokenizer is checked separately (python/tests/test_agent_parity.py).

#include "agent_test_support.hpp"

#include <algorithm>
#include <cstring>

namespace {

using namespace blackbox;
using namespace blackbox::agent;
using namespace blackbox::agent::testing;

std::u32string u32(std::string_view utf8) {
    std::u32string out;
    EXPECT_TRUE(utf8_decode(utf8, out)) << utf8;
    return out;
}

std::string u8(const std::u32string& s) {
    std::string out;
    for (const char32_t c : s) {
        utf8_append(out, c);
    }
    return out;
}

std::vector<std::string> chunks(std::string_view text) {
    const std::u32string t = u32(text);
    std::vector<std::string> out;
    for (const auto& [b, e] : pretokenize(t)) {
        out.push_back(u8(t.substr(b, e - b)));
    }
    return out;
}

TEST(AgentUnicode, Utf8IsStrict) {
    std::u32string out;
    EXPECT_TRUE(utf8_decode("a\xC3\xA9\xE2\x82\xAC\xF0\x9F\x98\x80", out));
    EXPECT_EQ(out, (std::u32string{U'a', 0xE9, 0x20AC, 0x1F600}));
    for (const std::string_view bad :
         {"\x80", "\xC0\xAF", "\xC3", "\xE0\x80\xAF", "\xED\xA0\x80", "\xF4\x90\x80\x80", "\xF8\x88\x80\x80\x80"}) {
        EXPECT_FALSE(utf8_decode(bad, out)) << ::testing::PrintToString(std::string(bad));
    }
}

TEST(AgentUnicode, SanitizeMatchesPythonReplace) {
    // bytes.decode("utf-8", "replace") results, computed with CPython.
    EXPECT_EQ(utf8_sanitize("ok"), "ok");
    EXPECT_EQ(utf8_sanitize("\xE2\x82"), "\xEF\xBF\xBD");                 // truncated: one U+FFFD
    EXPECT_EQ(utf8_sanitize("\xE2\x82\x41"), "\xEF\xBF\xBD" "A");
    EXPECT_EQ(utf8_sanitize("\xED\xA0\x80"), "\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD");  // surrogate: 3
    EXPECT_EQ(utf8_sanitize("\xF0\x9F\x98"), "\xEF\xBF\xBD");
    EXPECT_EQ(utf8_sanitize("\xFF\xC3\xA9"), "\xEF\xBF\xBD\xC3\xA9");
}

TEST(AgentUnicode, NfcComposesReordersAndRespectsExclusions) {
    EXPECT_EQ(u8(normalize_nfc(u32("e\xCC\x81"))), "\xC3\xA9");                         // e + acute -> é
    EXPECT_EQ(u8(normalize_nfc(u32("\xE1\x84\x80\xE1\x85\xA1\xE1\x86\xA8"))), "\xEA\xB0\x81");  // jamo -> 각
    EXPECT_EQ(u8(normalize_nfc(u32("\xEA\xB0\x81"))), "\xEA\xB0\x81");                  // syllable stays
    // a + dot below (220) + acute (230), given in the wrong order: reordered, then composed.
    EXPECT_EQ(u8(normalize_nfc(u32("a\xCC\x81\xCC\xA3"))), "\xE1\xBA\xA1\xCC\x81");      // ạ + acute
    EXPECT_EQ(u8(normalize_nfc(u32("\xE0\xA5\x98"))), "\xE0\xA4\x95\xE0\xA4\xBC");      // U+0958: excluded
    EXPECT_EQ(u8(normalize_nfc(u32("\xE2\x84\xAB"))), "\xC3\x85");                      // Angstrom sign -> Å
    EXPECT_EQ(u8(normalize_nfc(u32("\xEF\xAC\x81"))), "\xEF\xAC\x81");                  // fi ligature: NFKC only
    EXPECT_EQ(unicode_version(), "13.0.0");
}

TEST(AgentUnicode, PretokenizerMatchesThePythonExamples) {
    // Same expectations as python/tests/test_normalization_pretokenize.py.
    EXPECT_EQ(chunks("Hello world! It's 12345 dogs.\n\n  x  "),
              (std::vector<std::string>{"Hello", " world", "!", " It", "'s", " ", "123", "45", " dogs", ".\n\n", " ",
                                        " x", "  "}));
    EXPECT_EQ(chunks("I'LL do"), (std::vector<std::string>{"I", "'LL", " do"}));
    EXPECT_EQ(chunks("a  \n\tb"), (std::vector<std::string>{"a", "  \n", "\tb"}));
    EXPECT_EQ(chunks("foo(bar);\n"), (std::vector<std::string>{"foo", "(bar", ");\n"}));
    EXPECT_EQ(chunks("cafe\xCC\x81!"), (std::vector<std::string>{"cafe\xCC\x81", "!"}));
    EXPECT_EQ(chunks("1234567"), (std::vector<std::string>{"123", "456", "7"}));
}

TEST(AgentTokenizer, RoundTripsAndSerializes) {
    // Merges: "ab" (320), "abc" (321)
    const Tokenizer tok(default_specials(), {{64 + 'a', 64 + 'b'}, {320, 64 + 'c'}}, Normalization::nfc);
    EXPECT_EQ(tok.vocab_size(), 64u + 256u + 2u);
    EXPECT_EQ(tok.encode("abc abx", SpecialMode::as_text),
              (std::vector<std::uint32_t>{321, 64 + ' ', 320, 64 + 'x'}));
    const std::vector<std::byte> bytes = tok.to_bytes();
    const Tokenizer back = Tokenizer::from_bytes(bytes);
    EXPECT_EQ(back.merges(), tok.merges());
    EXPECT_EQ(back.to_bytes(), bytes);
    const std::string text = "Grüße, 世界! e\xCC\x81 \xF0\x9F\x98\x80 abc";
    const auto ids = tok.encode(text, SpecialMode::as_text);
    EXPECT_EQ(tok.decode_text(ids), "Grüße, 世界! \xC3\xA9 \xF0\x9F\x98\x80 abc");  // NFC applied

    for (const std::size_t pos : {std::size_t{0}, std::size_t{9}, std::size_t{40}, bytes.size() - 1}) {
        std::vector<std::byte> corrupt = bytes;
        corrupt[pos] ^= std::byte{1};
        EXPECT_THROW((void)Tokenizer::from_bytes(corrupt), TokenizerError) << pos;
    }
    EXPECT_THROW((void)Tokenizer::from_bytes(std::span(bytes).first(bytes.size() - 1)), TokenizerError);
    EXPECT_THROW(Tokenizer(default_specials(), {}, Normalization::nfkc), TokenizerError);
    EXPECT_THROW(Tokenizer(default_specials(), {{64, 320}}, Normalization::nfc), TokenizerError);  // forward ref
    EXPECT_THROW(Tokenizer(default_specials(), {{64, 65}, {64, 65}}, Normalization::nfc), TokenizerError);
    EXPECT_THROW(Tokenizer({"<|a|>", "<|a|>"}, {}, Normalization::nfc), TokenizerError);
}

TEST(AgentTokenizer, SpecialModes) {
    const Tokenizer tok = byte_tokenizer();
    const std::string text = "x<|tool_call|>y";
    const auto as_text = tok.encode(text, SpecialMode::as_text);
    EXPECT_EQ(std::count(as_text.begin(), as_text.end(), tok.special_id("<|tool_call|>")), 0);
    EXPECT_EQ(tok.decode(as_text), text);
    const auto allowed = tok.encode(text, SpecialMode::allow);
    EXPECT_EQ(allowed, (std::vector<std::uint32_t>{64 + 'x', 8, 64 + 'y'}));
    EXPECT_THROW((void)tok.encode(text, SpecialMode::reject), TokenizerError);
    EXPECT_THROW((void)tok.encode("\xC3", SpecialMode::as_text), TokenizerError);
    EXPECT_EQ(tok.decode(allowed, true), "xy");
    EXPECT_THROW((void)tok.token_bytes(tok.vocab_size()), TokenizerError);
}

TEST(AgentChat, CanonicalJsonMatchesPythonJsonDumps) {
    EXPECT_EQ(canonical_json(R"({ "b": [1, true, null], "a": "x\ny\u0001\"" })").value(),
              R"({"a":"x\ny\u0001\"","b":[1,true,null]})");
    EXPECT_EQ(canonical_json(R"({"é":1,"z":2,"a":3})").value(), "{\"a\":3,\"z\":2,\"\xC3\xA9\":1}");
    std::string why;
    EXPECT_FALSE(canonical_json(R"({"x":1.5})", &why));
    EXPECT_NE(why.find("decimal string"), std::string::npos);
    EXPECT_FALSE(canonical_json("{"));
}

TEST(AgentChat, ParsesTheAssistantGrammarStrictly) {
    const Tokenizer tok = byte_tokenizer();
    const ChatTemplate chat(tok);
    auto ids = tok.encode("Checking.", SpecialMode::as_text);
    const auto call = chat.encode_tool_call({"sql.query", R"({ "question" : "q" })"});
    ids.insert(ids.end(), call.begin(), call.end());
    ids.push_back(chat.end_of_turn());
    const AssistantParse p = chat.parse_assistant(ids, true);
    ASSERT_FALSE(p.error) << *p.error;
    EXPECT_TRUE(p.finished);
    EXPECT_EQ(p.content, "Checking.");
    ASSERT_EQ(p.tool_calls.size(), 1u);
    EXPECT_EQ(p.tool_calls[0], (ChatToolCall{"sql.query", R"({"question":"q"})"}));

    const auto sid = [&](const char* n) { return tok.special_id(n); };
    const auto name = tok.encode("f", SpecialMode::as_text);
    const std::vector<std::vector<std::uint32_t>> bad = {
        {sid("<|tool_call|>"), sid("<|tool_call|>")},
        {sid("<|/tool_call|>")},
        // A second close after a valid call must not replay that call's buffers.
        [&] {
            auto v = chat.encode_tool_call({"f", "{}"});
            v.push_back(sid("<|/tool_call|>"));
            return v;
        }(),
        {sid("<|tool_call|>"), name[0], sid("<|end_of_turn|>")},
        {sid("<|system|>")},
        {tok.vocab_size()},
    };
    for (const auto& b : bad) {
        EXPECT_TRUE(chat.parse_assistant(b).error.has_value());
    }
    EXPECT_FALSE(chat.parse_assistant(tok.encode("no end", SpecialMode::as_text)).finished);
    EXPECT_TRUE(chat.parse_assistant(tok.encode("no end", SpecialMode::as_text), true).error.has_value());
    EXPECT_THROW((void)chat.encode_tool_call({"bad name", "{}"}), std::invalid_argument);
    EXPECT_THROW((void)chat.encode_tool_call({"f", "[1]"}), std::invalid_argument);
}

TEST(AgentTools, SchemasAreStrictAndFailClosed) {
    const auto error_of = [](std::string_view json) {
        auto r = parse_arg_schema(json);
        return std::holds_alternative<std::string>(r) ? std::get<std::string>(r) : std::string();
    };
    EXPECT_NE(error_of(R"({"type":"object","properties":{}})").find("additionalProperties"), std::string::npos);
    EXPECT_NE(error_of(R"({"type":"object","additionalProperties":false,"properties":{"s":{"type":"string"}}})")
                  .find("maxLength"),
              std::string::npos);
    EXPECT_NE(error_of(R"({"type":"object","additionalProperties":false,"properties":{"n":{"type":"number"}}})")
                  .find("unsupported type"),
              std::string::npos);
    EXPECT_NE(error_of(R"({"type":"object","additionalProperties":false,"pattern":"x"})").find("not allowed"),
              std::string::npos);
    EXPECT_NE(error_of(R"({"type":"object","additionalProperties":false,"required":["x"]})").find("not a declared"),
              std::string::npos);
    EXPECT_NE(error_of(R"({"type":"string","maxLength":3})").find("must be an object"), std::string::npos);
    EXPECT_NE(error_of(R"({"type":"object","additionalProperties":false,"properties":{"a":{"type":"array","items":{"type":"boolean"}}}})")
                  .find("maxItems"),
              std::string::npos);

    auto parsed = parse_arg_schema(R"({"type":"object","additionalProperties":false,"required":["amount","n"],
      "properties":{"amount":{"type":"string","format":"decimal"},"cur":{"type":"string","format":"currency"},
                    "n":{"type":"integer","minimum":1,"maximum":5},"kind":{"type":"string","enum":["a","b"]},
                    "tags":{"type":"array","maxItems":2,"items":{"type":"string","maxLength":3}}}})");
    ASSERT_TRUE(std::holds_alternative<ArgSchema>(parsed)) << std::get<std::string>(parsed);
    const ArgSchema& s = std::get<ArgSchema>(parsed);
    const auto check = [&](std::string_view json) {
        auto doc = contracts::parse_json(json);
        EXPECT_TRUE(doc.root.has_value()) << json;
        const auto e = validate_arguments(s, *doc.root);
        return e.value_or("");
    };
    EXPECT_EQ(check(R"({"amount":"12.50","n":2,"cur":"USD","kind":"a","tags":["x","yz"]})"), "");
    EXPECT_NE(check(R"({"amount":"1e3","n":2})").find("$.amount"), std::string::npos);
    EXPECT_NE(check(R"({"amount":"1","n":6})").find("<= 5"), std::string::npos);
    EXPECT_NE(check(R"({"amount":"1","n":1,"cur":"usd"})").find("ISO 4217"), std::string::npos);
    EXPECT_NE(check(R"({"amount":"1","n":1,"kind":"c"})").find("allowed values"), std::string::npos);
    EXPECT_NE(check(R"({"amount":"1","n":1,"tags":["a","b","c"]})").find("items"), std::string::npos);
    EXPECT_NE(check(R"({"amount":"1","n":1,"tags":["long"]})").find("$.tags[0]"), std::string::npos);
    EXPECT_NE(check(R"({"amount":"1"})").find("missing required property \"n\""), std::string::npos);
    EXPECT_NE(check(R"({"amount":"1","n":1,"x":0})").find("unexpected property"), std::string::npos);
    EXPECT_NE(check(R"({"amount":"1","n":true})").find("integer"), std::string::npos);
    EXPECT_NE(check("{\"amount\":\"1\",\"n\":1,\"kind\":\"a\\u0000\"}"), "");
    // schema_json is canonical and re-parses to the same schema.
    const std::string json = schema_json(s);
    EXPECT_EQ(canonical_json(json).value(), json);
    EXPECT_EQ(schema_json(std::get<ArgSchema>(parse_arg_schema(json))), json);
}

TEST(AgentTools, DecimalsAreExactAndOverflowChecked) {
    const policy::Amount a{25, 2};  // 0.25
    EXPECT_EQ(decimal_multiply(a, 1000)->to_string(), "250.00");
    EXPECT_EQ(decimal_add({1, 1}, {25, 2})->to_string(), "0.35");
    EXPECT_FALSE(decimal_multiply({INT64_MAX / 2, 0}, 3).has_value());
    EXPECT_FALSE(decimal_add({INT64_MAX, 0}, {1, 0}).has_value());
    EXPECT_FALSE(decimal_add({INT64_MAX / 5, 0}, {1, 1}).has_value());  // rescale overflows
    EXPECT_EQ(to_amount(storage::sql::Decimal{1234, 2})->to_string(), "12.34");
    EXPECT_FALSE(to_amount(storage::sql::Value{std::string("1")}).has_value());
}

TEST(AgentTools, RegistryRejectsBadToolsAndRendersCanonicalSchemas) {
    ToolRegistry r;
    ToolDefinition t;
    t.name = "x.y";
    t.parameters = std::get<ArgSchema>(parse_arg_schema(R"({"type":"object","additionalProperties":false})"));
    EXPECT_FALSE(r.add(t));  // no run function
    t.run = [](ToolInvocation&, const ToolAssessment&) { return ToolOutcome{}; };
    EXPECT_TRUE(r.add(t));
    EXPECT_FALSE(r.add(t));  // duplicate
    t.name = "1bad";
    EXPECT_FALSE(r.add(t));
    EXPECT_EQ(r.tools_json(), R"([{"description":"","name":"x.y","parameters":{"additionalProperties":false,"properties":{},"type":"object"}}])");
}

}  // namespace
