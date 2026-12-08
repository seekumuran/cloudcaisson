#pragma once

// bb-agent tool contracts: what a tool accepts, what it touches, and how it runs.
//
// Arguments are validated against a strict JSON-Schema subset before any policy question is
// asked, so malformed or over-broad calls never reach a tool:
//
//   {"type": "object", "properties": {...}, "required": [...], "additionalProperties": false}
//   {"type": "string",  "maxLength": n, "minLength": n, "enum": [...], "format": "decimal" | "currency"}
//   {"type": "integer", "minimum": n, "maximum": n}
//   {"type": "boolean"}
//   {"type": "array",   "items": {...}, "minItems": n, "maxItems": n}
//   every schema may carry "description"
//
// Zero-trust defaults: every object must say "additionalProperties": false (an unknown key is
// an error, not ignored); every string must have a maxLength (or an enum); every array a
// maxItems; integers are 64-bit; there are no floats (money is a "decimal" string, parsed
// exactly). Unknown schema keywords are errors.

#include "blackbox/contracts/document.hpp"
#include "blackbox/policy/attributes.hpp"
#include "blackbox/policy/credentials.hpp"
#include "blackbox/policy/sql_guard.hpp"
#include "blackbox/storage/sql/database.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace blackbox::agent {

enum class ArgType : std::uint8_t { string, integer, boolean, array, object };
enum class StringFormat : std::uint8_t { none, decimal, currency };

struct ArgProperty;

struct ArgSchema {
    ArgType type{ArgType::object};
    std::string description;
    // string
    std::uint64_t min_length{0};
    std::uint64_t max_length{0};
    std::vector<std::string> enum_values;
    StringFormat format{StringFormat::none};
    // integer
    std::optional<std::int64_t> minimum;
    std::optional<std::int64_t> maximum;
    // array
    std::shared_ptr<const ArgSchema> items;
    std::uint64_t min_items{0};
    std::uint64_t max_items{0};
    // object (properties keep declaration order). A named struct rather than
    // std::pair<std::string, ArgSchema>: libstdc++'s pair checks its members' default
    // constructibility when instantiated, which recurses into this incomplete type.
    std::vector<ArgProperty> properties;
    std::vector<std::string> required;
};

struct ArgProperty {
    std::string name;
    ArgSchema schema;
};

/// Parses a schema document; the error names the offending path.
[[nodiscard]] std::variant<ArgSchema, std::string> parse_arg_schema(std::string_view json);
/// nullopt when `value` conforms; otherwise "$.lines[2].quantity: must be <= 100000".
[[nodiscard]] std::optional<std::string> validate_arguments(const ArgSchema& schema, const contracts::Node& value);
/// The schema as canonical JSON (what the model is shown).
[[nodiscard]] std::string schema_json(const ArgSchema& schema);

/// Exact decimal arithmetic on policy::Amount (no floating point anywhere near money).
[[nodiscard]] std::optional<policy::Amount> decimal_multiply(const policy::Amount& a, std::int64_t factor) noexcept;
[[nodiscard]] std::optional<policy::Amount> decimal_add(const policy::Amount& a, const policy::Amount& b) noexcept;
[[nodiscard]] std::optional<policy::Amount> to_amount(const storage::sql::Value& value) noexcept;

/// What the bridge learned about a call before deciding on it.
struct ToolAssessment {
    std::optional<policy::Amount> amount;           ///< Money the call commits (financial tools).
    std::string currency;
    std::map<std::string, std::string> attributes;  ///< Shown to approvers, recorded in the audit.
    std::string summary;                            ///< One line for approvers.
};

/// Everything a tool may use while it runs: the verified identities and a database session
/// guarded by bb-policy for the human the agent acts for. Tools get nothing else.
struct ToolInvocation {
    const contracts::Node& arguments;
    const std::string& canonical_arguments;
    const policy::Principal& user;
    const policy::Principal& agent;
    storage::sql::Session& session;                    ///< Guarded for `user`.
    policy::PolicyAccessController& controller;
    const std::optional<policy::Principal>& approver;  ///< Verified co-signer (dual control), if any.
    std::int64_t now_ms;
    std::string call_id;      ///< Session-qualified: "<session id>/<call id>".
    std::string approval_id;                           ///< HITL request id, when approved.
};

struct ToolOutcome {
    bool ok{true};
    std::string text;
};

using AssessFn = std::function<std::variant<ToolAssessment, std::string>(ToolInvocation&)>;
using RunFn = std::function<ToolOutcome(ToolInvocation&, const ToolAssessment&)>;

struct ToolDefinition {
    std::string name;
    std::string description;
    ArgSchema parameters;
    policy::Sensitivity sensitivity{policy::Sensitivity::internal};
    bool mutating{false};
    AssessFn assess;  ///< Optional; reads only. An error refuses the call.
    RunFn run;
};

class ToolRegistry {
public:
    /// False for an invalid name, a duplicate, a non-object parameter schema or a missing run.
    bool add(ToolDefinition tool);
    [[nodiscard]] const ToolDefinition* find(std::string_view name) const noexcept;
    [[nodiscard]] std::size_t size() const noexcept { return tools_.size(); }
    /// Canonical JSON array of {"description", "name", "parameters"} in name order.
    [[nodiscard]] std::string tools_json() const;

private:
    std::map<std::string, ToolDefinition, std::less<>> tools_;
};

}  // namespace blackbox::agent
