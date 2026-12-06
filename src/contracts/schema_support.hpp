#pragma once

// Internal building blocks for strict schema validation of Node trees, shared by the
// ServiceContract and Topology validators. Not part of the public API.

#include "blackbox/contracts/diagnostic.hpp"
#include "blackbox/contracts/document.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace blackbox::contracts::detail {

inline constexpr std::uint32_t kMaxMillicores = 1'024'000;  // 1024 cores

template <typename E>
struct EnumName {
    std::string_view name;
    E value;
};

[[nodiscard]] std::string in_quotes(std::string_view text);
[[nodiscard]] std::string child_path(std::string_view base, std::string_view key);
[[nodiscard]] std::string index_path(std::string_view base, std::size_t index);
[[nodiscard]] std::string join_names(std::span<const std::string_view> names);
/// "a string (\"abc\")", "an integer (5)", "a mapping", ...
[[nodiscard]] std::string describe_node(const Node& node);
/// "a string", "an integer", ...
[[nodiscard]] std::string_view expected_name(NodeKind kind) noexcept;

/// Collects diagnostics and offers typed readers that report schema violations.
/// Every reader returns nullopt after reporting an error.
class SchemaContext {
public:
    explicit SchemaContext(std::vector<Diagnostic>& out) : out_(out) {}

    void error(DiagnosticCode code, std::string path, SourceLocation location, std::string message,
               std::string hint = {});
    void warning(DiagnosticCode code, std::string path, SourceLocation location, std::string message,
                 std::string hint = {});
    [[nodiscard]] std::size_t error_count() const noexcept;
    [[nodiscard]] const std::vector<Diagnostic>& diagnostics() const noexcept { return out_; }

    bool expect(const Node& node, NodeKind kind, const std::string& path, std::string_view hint = {});

    std::optional<std::string> read_string(const Node& node, const std::string& path);
    std::optional<bool> read_bool(const Node& node, const std::string& path);
    std::optional<std::uint64_t> read_uint(const Node& node, const std::string& path, std::uint64_t min,
                                           std::uint64_t max);
    /// Integer bytes or a byte-size string ("16GiB"); must be > 0 unless allow_zero.
    std::optional<std::uint64_t> read_byte_size(const Node& node, const std::string& path, bool allow_zero = false);
    /// Duration string ("10s", "1m30s"); bare numbers are rejected with a unit hint.
    std::optional<std::chrono::milliseconds> read_duration(const Node& node, const std::string& path, bool allow_zero);
    /// RFC 1123 label (service names, port names, ...).
    std::optional<std::string> read_dns_label(const Node& node, const std::string& path);
    /// CPU quantity: cores as integer/float (millicore precision) or a string ("500m", "2.5").
    std::optional<std::uint32_t> read_millicores(const Node& node, const std::string& path);

    template <typename E, std::size_t N>
    std::optional<E> read_enum(const Node& node, const std::string& path, const std::array<EnumName<E>, N>& table) {
        auto text = read_string(node, path);
        if (!text) {
            return std::nullopt;
        }
        std::array<std::string_view, N> names{};
        for (std::size_t i = 0; i < N; ++i) {
            if (table[i].name == *text) {
                return table[i].value;
            }
            names[i] = table[i].name;
        }
        report_invalid_choice(node, path, *text, names);
        return std::nullopt;
    }

private:
    void report_invalid_choice(const Node& node, const std::string& path, std::string_view value,
                               std::span<const std::string_view> choices);

    std::vector<Diagnostic>& out_;
};

/// Reads the members of one mapping, remembering which keys were consumed so that
/// finish() can report every unknown key (with a "did you mean" hint).
class MappingReader {
public:
    /// Precondition: node is a mapping.
    MappingReader(SchemaContext& context, const Node& node, std::string path);

    const Node* required(std::string_view key) { return lookup(key, true); }
    const Node* optional(std::string_view key) { return lookup(key, false); }
    void finish();

private:
    const Node* lookup(std::string_view key, bool is_required);

    SchemaContext& context_;
    const Node& node_;
    std::string path_;
    std::vector<bool> used_;
    std::vector<std::string_view> known_;
};

}  // namespace blackbox::contracts::detail
