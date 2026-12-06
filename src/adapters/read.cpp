#include "read.hpp"

#include <algorithm>
#include <cctype>

namespace blackbox::adapters::detail {

namespace {

std::string describe(NodeKind kind) { return std::string(contracts::to_string(kind)); }

}  // namespace

bool iequals(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        const auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; };
        if (lower(a[i]) != lower(b[i])) {
            return false;
        }
    }
    return true;
}

std::string pointer(std::string_view base, std::string_view key) {
    std::string out(base);
    out.push_back('/');
    for (const char c : key) {
        if (c == '~') {
            out += "~0";
        } else if (c == '/') {
            out += "~1";
        } else {
            out.push_back(c);
        }
    }
    return out;
}

std::string pointer(std::string_view base, std::size_t index) { return std::string(base) + "/" + std::to_string(index); }

std::optional<Date> parse_xsd_date(std::string_view text) noexcept {
    if (text.size() < 10) {
        return std::nullopt;
    }
    const std::optional<Date> date = Date::parse_iso(text.substr(0, 10));
    const std::string_view zone = text.substr(10);
    const bool zone_ok = zone.empty() || zone == "Z" ||
                         (zone.size() == 6 && (zone[0] == '+' || zone[0] == '-') && zone[3] == ':' &&
                          std::isdigit(static_cast<unsigned char>(zone[1])) != 0 &&
                          std::isdigit(static_cast<unsigned char>(zone[2])) != 0 &&
                          std::isdigit(static_cast<unsigned char>(zone[4])) != 0 &&
                          std::isdigit(static_cast<unsigned char>(zone[5])) != 0);
    return date && zone_ok ? date : std::nullopt;
}

std::optional<std::uint32_t> parse_line_number(std::string_view text) noexcept {
    if (text.empty() || text.find_first_not_of("0123456789") != std::string_view::npos) {
        return std::nullopt;
    }
    // Vendors zero-pad (POSEX "000010", OrderItemNumber "0000000001"): only significant
    // digits count toward the limit.
    const std::size_t first = text.find_first_not_of('0');
    if (first == std::string_view::npos) {
        return std::nullopt;  // zero
    }
    const std::string_view significant = text.substr(first);
    if (significant.size() > 9) {
        return std::nullopt;
    }
    std::uint32_t v = 0;
    for (const char c : significant) {
        if (c < '0' || c > '9') {
            return std::nullopt;
        }
        v = v * 10 + static_cast<std::uint32_t>(c - '0');
    }
    return v == 0 ? std::nullopt : std::optional<std::uint32_t>(v);
}

// --- JsonFields ---------------------------------------------------------------------------

void JsonFields::error(std::string code, std::string_view key, std::string message) const {
    add_error(issues_, std::move(code), path(key), std::move(message));
}

void JsonFields::missing(std::string_view key) const {
    error("missing_field", key, "required field '" + std::string(key) + "' is missing");
}

const Node* JsonFields::raw(std::string_view key) const noexcept {
    const Node* n = node_.find(key);
    return n == nullptr || n->is(NodeKind::null) ? nullptr : n;
}

std::optional<std::string> JsonFields::text(std::string_view key, Need need) const {
    const Node* n = raw(key);
    if (n == nullptr) {
        if (need == Need::required) {
            missing(key);
        }
        return std::nullopt;
    }
    if (n->is(NodeKind::string)) {
        if (n->as_string().empty() && need == Need::required) {
            missing(key);
            return std::nullopt;
        }
        return n->as_string();
    }
    if (n->is(NodeKind::integer)) {
        return std::to_string(n->as_integer());
    }
    error("invalid_type", key, "expected a string, found " + describe(n->kind()));
    return std::nullopt;
}

std::string JsonFields::text_or_empty(std::string_view key) const {
    return text(key, Need::optional).value_or(std::string());
}

