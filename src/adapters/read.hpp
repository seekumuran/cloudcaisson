#pragma once

// Internal: typed, diagnosing readers over vendor documents. Every accessor either returns a
// CDM value or records an Issue at the field's path; none of them guesses.
//
// Issue codes: missing_field, invalid_type, invalid_value, invalid_amount, invalid_currency,
// invalid_country, invalid_date, invalid_timestamp, invalid_email, unknown_unit.

#include "blackbox/adapters/cdm.hpp"
#include "blackbox/adapters/formats.hpp"
#include "blackbox/adapters/identity.hpp"
#include "blackbox/contracts/document.hpp"

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace blackbox::adapters::detail {

using contracts::Node;
using contracts::NodeKind;

enum class Need : std::uint8_t { optional, required };

/// JSON Pointer of `key` under `base` (RFC 6901 escaping).
std::string pointer(std::string_view base, std::string_view key);
std::string pointer(std::string_view base, std::size_t index);

/// A vendor code table: the first entry for a value is what outbound adapters write.
template <typename T>
struct CodeMap {
    std::span<const std::pair<std::string_view, T>> entries;
    bool case_insensitive{false};

    [[nodiscard]] std::optional<T> decode(std::string_view code) const;
    [[nodiscard]] std::optional<std::string_view> encode(T value) const {
        for (const auto& [code, v] : entries) {
            if (v == value) {
                return code;
            }
        }
        return std::nullopt;
    }
};

bool iequals(std::string_view a, std::string_view b) noexcept;

template <typename T>
std::optional<T> CodeMap<T>::decode(std::string_view code) const {
    for (const auto& [c, v] : entries) {
        if (case_insensitive ? iequals(c, code) : c == code) {
            return v;
        }
    }
    return std::nullopt;
}

class JsonFields {
public:
    JsonFields(const Node& object, std::string path, Issues& issues) noexcept
        : node_(object), path_(std::move(path)), issues_(issues) {}

    [[nodiscard]] const std::string& path() const noexcept { return path_; }
    [[nodiscard]] std::string path(std::string_view key) const { return pointer(path_, key); }
    [[nodiscard]] Issues& issues() const noexcept { return issues_; }
    [[nodiscard]] const Node& node() const noexcept { return node_; }

    /// The member, or nullptr if absent or JSON null.
    [[nodiscard]] const Node* raw(std::string_view key) const noexcept;
    /// A string member (an integer is accepted and rendered in decimal).
    std::optional<std::string> text(std::string_view key, Need need) const;
    /// text(), or "" when absent.
    std::string text_or_empty(std::string_view key) const;
    /// A decimal from a string ("150.00"), integer, or float (at most `max_scale` digits).
    std::optional<Decimal> decimal(std::string_view key, std::uint8_t max_scale, Need need) const;
    std::optional<Money> money(std::string_view key, CurrencyCode currency, Need need) const;
    std::optional<bool> flag(std::string_view key, Need need) const;
    std::optional<CurrencyCode> currency(std::string_view key, Need need) const;
    std::optional<CountryCode> country(std::string_view key, Need need) const;
    std::optional<EmailAddress> email(std::string_view key, Need need) const;
    /// "YYYY-MM-DD", OData V2 "/Date(ms)/", or the date part of an ISO date-time.
    std::optional<Date> date(std::string_view key, Need need) const;
    /// ISO 8601 with offset, or OData V2 "/Date(ms)/".
    std::optional<Timestamp> timestamp(std::string_view key, Need need) const;
    /// An object member (nullptr and an issue if present but not an object).
    const Node* object(std::string_view key, Need need) const;
    /// A collection member: a JSON array, or an object wrapping one as "results" (OData V2),
    /// "items" (Oracle) or "records" (Salesforce). Returns the array node and its path.
    std::optional<std::pair<const Node*, std::string>> collection(std::string_view key, Need need) const;

    void error(std::string code, std::string_view key, std::string message) const;

private:
    void missing(std::string_view key) const;

    const Node& node_;
    std::string path_;
    Issues& issues_;
};

class XmlFields {
public:
    XmlFields(const xml::Element* element, std::string path, Issues& issues) noexcept
        : element_(element), path_(std::move(path)), issues_(issues) {}

    [[nodiscard]] const std::string& path() const noexcept { return path_; }
    [[nodiscard]] std::string path(std::string_view local) const { return path_ + "/" + std::string(local); }
    [[nodiscard]] Issues& issues() const noexcept { return issues_; }

    /// The trimmed text of the first child with this local name ("" counts as absent).
    std::optional<std::string> text(std::string_view local, Need need) const;
    std::string text_or_empty(std::string_view local) const;
    std::optional<Decimal> decimal(std::string_view local, std::uint8_t max_scale, Need need) const;
    std::optional<Money> money(std::string_view local, CurrencyCode currency, Need need) const;
    std::optional<CurrencyCode> currency(std::string_view local, Need need) const;
    std::optional<CountryCode> country(std::string_view local, Need need) const;
    /// "YYYYMMDD" (IDoc DATS).
    std::optional<Date> compact_date(std::string_view local, Need need) const;
    /// xsd:date with an optional zone ("2020-01-15", "2020-01-15Z", "2020-01-15-08:00").
    std::optional<Date> xsd_date(std::string_view local, Need need) const;
    /// xsd:boolean ("1"/"0"/"true"/"false").
    std::optional<bool> xsd_boolean(std::string_view local, Need need) const;

    void error(std::string code, std::string_view local, std::string message) const;

private:
    const xml::Element* element_;
    std::string path_;
    Issues& issues_;
};

/// Parses an xsd:date with an optional zone designator.
std::optional<Date> parse_xsd_date(std::string_view text) noexcept;

/// Positive integer line numbers ("10", "000010").
std::optional<std::uint32_t> parse_line_number(std::string_view text) noexcept;

/// The data records of a JSON document: an OData V2 envelope ({"d": {...}} or
/// {"d": {"results": [...]}}), an OData V4 / Oracle / Salesforce collection ({"value": [...]},
/// {"items": [...]}, {"records": [...]}), or a single object. Each comes with its path.
std::vector<std::pair<const Node*, std::string>> records(const Node& root);

/// Re-runs CDM validation and reports its findings under `path`.
void validate_into(const Entity& entity, const std::string& path, Issues& issues);

/// Appends the issues in `from`.
void merge_issues(Issues& into, const Issues& from);

/// The canonical id of a source record (minted on first sight).
template <typename IdT>
std::optional<IdT> canonical_id(IdentityMap& ids, EntityType type, SourceSystem system, std::string_view key,
                                Issues& issues, const std::string& path) {
    std::optional<IdT> id = IdT::make(ids.resolve(type, system, key));
    if (!id) {
        add_error(issues, "invalid_identity", path, "the identity map holds an unusable id for '" + std::string(key) + "'");
    }
    return id;
}

/// The key of a referenced record in `system`; an unmapped_reference error if it has none.
std::optional<std::string> reference_key(const IdentityMap& ids, EntityType type, const std::string& id,
                                         SourceSystem system, Issues& issues, std::string path);

/// Parses a JSON document; a malformed_document error if it is not valid JSON.
std::optional<Node> parse_json_document(std::string_view text, Issues& issues);
/// Parses an XML document; a malformed_document error if it is not acceptable XML.
std::optional<xml::Element> parse_xml_document(std::string_view text, Issues& issues);

/// "a b" from "a" and "b", skipping empty parts.
std::string join_words(std::string_view a, std::string_view b);
/// Splits `text` at a space into two parts of at most `width` bytes each, so that
/// join_words(first, second) == text. nullopt if that is impossible.
std::optional<std::pair<std::string, std::string>> split_words(std::string_view text, std::size_t width);

}  // namespace blackbox::adapters::detail
