#include "blackbox/adapters/formats.hpp"

#include <algorithm>
#include <array>
#include <cstdio>

namespace blackbox::adapters {

namespace {

bool is_xml_space(char c) noexcept { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }

bool is_name_start(char c) noexcept {
    const auto u = static_cast<unsigned char>(c);
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == ':' || u >= 0x80;
}

bool is_name_char(char c) noexcept {
    return is_name_start(c) || (c >= '0' && c <= '9') || c == '-' || c == '.';
}

void append_utf8(std::string& out, std::uint32_t cp) {
    if (cp < 0x80) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

class XmlParser {
public:
    explicit XmlParser(std::string_view text) : s_(text) {}

    xml::ParseResult run() {
        xml::ParseResult result;
        if (s_.starts_with("\xEF\xBB\xBF")) {
            i_ = 3;
        }
        if (!skip_misc(true)) {
            return fail();
        }
        if (i_ >= s_.size() || s_[i_] != '<') {
            error("expected the root element");
            return fail();
        }
        xml::Element root;
        if (!element(root, 1)) {
            return fail();
        }
        if (!skip_misc(false)) {
            return fail();
        }
        if (i_ != s_.size()) {
            error("content after the root element");
            return fail();
        }
        result.root = std::move(root);
        return result;
    }

private:
    xml::ParseResult fail() const {
        xml::ParseResult r;
        r.error = error_.empty() ? "malformed XML" : error_;
        r.offset = error_at_;
        return r;
    }

    bool error(std::string message) {
        if (error_.empty()) {
            error_ = std::move(message);
            error_at_ = i_;
        }
        return false;
    }

    [[nodiscard]] bool at(std::string_view token) const noexcept { return s_.substr(i_).starts_with(token); }

    void skip_space() {
        while (i_ < s_.size() && is_xml_space(s_[i_])) {
            ++i_;
        }
    }

    bool skip_until(std::string_view terminator, const char* what) {
        const std::size_t end = s_.find(terminator, i_);
        if (end == std::string_view::npos) {
            return error(std::string("unterminated ") + what);
        }
        i_ = end + terminator.size();
        return true;
    }

    /// Whitespace, comments and processing instructions around the root element.
    bool skip_misc(bool prolog) {
        for (;;) {
            skip_space();
            if (at("<!--")) {
                i_ += 4;
                if (!skip_until("-->", "comment")) {
                    return false;
                }
            } else if (at("<?")) {
                i_ += 2;
                if (!skip_until("?>", "processing instruction")) {
                    return false;
                }
            } else if (at("<!DOCTYPE") || at("<!doctype")) {
                return error(prolog ? "document type declarations are not accepted (XXE / entity expansion)"
                                    : "document type declaration after the root element");
            } else {
                return true;
            }
        }
    }

    bool name(std::string& out) {
        if (i_ >= s_.size() || !is_name_start(s_[i_])) {
            return error("expected a name");
        }
        const std::size_t start = i_;
        while (i_ < s_.size() && is_name_char(s_[i_])) {
            ++i_;
        }
        out.assign(s_.substr(start, i_ - start));
        return true;
    }

    /// Decodes one reference starting at '&'.
    bool reference(std::string& out) {
        const std::size_t semi = s_.find(';', i_);
        if (semi == std::string_view::npos || semi - i_ > 12) {
            return error("malformed entity reference");
        }
        const std::string_view ref = s_.substr(i_ + 1, semi - i_ - 1);
        if (ref == "lt") {
            out.push_back('<');
        } else if (ref == "gt") {
            out.push_back('>');
        } else if (ref == "amp") {
            out.push_back('&');
        } else if (ref == "quot") {
            out.push_back('"');
        } else if (ref == "apos") {
            out.push_back('\'');
        } else if (ref.size() >= 2 && ref[0] == '#') {
            const bool hex = ref[1] == 'x';
            const std::string_view digits = ref.substr(hex ? 2 : 1);
            if (digits.empty()) {
                return error("malformed character reference");
            }
            std::uint32_t cp = 0;
            for (const char c : digits) {
                std::uint32_t d = 0;
                if (c >= '0' && c <= '9') {
                    d = static_cast<std::uint32_t>(c - '0');
                } else if (hex && c >= 'a' && c <= 'f') {
                    d = static_cast<std::uint32_t>(c - 'a' + 10);
                } else if (hex && c >= 'A' && c <= 'F') {
                    d = static_cast<std::uint32_t>(c - 'A' + 10);
                } else {
                    return error("malformed character reference");
                }
                cp = cp * (hex ? 16u : 10u) + d;
                if (cp > 0x10FFFF) {
                    return error("character reference out of range");
                }
            }
            const bool allowed = cp == 0x9 || cp == 0xA || cp == 0xD || (cp >= 0x20 && cp <= 0xD7FF) ||
                                 (cp >= 0xE000 && cp <= 0xFFFD) || (cp >= 0x10000 && cp <= 0x10FFFF);
            if (!allowed) {
                return error("character reference to a character XML does not allow");
            }
            append_utf8(out, cp);
        } else {
            return error("undeclared entity '&" + std::string(ref) + ";'");
        }
        i_ = semi + 1;
        return true;
    }

    bool attribute_value(std::string& out) {
        if (i_ >= s_.size() || (s_[i_] != '"' && s_[i_] != '\'')) {
            return error("expected a quoted attribute value");
        }
        const char quote = s_[i_++];
        while (i_ < s_.size() && s_[i_] != quote) {
            const char c = s_[i_];
            if (c == '<') {
                return error("'<' in an attribute value");
            }
            if (c == '&') {
                if (!reference(out)) {
                    return false;
                }
                continue;
            }
            out.push_back(c);
            ++i_;
        }
        if (i_ >= s_.size()) {
            return error("unterminated attribute value");
        }
        ++i_;
        return true;
    }

    bool element(xml::Element& e, std::size_t depth) {
        if (depth > xml::kMaxDepth) {
            return error("elements nested too deeply");
        }
        ++i_;  // '<'
        if (!name(e.name)) {
            return false;
        }
        for (;;) {
            const std::size_t before = i_;
            skip_space();
            if (at("/>")) {
                i_ += 2;
                return true;
            }
            if (at(">")) {
                ++i_;
                break;
            }
            if (i_ == before) {
                return error("expected whitespace, '>' or '/>'");
            }
            xml::Attribute a;
            if (!name(a.name)) {
                return false;
            }
            skip_space();
            if (i_ >= s_.size() || s_[i_] != '=') {
                return error("expected '=' after an attribute name");
            }
            ++i_;
            skip_space();
            if (!attribute_value(a.value)) {
                return false;
            }
            for (const xml::Attribute& existing : e.attributes) {
                if (existing.name == a.name) {
                    return error("duplicate attribute '" + a.name + "'");
                }
            }
            e.attributes.push_back(std::move(a));
        }
        // Content.
        for (;;) {
            if (i_ >= s_.size()) {
                return error("unterminated element <" + e.name + ">");
            }
            const char c = s_[i_];
            if (c == '&') {
                if (!reference(e.text)) {
                    return false;
                }
            } else if (c != '<') {
                if (c == '>' && i_ >= 2 && s_[i_ - 1] == ']' && s_[i_ - 2] == ']') {
                    return error("']]>' in character data");
                }
                e.text.push_back(c);
                ++i_;
            } else if (at("</")) {
                i_ += 2;
                std::string closing;
                if (!name(closing)) {
                    return false;
                }
                if (closing != e.name) {
                    return error("</" + closing + "> closes <" + e.name + ">");
                }
                skip_space();
                if (i_ >= s_.size() || s_[i_] != '>') {
                    return error("expected '>'");
                }
                ++i_;
                return true;
            } else if (at("<!--")) {
                i_ += 4;
                if (!skip_until("-->", "comment")) {
                    return false;
                }
            } else if (at("<![CDATA[")) {
                i_ += 9;
                const std::size_t end = s_.find("]]>", i_);
                if (end == std::string_view::npos) {
                    return error("unterminated CDATA section");
                }
                e.text.append(s_.substr(i_, end - i_));
                i_ = end + 3;
            } else if (at("<?")) {
                i_ += 2;
                if (!skip_until("?>", "processing instruction")) {
                    return false;
                }
            } else if (at("<!")) {
                return error("declarations are not accepted inside elements");
            } else {
                xml::Element child;
                if (!element(child, depth + 1)) {
                    return false;
                }
                e.children.push_back(std::move(child));
            }
        }
    }

    std::string_view s_;
    std::size_t i_{0};
    std::string error_;
    std::size_t error_at_{0};
};

void escape_xml(std::string& out, std::string_view text, bool attribute) {
    for (const char c : text) {
        switch (c) {
            case '&': out += "&amp;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            case '"':
                if (attribute) {
                    out += "&quot;";
                } else {
                    out.push_back(c);
                }
                break;
            case '\r': out += "&#13;"; break;
            case '\n':
                if (attribute) {
                    out += "&#10;";
                } else {
                    out.push_back(c);
                }
                break;
            case '\t':
                if (attribute) {
                    out += "&#9;";
                } else {
                    out.push_back(c);
                }
                break;
            default: out.push_back(c);
        }
    }
}

void write_element(std::string& out, const xml::Element& e) {
    out.push_back('<');
    out += e.name;
    for (const xml::Attribute& a : e.attributes) {
        out.push_back(' ');
        out += a.name;
        out += "=\"";
        escape_xml(out, a.value, true);
        out.push_back('"');
    }
    if (e.children.empty() && e.text.empty()) {
        out += "/>";
        return;
    }
    out.push_back('>');
    escape_xml(out, e.text, false);
    for (const xml::Element& child : e.children) {
        write_element(out, child);
    }
    out += "</";
    out += e.name;
    out.push_back('>');
}

std::string_view local_of(std::string_view name) noexcept {
    const std::size_t colon = name.find(':');
    return colon == std::string_view::npos ? name : name.substr(colon + 1);
}

}  // namespace

// --- XML ----------------------------------------------------------------------------------

namespace xml {

std::string_view Element::local_name() const noexcept { return local_of(name); }

const Element* Element::child(std::string_view local) const noexcept {
    for (const Element& c : children) {
        if (c.local_name() == local) {
            return &c;
        }
    }
    return nullptr;
}

std::vector<const Element*> Element::children_named(std::string_view local) const {
    std::vector<const Element*> out;
    for (const Element& c : children) {
        if (c.local_name() == local) {
            out.push_back(&c);
        }
    }
    return out;
}

const Element* Element::find(std::initializer_list<std::string_view> path) const noexcept {
    const Element* e = this;
    for (const std::string_view step : path) {
        e = e->child(step);
        if (e == nullptr) {
            return nullptr;
        }
    }
    return e;
}

const std::string* Element::attribute(std::string_view local) const noexcept {
    for (const Attribute& a : attributes) {
        if (local_of(a.name) == local) {
            return &a.value;
        }
    }
    return nullptr;
}

std::string_view Element::trimmed_text() const noexcept {
    std::string_view t = text;
    while (!t.empty() && is_xml_space(t.front())) {
        t.remove_prefix(1);
    }
    while (!t.empty() && is_xml_space(t.back())) {
        t.remove_suffix(1);
    }
    return t;
}

Element& Element::add(std::string child_name, std::string child_text) {
    Element child;
    child.name = std::move(child_name);
    child.text = std::move(child_text);
    children.push_back(std::move(child));
    return children.back();
}

Element& Element::set(std::string attribute_name, std::string value) {
    for (Attribute& a : attributes) {
        if (a.name == attribute_name) {
            a.value = std::move(value);
            return *this;
        }
    }
    attributes.push_back(Attribute{std::move(attribute_name), std::move(value)});
    return *this;
}

ParseResult parse(std::string_view text) { return XmlParser(text).run(); }

std::string write(const Element& root, bool declaration) {
    std::string out = declaration ? "<?xml version=\"1.0\" encoding=\"UTF-8\"?>" : "";
    write_element(out, root);
    return out;
}

}  // namespace xml

// --- CSV ----------------------------------------------------------------------------------

namespace csv {

ParseResult parse(std::string_view text) {
    ParseResult result;
    std::size_t i = 0;
    std::size_t line = 1;
    if (text.starts_with("\xEF\xBB\xBF")) {
        i = 3;
    }
    Row row;
    std::string field;
    bool any_in_row = false;   // the row has a separator or a quoted field (so it is not blank)
    bool field_start = true;   // nothing of the current field consumed yet
    const auto end_row = [&] {
        row.push_back(std::move(field));
        field.clear();
        const bool blank = row.size() == 1 && row[0].empty() && !any_in_row;
        if (!blank) {
            result.rows.push_back(std::move(row));
        }
        row.clear();
        any_in_row = false;
        field_start = true;
    };
    while (i < text.size()) {
        const char c = text[i];
        if (c == '"' && field_start) {
            // Quoted field.
            ++i;
            any_in_row = true;
            field_start = false;
            for (;;) {
                if (i >= text.size()) {
                    result.error = "unterminated quoted field";
                    result.line = line;
                    result.rows.clear();
                    return result;
                }
                if (text[i] == '"') {
                    if (i + 1 < text.size() && text[i + 1] == '"') {
                        field.push_back('"');
                        i += 2;
                        continue;
                    }
                    ++i;
                    break;
                }
                if (text[i] == '\n') {
                    ++line;
                }
                field.push_back(text[i++]);
            }
            if (i < text.size() && text[i] != ',' && text[i] != '\n' && text[i] != '\r') {
                result.error = "characters after a closing quote";
                result.line = line;
                result.rows.clear();
                return result;
            }
            continue;
        }
        if (c == ',') {
            row.push_back(std::move(field));
            field.clear();
            any_in_row = true;
            field_start = true;
            ++i;
        } else if (c == '\r' || c == '\n') {
            end_row();
            i += (c == '\r' && i + 1 < text.size() && text[i + 1] == '\n') ? std::size_t{2} : std::size_t{1};
            ++line;
        } else if (c == '"') {
            result.error = "a quote inside an unquoted field";
            result.line = line;
            result.rows.clear();
            return result;
        } else {
            field.push_back(c);
            field_start = false;
            ++i;
        }
    }
    if (!field.empty() || any_in_row) {
        end_row();
    }
    return result;
}

std::string write(const std::vector<Row>& rows) {
    std::string out;
    for (const Row& row : rows) {
        for (std::size_t f = 0; f < row.size(); ++f) {
            if (f > 0) {
                out.push_back(',');
            }
            const std::string& v = row[f];
            const bool needs_quotes = v.find_first_of(",\"\r\n") != std::string::npos ||
                                      (!v.empty() && (v.front() == ' ' || v.back() == ' ')) ||
                                      (row.size() == 1 && v.empty());
            if (!needs_quotes) {
                out += v;
                continue;
            }
            out.push_back('"');
            for (const char c : v) {
                if (c == '"') {
                    out.push_back('"');
                }
                out.push_back(c);
            }
            out.push_back('"');
        }
        out.push_back('\n');
    }
    return out;
}

}  // namespace csv

// --- JSON ---------------------------------------------------------------------------------

namespace json {

Value Value::boolean(bool b) {
    Value v;
    v.kind_ = Kind::boolean;
    v.boolean_ = b;
    return v;
}

Value Value::integer(std::int64_t n) { return number_text(std::to_string(n)); }

Value Value::number_text(std::string text) {
    Value v;
    v.kind_ = Kind::number;
    v.scalar_ = std::move(text);
    return v;
}

Value Value::string(std::string_view s) {
    Value v;
    v.kind_ = Kind::string;
    v.scalar_ = std::string(s);
    return v;
}

Value Value::array() {
    Value v;
    v.kind_ = Kind::array;
    return v;
}

Value Value::object() {
    Value v;
    v.kind_ = Kind::object;
    return v;
}

Value& Value::set(std::string key, Value value) {
    for (auto& [k, existing] : members_) {
        if (k == key) {
            existing = std::move(value);
            return *this;
        }
    }
    members_.emplace_back(std::move(key), std::move(value));
    return *this;
}

Value& Value::push(Value value) {
    items_.push_back(std::move(value));
    return *this;
}

std::string quote(std::string_view s) {
    std::string out = "\"";
    for (const char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) {
                    std::array<char, 8> buffer{};
                    std::snprintf(buffer.data(), buffer.size(), "\\u%04x", static_cast<unsigned>(c));
                    out += buffer.data();
                } else {
                    out.push_back(c);
                }
        }
    }
    out.push_back('"');
    return out;
}

void Value::dump_to(std::string& out) const {
    switch (kind_) {
        case Kind::null: out += "null"; return;
        case Kind::boolean: out += boolean_ ? "true" : "false"; return;
        case Kind::number: out += scalar_; return;
        case Kind::string: out += quote(scalar_); return;
        case Kind::array:
            out.push_back('[');
            for (std::size_t i = 0; i < items_.size(); ++i) {
                if (i > 0) {
                    out.push_back(',');
                }
                items_[i].dump_to(out);
            }
            out.push_back(']');
            return;
        case Kind::object:
            out.push_back('{');
            for (std::size_t i = 0; i < members_.size(); ++i) {
                if (i > 0) {
                    out.push_back(',');
                }
                out += quote(members_[i].first);
                out.push_back(':');
                members_[i].second.dump_to(out);
            }
            out.push_back('}');
            return;
    }
}

std::string Value::dump() const {
    std::string out;
    dump_to(out);
    return out;
}

}  // namespace json

}  // namespace blackbox::adapters
