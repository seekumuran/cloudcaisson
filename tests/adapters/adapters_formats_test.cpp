// bb-adapters formats: the XML subset (and its refusal of DTDs), RFC 4180 CSV, the JSON
// writer, plus random-corruption fuzzing of both parsers.

#include "blackbox/adapters/formats.hpp"
#include "blackbox/contracts/document.hpp"

#include <gtest/gtest.h>

#include <random>
#include <string>

namespace blackbox::adapters {
namespace {

TEST(XmlTest, ParsesElementsAttributesTextEntitiesAndCdata) {
    const xml::ParseResult r = xml::parse(
        "\xEF\xBB\xBF<?xml version=\"1.0\"?>\n<!-- prolog -->\n"
        "<wd:Root xmlns:wd=\"urn:x\" wd:a='1 &amp; 2'>"
        "  <wd:Item n=\"&#x41;&#66;\">caf&#xE9; &lt;b&gt;<![CDATA[<raw & text>]]></wd:Item>"
        "  <Empty/><?pi data?><!-- c -->"
        "  <wd:Item n=\"2\">second</wd:Item>"
        "</wd:Root>\n<!-- trailing -->\n");
    ASSERT_TRUE(r.root) << r.error;
    const xml::Element& root = *r.root;
    EXPECT_EQ(root.name, "wd:Root");
    EXPECT_EQ(root.local_name(), "Root");
    ASSERT_NE(root.attribute("a"), nullptr);
    EXPECT_EQ(*root.attribute("a"), "1 & 2");
    const auto items = root.children_named("Item");
    ASSERT_EQ(items.size(), 2u);
    EXPECT_EQ(*items[0]->attribute("n"), "AB");
    EXPECT_EQ(items[0]->text, "caf\xC3\xA9 <b><raw & text>");
    EXPECT_EQ(items[1]->trimmed_text(), "second");
    EXPECT_NE(root.child("Empty"), nullptr);
    EXPECT_EQ(root.find({"Item"}), items[0]);
    EXPECT_EQ(root.find({"Item", "Missing"}), nullptr);
}

TEST(XmlTest, RefusesDtdsAndOtherAttackVectors) {
    const char* xxe =
        "<?xml version=\"1.0\"?><!DOCTYPE r [<!ENTITY x SYSTEM \"file:///etc/passwd\">]><r>&x;</r>";
    const char* laughs =
        "<!DOCTYPE lolz [<!ENTITY lol \"lol\"><!ENTITY lol2 \"&lol;&lol;&lol;\">]><lolz>&lol2;</lolz>";
    for (const char* attack : {xxe, laughs}) {
        const xml::ParseResult r = xml::parse(attack);
        EXPECT_FALSE(r.root);
        EXPECT_NE(r.error.find("document type"), std::string::npos) << r.error;
    }
    EXPECT_FALSE(xml::parse("<r>&ext;</r>").root);  // undeclared entity, not a lookup
    std::string deep;
    for (std::size_t i = 0; i <= xml::kMaxDepth; ++i) {
        deep += "<a>";
    }
    const xml::ParseResult r = xml::parse(deep);
    EXPECT_FALSE(r.root);
    EXPECT_NE(r.error.find("deeply"), std::string::npos);
}

TEST(XmlTest, RejectsMalformedDocuments) {
    for (const char* bad : {"", "text", "<a>", "<a></b>", "<a b=1/>", "<a b=\"1\" b=\"2\"/>", "<a>x</a><b/>",
                            "<a>&#0;</a>", "<a>&#xD800;</a>", "<a>&#1114112;</a>", "<a><![CDATA[x</a>", "<a b=\"<\"/>",
                            "<1a/>", "<a>]]></a>", "<a><!ELEMENT x></a>"}) {
        EXPECT_FALSE(xml::parse(bad).root) << bad;
    }
}

TEST(XmlTest, WriteEscapesAndRoundTrips) {
    xml::Element root;
    root.name = "wd:Root";
    root.set("xmlns:wd", "urn:x");
    root.set("note", "say \"hi\" & <bye>\n");
    root.add("Text", "a < b & c > d \"q\"");
    root.add("Empty");
    xml::Element& nested = root.add("Nested");
    nested.add("Leaf", "\xE2\x82\xAC 5");
    const std::string written = xml::write(root);
    EXPECT_TRUE(written.starts_with("<?xml version=\"1.0\" encoding=\"UTF-8\"?>"));
    EXPECT_NE(written.find("<Empty/>"), std::string::npos);
    const xml::ParseResult back = xml::parse(written);
    ASSERT_TRUE(back.root) << back.error;
    EXPECT_EQ(*back.root, root);
}

TEST(CsvTest, Rfc4180Fields) {
    const csv::ParseResult r =
        csv::parse("a,b,c\r\n\"quoted, comma\",\"say \"\"hi\"\"\",\"multi\nline\"\n,,\n\nlast,\"\"\n");
    ASSERT_TRUE(r.error.empty()) << r.error;
    ASSERT_EQ(r.rows.size(), 4u);
    EXPECT_EQ(r.rows[0], (csv::Row{"a", "b", "c"}));
    EXPECT_EQ(r.rows[1], (csv::Row{"quoted, comma", "say \"hi\"", "multi\nline"}));
    EXPECT_EQ(r.rows[2], (csv::Row{"", "", ""}));
    EXPECT_EQ(r.rows[3], (csv::Row{"last", ""}));
    EXPECT_EQ(csv::parse("x,y").rows, (std::vector<csv::Row>{{"x", "y"}}));  // no final newline
    EXPECT_TRUE(csv::parse("").rows.empty());
}

TEST(CsvTest, RejectsStrayQuotes) {
    const csv::ParseResult a = csv::parse("ok\nab\"c\n");
    EXPECT_FALSE(a.error.empty());
    EXPECT_EQ(a.line, 2u);
    EXPECT_FALSE(csv::parse("\"open\n").error.empty());
    EXPECT_FALSE(csv::parse("\"a\"b\n").error.empty());
}

TEST(CsvTest, WriteRoundTripsAnyFields) {
    std::mt19937_64 rng(11);
    const std::string alphabet = "ab ,\"\r\n-1.";
    for (int trial = 0; trial < 500; ++trial) {
        std::vector<csv::Row> rows(1 + rng() % 4);
        for (csv::Row& row : rows) {
            row.resize(1 + rng() % 4);
            for (std::string& field : row) {
                const std::size_t n = rng() % 6;
                for (std::size_t i = 0; i < n; ++i) {
                    field.push_back(alphabet[rng() % alphabet.size()]);
                }
            }
        }
        const csv::ParseResult back = csv::parse(csv::write(rows));
        ASSERT_TRUE(back.error.empty()) << back.error;
        EXPECT_EQ(back.rows, rows) << csv::write(rows);
    }
}

TEST(JsonWriterTest, EscapesAndParsesBack) {
    json::Value v = json::Value::object();
    v.set("s", json::Value::string("quote \" backslash \\ tab \t nl \n bell \x07 \xC3\xA9"))
        .set("n", json::Value::number_text("-12.340"))
        .set("i", json::Value::integer(-7))
        .set("b", json::Value::boolean(true))
        .set("z", json::Value::null())
        .set("a", json::Value::array().push(json::Value::integer(1)).push(json::Value::object()));
    v.set("i", json::Value::integer(8));  // replaces, keeps position
    const std::string text = v.dump();
    EXPECT_NE(text.find("\\u0007"), std::string::npos);
    const contracts::DocumentResult doc = contracts::parse_json(text);
    ASSERT_TRUE(doc.root) << text;
    EXPECT_EQ(doc.root->find("s")->as_string(), "quote \" backslash \\ tab \t nl \n bell \x07 \xC3\xA9");
    EXPECT_EQ(doc.root->find("i")->as_integer(), 8);
    EXPECT_DOUBLE_EQ(doc.root->find("n")->as_float(), -12.34);
    EXPECT_EQ(doc.root->members()[2].key, "i");
}

TEST(FormatsFuzzTest, CorruptedInputsNeverCrash) {
    const std::string xml_seed =
        "<?xml version=\"1.0\"?><a x=\"1\"><b>t&amp;x</b><![CDATA[c]]><!--k--><c y='2'/></a>";
    const std::string csv_seed = "a,\"b,\"\"c\"\nd,e\r\n\"f\ng\",h\n";
    std::mt19937_64 rng(5);
    for (int i = 0; i < 5'000; ++i) {
        for (const std::string* seed : {&xml_seed, &csv_seed}) {
            std::string s = *seed;
            const int edits = 1 + static_cast<int>(rng() % 4);
            for (int e = 0; e < edits; ++e) {
                const std::size_t at = rng() % s.size();
                switch (rng() % 3) {
                    case 0: s[at] = static_cast<char>(rng() & 0xFF); break;
                    case 1: s.erase(at, 1); break;
                    default: s.insert(at, 1, "<>&\"';,\n]"[rng() % 9]); break;
                }
                if (s.empty()) {
                    s = "<";
                }
            }
            if (seed == &xml_seed) {
                const xml::ParseResult r = xml::parse(s);
                if (r.root) {
                    EXPECT_TRUE(xml::parse(xml::write(*r.root)).root);  // what we accept, we can write back
                }
            } else {
                const csv::ParseResult r = csv::parse(s);
                if (r.error.empty()) {
                    EXPECT_EQ(csv::parse(csv::write(r.rows)).rows, r.rows);
                }
            }
        }
    }
}

}  // namespace
}  // namespace blackbox::adapters
