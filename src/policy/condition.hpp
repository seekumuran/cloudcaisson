#pragma once

// Internal: the policy condition language ("when" expressions). See policy.hpp for the grammar
// and semantics. Conditions compile once, when the policy is parsed, into a flat node array;
// evaluation walks it without allocating except to materialize attribute values.

#include "blackbox/policy/policy.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace blackbox::policy {

struct ConditionContext {
    const Principal* subject{nullptr};
    const std::vector<std::string>* effective_roles{nullptr};
    std::string_view action;
    const Resource* resource{nullptr};
    const Environment* env{nullptr};
    const Principal* approver{nullptr};
};

struct ConditionError {
    std::size_t offset{0};  ///< Byte offset in the expression text.
    std::string message;
};

/// Evaluation outcome: a truth value, or the reason it could not be evaluated.
struct ConditionResult {
    bool value{false};
    std::string error;  ///< Non-empty: indeterminate.
    bool unknown{false};  ///< Depends on row attributes a partial resource does not have yet.

    [[nodiscard]] bool indeterminate() const noexcept { return !error.empty(); }
};

class Condition {
public:
    [[nodiscard]] static std::variant<Condition, ConditionError> compile(std::string_view text);

    [[nodiscard]] ConditionResult evaluate(const ConditionContext& context) const;
    [[nodiscard]] const std::string& text() const noexcept { return text_; }

    enum class Root : std::uint8_t { subject, resource, approver, action, env };
    enum class Op : std::uint8_t { eq, ne, lt, le, gt, ge, in, and_, or_, not_ };
    enum class Kind : std::uint8_t { literal, path, list, unary, binary, has, starts_with };

    struct Node {
        Kind kind{Kind::literal};
        AttrValue literal;            ///< literal
        Root root{Root::action};      ///< path / has
        std::string field;            ///< path / has: "" for `action`
        Op op{Op::eq};                ///< unary / binary
        std::uint32_t lhs{0};         ///< unary operand, binary / starts_with left
        std::uint32_t rhs{0};
        std::vector<std::uint32_t> items;  ///< list
    };

private:
    Condition() = default;
    friend class ConditionParser;

    std::string text_;
    std::vector<Node> nodes_;
    std::uint32_t root_{0};
};

}  // namespace blackbox::policy
