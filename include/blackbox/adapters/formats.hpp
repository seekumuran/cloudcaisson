#pragma once

// Wire formats the adapters read and write, implemented directly (no external parsers):
//
// xml   An XML 1.0 subset for data documents (IDoc-XML, Workday SOAP): elements, attributes,
//       character data, CDATA, comments, processing instructions, the five predefined
//       entities and numeric character references. Document type declarations are REFUSED:
//       a DTD is how XML External Entity (XXE) and entity-expansion ("billion laughs") attacks
//       arrive, and no business payload needs one. Nesting is limited to kMaxDepth.
// csv   RFC 4180: quoted fields, doubled quotes, embedded separators and line breaks, CRLF or
//       LF. Strict: a quote inside an unquoted field is an error, not data.
// json  A writer for canonical, compact JSON (parsing reuses bb-contracts' strict RFC 8259
//       parser). Numbers are emitted from exact decimal text, never from doubles.

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace blackbox::adapters {

namespace xml {

inline constexpr std::size_t kMaxDepth = 256;

struct Attribute {
    std::string name;
    std::string value;

    bool operator==(const Attribute&) const = default;
};

struct Element {
    std::string name;  ///< Qualified name as written ("wd:Worker").
    std::vector<Attribute> attributes;
    std::vector<Element> children;
    std::string text;  ///< The element's own character data (all text nodes, concatenated).

    [[nodiscard]] std::string_view local_name() const noexcept;
    /// The first child with this local name (namespace prefixes are ignored).
    [[nodiscard]] const Element* child(std::string_view local) const noexcept;
    [[nodiscard]] std::vector<const Element*> children_named(std::string_view local) const;
    /// Descends through first children with these local names.
    [[nodiscard]] const Element* find(std::initializer_list<std::string_view> path) const noexcept;
    /// The attribute with this local name.
    [[nodiscard]] const std::string* attribute(std::string_view local) const noexcept;
    /// `text` without leading/trailing XML whitespace.
    [[nodiscard]] std::string_view trimmed_text() const noexcept;

    /// Builders.
    Element& add(std::string name, std::string text = {});
    Element& set(std::string name, std::string value);

    bool operator==(const Element&) const = default;
};

struct ParseResult {
    std::optional<Element> root;
    std::string error;       ///< Empty on success.
    std::size_t offset{0};   ///< Byte offset of the error.
};

[[nodiscard]] ParseResult parse(std::string_view text);
/// Compact XML; `declaration` prepends <?xml version="1.0" encoding="UTF-8"?>.
[[nodiscard]] std::string write(const Element& root, bool declaration = true);

}  // namespace xml

namespace csv {

using Row = std::vector<std::string>;

struct ParseResult {
    std::vector<Row> rows;  ///< Blank lines are skipped.
    std::string error;      ///< Empty on success.
    std::size_t line{0};    ///< 1-based line of the error.
};

[[nodiscard]] ParseResult parse(std::string_view text);
/// Quotes a field only when it must (separator, quote, CR/LF, or edge spaces). LF line ends.
[[nodiscard]] std::string write(const std::vector<Row>& rows);

}  // namespace csv

namespace json {

/// A JSON value under construction. Object members keep insertion order.
class Value {
public:
    enum class Kind : std::uint8_t { null, boolean, number, string, array, object };

    Value() = default;
    [[nodiscard]] static Value null() { return Value(); }
    [[nodiscard]] static Value boolean(bool b);
    [[nodiscard]] static Value integer(std::int64_t n);
    /// `text` must already be a valid JSON number (e.g. Decimal::to_string()).
    [[nodiscard]] static Value number_text(std::string text);
    [[nodiscard]] static Value string(std::string_view s);
    [[nodiscard]] static Value array();
    [[nodiscard]] static Value object();

    /// Object: sets (or replaces) a member and returns *this.
    Value& set(std::string key, Value value);
    /// Array: appends and returns *this.
    Value& push(Value value);

    [[nodiscard]] Kind kind() const noexcept { return kind_; }
    [[nodiscard]] std::string dump() const;

private:
    void dump_to(std::string& out) const;

    Kind kind_{Kind::null};
    bool boolean_{false};
    std::string scalar_;  ///< Number text or string contents.
    std::vector<Value> items_;
    std::vector<std::pair<std::string, Value>> members_;
};

/// `s` as a JSON string literal (with quotes).
[[nodiscard]] std::string quote(std::string_view s);

}  // namespace json

}  // namespace blackbox::adapters
