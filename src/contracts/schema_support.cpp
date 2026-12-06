#include "schema_support.hpp"

#include "blackbox/contracts/network_address.hpp"
#include "blackbox/contracts/quantities.hpp"
#include "text.hpp"

#include <algorithm>
#include <cmath>
#include <utility>

namespace blackbox::contracts::detail {

std::string in_quotes(std::string_view text) {
    return "'" + std::string(text) + "'";
}

std::string child_path(std::string_view base, std::string_view key) {
    std::string out(base);
    if (!out.empty()) {
        out += '.';
    }
    out += key;
    return out;
}

std::string index_path(std::string_view base, std::size_t index) {
    return std::string(base) + "[" + std::to_string(index) + "]";
}

std::string join_names(std::span<const std::string_view> names) {
    std::string out;
    for (const std::string_view name : names) {
        if (!out.empty()) {
            out += ", ";
        }
        out += name;
    }
    return out;
}

std::string describe_node(const Node& node) {
    switch (node.kind()) {
        case NodeKind::null:
            return "null";
        case NodeKind::boolean:
            return std::string("a boolean (") + (node.as_bool() ? "true" : "false") + ")";
        case NodeKind::integer:
            return "an integer (" + std::to_string(node.as_integer()) + ")";
        case NodeKind::floating:
            return "a number (" + format_double(node.as_float()) + ")";
        case NodeKind::string: {
            std::string text = node.as_string();
            constexpr std::size_t kLimit = 40;
            if (text.size() > kLimit) {
                std::size_t cut = kLimit - 3;
                while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0u) == 0x80u) {
                    --cut;
                }
                text.resize(cut);
                text += "...";
            }
            return "a string (\"" + text + "\")";
        }
        case NodeKind::sequence:
            return "a sequence";
        case NodeKind::mapping:
            return "a mapping";
    }
    return "a value";
}

std::string_view expected_name(NodeKind kind) noexcept {
    switch (kind) {
        case NodeKind::null:
            return "null";
        case NodeKind::boolean:
            return "a boolean (true or false)";
        case NodeKind::integer:
            return "an integer";
        case NodeKind::floating:
            return "a number";
        case NodeKind::string:
            return "a string";
        case NodeKind::sequence:
            return "a sequence";
        case NodeKind::mapping:
            return "a mapping";
    }
    return "a value";
}

// ------------------------------------------------------------------------ SchemaContext

void SchemaContext::error(DiagnosticCode code, std::string path, SourceLocation location, std::string message,
                          std::string hint) {
    out_.push_back(Diagnostic{Severity::error, code, std::move(path), std::move(message), location, std::move(hint)});
}

void SchemaContext::warning(DiagnosticCode code, std::string path, SourceLocation location, std::string message,
                            std::string hint) {
    out_.push_back(Diagnostic{Severity::warning, code, std::move(path), std::move(message), location, std::move(hint)});
}

std::size_t SchemaContext::error_count() const noexcept {
    return static_cast<std::size_t>(
        std::count_if(out_.begin(), out_.end(), [](const Diagnostic& d) { return d.severity == Severity::error; }));
}

bool SchemaContext::expect(const Node& node, NodeKind kind, const std::string& path, std::string_view hint) {
    if (node.is(kind)) {
        return true;
    }
    error(DiagnosticCode::type_mismatch, path, node.location(),
          "expected " + std::string(expected_name(kind)) + ", found " + describe_node(node), std::string(hint));
    return false;
}

std::optional<std::string> SchemaContext::read_string(const Node& node, const std::string& path) {
    if (!expect(node, NodeKind::string, path)) {
        return std::nullopt;
    }
    return node.as_string();
}

std::optional<bool> SchemaContext::read_bool(const Node& node, const std::string& path) {
    if (!expect(node, NodeKind::boolean, path)) {
        return std::nullopt;
    }
    return node.as_bool();
}

std::optional<std::uint64_t> SchemaContext::read_uint(const Node& node, const std::string& path, std::uint64_t min,
                                                      std::uint64_t max) {
    if (!expect(node, NodeKind::integer, path)) {
        return std::nullopt;
    }
    const std::int64_t value = node.as_integer();
    if (value < 0 || static_cast<std::uint64_t>(value) < min || static_cast<std::uint64_t>(value) > max) {
        error(DiagnosticCode::out_of_range, path, node.location(),
              "value " + std::to_string(value) + " is out of range; expected " + std::to_string(min) + " to " +
                  std::to_string(max));
        return std::nullopt;
    }
    return static_cast<std::uint64_t>(value);
}

std::optional<std::uint64_t> SchemaContext::read_byte_size(const Node& node, const std::string& path,
                                                           bool allow_zero) {
    std::optional<std::uint64_t> bytes;
    if (node.is(NodeKind::integer)) {
        if (node.as_integer() < 0) {
            error(DiagnosticCode::out_of_range, path, node.location(), "byte size cannot be negative");
            return std::nullopt;
        }
        bytes = static_cast<std::uint64_t>(node.as_integer());
    } else if (node.is(NodeKind::string)) {
        auto parsed = parse_byte_size(node.as_string());
        if (!parsed) {
            error(DiagnosticCode::invalid_value, path, node.location(), std::move(parsed.error));
            return std::nullopt;
        }
        bytes = parsed.value;
    } else {
        error(DiagnosticCode::type_mismatch, path, node.location(),
              "expected a byte size (an integer number of bytes or a string such as '16GiB'), found " +
                  describe_node(node));
        return std::nullopt;
    }
    if (*bytes == 0 && !allow_zero) {
        error(DiagnosticCode::out_of_range, path, node.location(), "size must be greater than zero");
        return std::nullopt;
    }
    return bytes;
}