std::optional<Decimal> JsonFields::decimal(std::string_view key, std::uint8_t max_scale, Need need) const {
    const Node* n = raw(key);
    if (n == nullptr) {
        if (need == Need::required) {
            missing(key);
        }
        return std::nullopt;
    }
    std::optional<Decimal> d;
    if (n->is(NodeKind::string)) {
        d = Decimal::parse(n->as_string());
    } else if (n->is(NodeKind::integer)) {
        d = Decimal::from_integer(n->as_integer());
    } else if (n->is(NodeKind::floating)) {
        d = Decimal::from_double(n->as_float(), max_scale);
    } else {
        error("invalid_type", key, "expected a number, found " + describe(n->kind()));
        return std::nullopt;
    }
    if (!d || d->normalized().scale() > max_scale) {
        error("invalid_amount", key, "not an exact decimal with at most " + std::to_string(max_scale) + " fraction digits");
        return std::nullopt;
    }
    return d;
}

std::optional<Money> JsonFields::money(std::string_view key, CurrencyCode currency, Need need) const {
    const std::optional<Decimal> d = decimal(key, Decimal::kMaxScale, need);
    if (!d) {
        return std::nullopt;
    }
    const std::optional<Money> m = Money::of(*d, currency);
    if (!m) {
        error("invalid_amount", key,
              d->to_string() + " is not exact in " + std::string(currency.code()) + " (" +
                  std::to_string(currency.minor_units()) + " minor units)");
    }
    return m;
}

std::optional<bool> JsonFields::flag(std::string_view key, Need need) const {
    const Node* n = raw(key);
    if (n == nullptr) {
        if (need == Need::required) {
            missing(key);
        }
        return std::nullopt;
    }
    if (!n->is(NodeKind::boolean)) {
        error("invalid_type", key, "expected a boolean, found " + describe(n->kind()));
        return std::nullopt;
    }
    return n->as_bool();
}

std::optional<CurrencyCode> JsonFields::currency(std::string_view key, Need need) const {
    const std::optional<std::string> t = text(key, need);
    if (!t) {
        return std::nullopt;
    }
    const std::optional<CurrencyCode> c = CurrencyCode::parse(*t);
    if (!c) {
        error("invalid_currency", key, "'" + *t + "' is not a supported ISO 4217 currency");
    }
    return c;
}

std::optional<CountryCode> JsonFields::country(std::string_view key, Need need) const {
    const std::optional<std::string> t = text(key, need);
    if (!t) {
        return std::nullopt;
    }
    const std::optional<CountryCode> c = CountryCode::parse(*t);
    if (!c) {
        error("invalid_country", key, "'" + *t + "' is not an ISO 3166-1 alpha-2 country code");
    }
    return c;
}

std::optional<EmailAddress> JsonFields::email(std::string_view key, Need need) const {
    const std::optional<std::string> t = text(key, need);
    if (!t) {
        return std::nullopt;
    }
    std::optional<EmailAddress> e = EmailAddress::parse(*t);
    if (!e) {
        error("invalid_email", key, "'" + *t + "' is not an email address");
    }
    return e;
}

std::optional<Date> JsonFields::date(std::string_view key, Need need) const {
    const std::optional<std::string> t = text(key, need);
    if (!t) {
        return std::nullopt;
    }
    std::optional<Date> d;
    if (t->starts_with("/Date(")) {
        if (const std::optional<Timestamp> ts = Timestamp::parse_odata_v2(*t)) {
            d = ts->utc_date();
        }
    } else if (t->size() == 10) {
        d = Date::parse_iso(*t);
    } else if (Timestamp::parse_iso8601(*t)) {
        d = Date::parse_iso(std::string_view(*t).substr(0, 10));  // the date as the source wrote it
    }
    if (!d) {
        error("invalid_date", key, "'" + *t + "' is not a date");
    }
    return d;
}

std::optional<Timestamp> JsonFields::timestamp(std::string_view key, Need need) const {
    const std::optional<std::string> t = text(key, need);
    if (!t) {
        return std::nullopt;
    }
    const std::optional<Timestamp> ts =
        t->starts_with("/Date(") ? Timestamp::parse_odata_v2(*t) : Timestamp::parse_iso8601(*t);
    if (!ts) {
        error("invalid_timestamp", key, "'" + *t + "' is not a timestamp with a UTC offset");
    }
    return ts;
}

