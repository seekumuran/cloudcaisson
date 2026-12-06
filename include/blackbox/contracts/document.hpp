#pragma once

#include "blackbox/contracts/diagnostic.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace blackbox::contracts {

/// Maximum nesting of collections accepted by the JSON and YAML parsers.
inline constexpr std::size_t kMaxNestingDepth = 128;

enum class NodeKind : std::uint8_t { null, boolean, integer, floating, string, sequence, mapping };

[[nodiscard]] std::string_view to_string(NodeKind kind) noexcept;

struct Member;

/// Format-neutral document tree produced by the JSON and YAML parsers. Every node
/// remembers where it came from so schema errors can point at the source text.
class Node {
public:
    Node() = default;

    [[nodiscard]] static Node make_null(SourceLocation location);
    [[nodiscard]] static Node make_bool(bool value, SourceLocation location);
    [[nodiscard]] static Node make_integer(std::int64_t value, SourceLocation location);
    [[nodiscard]] static Node make_float(double value, SourceLocation location);
    [[nodiscard]] static Node make_string(std::string value, SourceLocation location);
    [[nodiscard]] static Node make_sequence(std::vector<Node> items, SourceLocation location);
    [[nodiscard]] static Node make_mapping(std::vector<Member> members, SourceLocation location);

    [[nodiscard]] NodeKind kind() const noexcept { return kind_; }
    [[nodiscard]] bool is(NodeKind kind) const noexcept { return kind_ == kind; }
    [[nodiscard]] const SourceLocation& location() const noexcept { return location_; }

    /// Typed accessors. Each throws std::logic_error when the node has a different kind.
    [[nodiscard]] bool as_bool() const;
    [[nodiscard]] std::int64_t as_integer() const;
    [[nodiscard]] double as_float() const;
    [[nodiscard]] const std::string& as_string() const;
    [[nodiscard]] const std::vector<Node>& items() const;
    [[nodiscard]] const std::vector<Member>& members() const;

    /// Looks up a mapping member by key. Returns nullptr for non-mappings and absent keys.
    [[nodiscard]] const Node* find(std::string_view key) const noexcept;

private:
    NodeKind kind_{NodeKind::null};
    SourceLocation location_{};
    bool boolean_{false};
    std::int64_t integer_{0};
    double floating_{0.0};
    std::string string_;
    std::vector<Node> items_;
    std::vector<Member> members_;
};

/// One key/value pair of a mapping. Insertion order is preserved; keys are unique.
struct Member {
    std::string key;
    SourceLocation key_location;
    Node value;
};

struct DocumentResult {
    std::optional<Node> root;              ///< Present when parsing succeeded.
    std::vector<Diagnostic> diagnostics;   ///< At most one error: parsing stops at the first syntax error.
};

/// Strict RFC 8259 JSON. Rejects comments, trailing commas, duplicate keys,
/// invalid UTF-8, lone surrogates, and integers outside the signed 64-bit range.
[[nodiscard]] DocumentResult parse_json(std::string_view text);

/// A strict, well-defined subset of YAML 1.2 (core schema):
///   - block mappings and sequences (including compact "- key: value" entries),
///   - flow collections ([a, b], {k: v}), possibly spanning lines,
///   - plain, single-quoted and double-quoted scalars (all YAML escapes),
///   - literal (|) and folded (>) block scalars with chomping/indentation indicators,
///   - comments, an optional leading '---' and trailing '...'.
/// Anchors, aliases, tags, directives, complex ('?') keys, merge keys and
/// multi-document streams are rejected with an `unsupported_feature` diagnostic.
/// Duplicate keys and tab indentation are errors.
[[nodiscard]] DocumentResult parse_yaml(std::string_view text);

}  // namespace blackbox::contracts
