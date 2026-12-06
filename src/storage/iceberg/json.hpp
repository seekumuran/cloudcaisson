#pragma once

// Internal: a small JSON document model for Iceberg table metadata (RFC 8259).
//
// Objects keep insertion order, so the metadata we write is stable and diffable. Integers that
// fit int64 stay exact, which Iceberg ids (snapshot ids are 63-bit) depend on; other numbers
// are doubles. The parser is strict: no comments or trailing commas, no duplicate keys, no lone
// surrogates, no raw control characters, and nesting deeper than kMaxDepth fails.

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace blackbox::storage::iceberg::detail {

class Json {
public:
    enum class Kind : std::uint8_t { null, boolean, integer, number, string, array, object };
    static constexpr int kMaxDepth = 128;

    Json() = default;
    Json(std::nullptr_t) noexcept {}
    Json(bool value) noexcept : kind_(Kind::boolean), bool_(value) {}
    Json(std::int64_t value) noexcept : kind_(Kind::integer), int_(value) {}
    Json(int value) noexcept : kind_(Kind::integer), int_(value) {}
    Json(double value) noexcept : kind_(Kind::number), double_(value) {}
    Json(std::string value) : kind_(Kind::string), string_(std::move(value)) {}
    Json(const char* value) : kind_(Kind::string), string_(value) {}

    [[nodiscard]] static Json array() {
        Json out;
        out.kind_ = Kind::array;
        return out;
    }
    [[nodiscard]] static Json object() {
        Json out;
        out.kind_ = Kind::object;
        return out;
    }

    [[nodiscard]] Kind kind() const noexcept { return kind_; }
    [[nodiscard]] bool is_null() const noexcept { return kind_ == Kind::null; }
    [[nodiscard]] bool is_bool() const noexcept { return kind_ == Kind::boolean; }
    [[nodiscard]] bool is_int() const noexcept { return kind_ == Kind::integer; }
    [[nodiscard]] bool is_string() const noexcept { return kind_ == Kind::string; }
    [[nodiscard]] bool is_array() const noexcept { return kind_ == Kind::array; }
    [[nodiscard]] bool is_object() const noexcept { return kind_ == Kind::object; }

    [[nodiscard]] bool as_bool() const noexcept { return bool_; }
    [[nodiscard]] std::int64_t as_int() const noexcept { return int_; }
    [[nodiscard]] double as_number() const noexcept { return kind_ == Kind::integer ? static_cast<double>(int_) : double_; }
    [[nodiscard]] const std::string& as_string() const noexcept { return string_; }
    [[nodiscard]] const std::vector<Json>& items() const noexcept { return items_; }
    [[nodiscard]] const std::vector<std::pair<std::string, Json>>& fields() const noexcept { return fields_; }

    /// Object: sets `key` (replacing an existing value in place). Returns *this.
    Json& set(std::string key, Json value);
    /// Array: appends. Returns *this.
    Json& push(Json value);
    /// Object: the value for `key`, or null.
    [[nodiscard]] const Json* find(std::string_view key) const noexcept;

    /// Serializes with two-space indentation (`pretty`) or compactly.
    [[nodiscard]] std::string dump(bool pretty = true) const;

    friend bool operator==(const Json&, const Json&) = default;

private:
    void dump_to(std::string& out, bool pretty, int depth) const;

    Kind kind_{Kind::null};
    bool bool_{false};
    std::int64_t int_{0};
    double double_{0};
    std::string string_;
    std::vector<Json> items_;
    std::vector<std::pair<std::string, Json>> fields_;
};

/// Parses a complete document. On failure returns false and sets `error` to a short message
/// with the byte offset.
bool parse_json(std::string_view text, Json& out, std::string& error);

}  // namespace blackbox::storage::iceberg::detail