const Node* JsonFields::object(std::string_view key, Need need) const {
    const Node* n = raw(key);
    if (n == nullptr) {
        if (need == Need::required) {
            missing(key);
        }
        return nullptr;
    }
    if (!n->is(NodeKind::mapping)) {
        error("invalid_type", key, "expected an object, found " + describe(n->kind()));
        return nullptr;
    }
    return n;
}

std::optional<std::pair<const Node*, std::string>> JsonFields::collection(std::string_view key, Need need) const {
    const Node* n = raw(key);
    if (n == nullptr) {
        if (need == Need::required) {
            missing(key);
        }
        return std::nullopt;
    }
    if (n->is(NodeKind::sequence)) {
        return std::make_pair(n, path(key));
    }
    if (n->is(NodeKind::mapping)) {
        for (const std::string_view wrapper : {"results", "items", "records"}) {
            const Node* inner = n->find(wrapper);
            if (inner != nullptr && inner->is(NodeKind::sequence)) {
                return std::make_pair(inner, pointer(path(key), wrapper));
            }
        }
    }
    error("invalid_type", key, "expected a collection");
    return std::nullopt;
}

// --- XmlFields ----------------------------------------------------------------------------

void XmlFields::error(std::string code, std::string_view local, std::string message) const {
    add_error(issues_, std::move(code), path(local), std::move(message));
}

std::optional<std::string> XmlFields::text(std::string_view local, Need need) const {
    const xml::Element* child = element_ != nullptr ? element_->child(local) : nullptr;
    if (child == nullptr || child->trimmed_text().empty()) {
        if (need == Need::required) {
            error("missing_field", local, "required element '" + std::string(local) + "' is missing");
        }
        return std::nullopt;
    }
    return std::string(child->trimmed_text());
}

std::string XmlFields::text_or_empty(std::string_view local) const {
    return text(local, Need::optional).value_or(std::string());
}

std::optional<Decimal> XmlFields::decimal(std::string_view local, std::uint8_t max_scale, Need need) const {
    const std::optional<std::string> t = text(local, need);
    if (!t) {
        return std::nullopt;
    }
    // IDoc numeric fields may carry a trailing minus ("12.50-").
    std::string normalized = *t;
    if (normalized.size() > 1 && normalized.back() == '-') {
        normalized.pop_back();
        normalized.insert(0, 1, '-');
    }
    const std::optional<Decimal> d = Decimal::parse(normalized);
    if (!d || d->normalized().scale() > max_scale) {
        error("invalid_amount", local, "'" + *t + "' is not an exact decimal");
        return std::nullopt;
    }
    return d;
}

std::optional<Money> XmlFields::money(std::string_view local, CurrencyCode currency, Need need) const {
    const std::optional<Decimal> d = decimal(local, Decimal::kMaxScale, need);
    if (!d) {
        return std::nullopt;
    }
    const std::optional<Money> m = Money::of(*d, currency);
    if (!m) {
        error("invalid_amount", local, d->to_string() + " is not exact in " + std::string(currency.code()));
    }
    return m;
}

std::optional<CurrencyCode> XmlFields::currency(std::string_view local, Need need) const {
    const std::optional<std::string> t = text(local, need);
    if (!t) {
        return std::nullopt;
    }
    const std::optional<CurrencyCode> c = CurrencyCode::parse(*t);
    if (!c) {
        error("invalid_currency", local, "'" + *t + "' is not a supported ISO 4217 currency");
    }
    return c;
}

std::optional<CountryCode> XmlFields::country(std::string_view local, Need need) const {
    const std::optional<std::string> t = text(local, need);
    if (!t) {
        return std::nullopt;
    }
    const std::optional<CountryCode> c = CountryCode::parse(*t);
    if (!c) {
        error("invalid_country", local, "'" + *t + "' is not an ISO 3166-1 alpha-2 country code");
    }
    return c;
}

std::optional<Date> XmlFields::compact_date(std::string_view local, Need need) const {
    const std::optional<std::string> t = text(local, need);
    if (!t) {
        return std::nullopt;
    }
    const std::optional<Date> d = Date::parse_compact(*t);
    if (!d) {
        error("invalid_date", local, "'" + *t + "' is not a YYYYMMDD date");
    }
    return d;
}