std::optional<std::chrono::milliseconds> SchemaContext::read_duration(const Node& node, const std::string& path,
                                                                      bool allow_zero) {
    if (!node.is(NodeKind::string)) {
        std::string hint;
        if (node.is(NodeKind::integer)) {
            hint = "add a unit, e.g. '" + std::to_string(node.as_integer()) + "s'";
        }
        error(DiagnosticCode::type_mismatch, path, node.location(),
              "expected a duration string such as '10s' or '1m30s', found " + describe_node(node), std::move(hint));
        return std::nullopt;
    }
    auto parsed = parse_duration(node.as_string());
    if (!parsed) {
        error(DiagnosticCode::invalid_value, path, node.location(), std::move(parsed.error));
        return std::nullopt;
    }
    if (!allow_zero && parsed.value->count() == 0) {
        error(DiagnosticCode::out_of_range, path, node.location(), "duration must be greater than zero");
        return std::nullopt;
    }
    return parsed.value;
}

std::optional<std::string> SchemaContext::read_dns_label(const Node& node, const std::string& path) {
    auto text = read_string(node, path);
    if (!text) {
        return std::nullopt;
    }
    if (auto problem = check_dns_label(*text)) {
        error(DiagnosticCode::invalid_value, path, node.location(), "name " + in_quotes(*text) + " " + *problem,
              "names follow RFC 1123 labels, e.g. 'inference-gateway'");
        return std::nullopt;
    }
    return text;
}

std::optional<std::uint32_t> SchemaContext::read_millicores(const Node& node, const std::string& path) {
    const std::string range = "CPU cores must be between 0.001 and " + std::to_string(kMaxMillicores / 1000);
    switch (node.kind()) {
        case NodeKind::integer: {
            const std::int64_t value = node.as_integer();
            if (value > 0 && value <= kMaxMillicores / 1000) {
                return static_cast<std::uint32_t>(value) * 1000u;
            }
            error(DiagnosticCode::out_of_range, path, node.location(), range + ", got " + std::to_string(value));
            return std::nullopt;
        }
        case NodeKind::floating: {
            const double value = node.as_float();
            const double scaled = value * 1000.0;
            const double rounded = std::round(scaled);
            if (!std::isfinite(value) || rounded < 1.0 || rounded > static_cast<double>(kMaxMillicores)) {
                error(DiagnosticCode::out_of_range, path, node.location(), range + ", got " + format_double(value));
                return std::nullopt;
            }
            if (std::fabs(scaled - rounded) > 1e-6) {
                error(DiagnosticCode::invalid_value, path, node.location(),
                      "CPU cores " + format_double(value) +
                          " is more precise than one millicore (at most 3 decimal places)");
                return std::nullopt;
            }
            return static_cast<std::uint32_t>(rounded);
        }
        case NodeKind::string: {
            auto parsed = parse_millicores(node.as_string());
            if (!parsed) {
                error(DiagnosticCode::invalid_value, path, node.location(), std::move(parsed.error));
                return std::nullopt;
            }
            if (*parsed.value == 0 || *parsed.value > kMaxMillicores) {
                error(DiagnosticCode::out_of_range, path, node.location(),
                      "CPU quantity must be between 1m and " + std::to_string(kMaxMillicores) + "m, got " +
                          in_quotes(node.as_string()));
                return std::nullopt;
            }
            return parsed.value;
        }
        case NodeKind::null:
        case NodeKind::boolean:
        case NodeKind::sequence:
        case NodeKind::mapping:
            break;
    }
    error(DiagnosticCode::type_mismatch, path, node.location(),
          "expected a number of cores (e.g. 4 or 0.5) or a millicore string (e.g. '500m'), found " +
              describe_node(node));
    return std::nullopt;
}

void SchemaContext::report_invalid_choice(const Node& node, const std::string& path, std::string_view value,
                                          std::span<const std::string_view> choices) {
    std::string hint;
    if (const auto suggestion = closest_match(value, choices)) {
        hint = "did you mean " + in_quotes(*suggestion) + "?";
    }
    error(DiagnosticCode::invalid_value, path, node.location(),
          "invalid value " + in_quotes(value) + "; expected one of: " + join_names(choices), std::move(hint));
}

// ------------------------------------------------------------------------ MappingReader

MappingReader::MappingReader(SchemaContext& context, const Node& node, std::string path)
    : context_(context), node_(node), path_(std::move(path)), used_(node.members().size(), false) {}

const Node* MappingReader::lookup(std::string_view key, bool is_required) {
    known_.push_back(key);
    const auto& members = node_.members();
    for (std::size_t i = 0; i < members.size(); ++i) {
        if (members[i].key == key) {
            used_[i] = true;
            return &members[i].value;
        }
    }
    if (is_required) {
        context_.error(DiagnosticCode::missing_field, path_, node_.location(), "missing required field " + in_quotes(key));
    }
    return nullptr;
}

void MappingReader::finish() {
    const auto& members = node_.members();
    for (std::size_t i = 0; i < members.size(); ++i) {
        if (used_[i]) {
            continue;
        }
        std::string hint;
        if (const auto suggestion = closest_match(members[i].key, known_)) {
            hint = "did you mean " + in_quotes(*suggestion) + "?";
        } else {
            hint = "allowed fields here: " + join_names(known_);
        }
        context_.error(DiagnosticCode::unknown_field, path_, members[i].key_location,
                       "unknown field " + in_quotes(members[i].key), std::move(hint));
    }
}

}  // namespace blackbox::contracts::detail