std::optional<Date> XmlFields::xsd_date(std::string_view local, Need need) const {
    const std::optional<std::string> t = text(local, need);
    if (!t) {
        return std::nullopt;
    }
    const std::optional<Date> d = parse_xsd_date(*t);
    if (!d) {
        error("invalid_date", local, "'" + *t + "' is not an xsd:date");
    }
    return d;
}

std::optional<bool> XmlFields::xsd_boolean(std::string_view local, Need need) const {
    const std::optional<std::string> t = text(local, need);
    if (!t) {
        return std::nullopt;
    }
    if (*t == "1" || *t == "true") {
        return true;
    }
    if (*t == "0" || *t == "false") {
        return false;
    }
    error("invalid_value", local, "'" + *t + "' is not an xsd:boolean");
    return std::nullopt;
}

// --- Documents ----------------------------------------------------------------------------

std::vector<std::pair<const Node*, std::string>> records(const Node& root) {
    std::vector<std::pair<const Node*, std::string>> out;
    if (!root.is(NodeKind::mapping)) {
        return out;
    }
    const auto list = [&](const Node& seq, const std::string& path) {
        for (std::size_t i = 0; i < seq.items().size(); ++i) {
            out.emplace_back(&seq.items()[i], pointer(path, i));
        }
    };
    if (const Node* d = root.find("d"); d != nullptr && d->is(NodeKind::mapping)) {
        if (const Node* results = d->find("results"); results != nullptr && results->is(NodeKind::sequence)) {
            list(*results, "/d/results");
        } else {
            out.emplace_back(d, "/d");
        }
        return out;
    }
    for (const std::string_view wrapper : {"value", "items", "records"}) {
        if (const Node* seq = root.find(wrapper); seq != nullptr && seq->is(NodeKind::sequence)) {
            list(*seq, pointer("", wrapper));
            return out;
        }
    }
    out.emplace_back(&root, "");
    return out;
}

void validate_into(const Entity& entity, const std::string& path, Issues& issues) {
    for (Issue issue : validate(entity)) {
        issue.path = path + " (cdm: " + issue.path + ")";
        issues.push_back(std::move(issue));
    }
}

void merge_issues(Issues& into, const Issues& from) { into.insert(into.end(), from.begin(), from.end()); }

std::optional<std::string> reference_key(const IdentityMap& ids, EntityType type, const std::string& id,
                                         SourceSystem system, Issues& issues, std::string path) {
    std::optional<std::string> key = ids.external_key(type, id, system);
    if (!key) {
        add_error(issues, "unmapped_reference", std::move(path),
                  std::string(to_string(type)) + " '" + id + "' has no key in " + std::string(to_string(system)) +
                      "; link it in the identity map first");
    }
    return key;
}

std::optional<Node> parse_json_document(std::string_view text, Issues& issues) {
    contracts::DocumentResult doc = contracts::parse_json(text);
    if (!doc.root) {
        add_error(issues, "malformed_document", "",
                  doc.diagnostics.empty() ? "not valid JSON" : "not valid JSON: " + doc.diagnostics.front().message);
        return std::nullopt;
    }
    return std::move(doc.root);
}

std::optional<xml::Element> parse_xml_document(std::string_view text, Issues& issues) {
    xml::ParseResult doc = xml::parse(text);
    if (!doc.root) {
        add_error(issues, "malformed_document", "@" + std::to_string(doc.offset), "not acceptable XML: " + doc.error);
        return std::nullopt;
    }
    return std::move(doc.root);
}

std::string join_words(std::string_view a, std::string_view b) {
    if (a.empty()) {
        return std::string(b);
    }
    if (b.empty()) {
        return std::string(a);
    }
    return std::string(a) + " " + std::string(b);
}

std::optional<std::pair<std::string, std::string>> split_words(std::string_view text, std::size_t width) {
    if (text.size() <= width) {
        return std::make_pair(std::string(text), std::string());
    }
    for (std::size_t p = std::min(width, text.size() - 2); p > 0; --p) {
        if (text[p] == ' ' && text.size() - p - 1 <= width && text[p - 1] != ' ' && text[p + 1] != ' ') {
            return std::make_pair(std::string(text.substr(0, p)), std::string(text.substr(p + 1)));
        }
    }
    return std::nullopt;
}

}  // namespace blackbox::adapters::detail
