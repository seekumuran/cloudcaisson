#pragma once

// Internal: generic traversal of bound expressions and logical plans (const or mutable).

#include "blackbox/storage/sql/logical_plan.hpp"
#include "blackbox/storage/sql/physical_plan.hpp"

#include <type_traits>
#include <variant>

namespace blackbox::storage::sql::detail {

/// Calls f on each direct child expression of `e` (not descending into subquery plans).
template <typename E, typename F>
void for_each_child(E& e, F&& f) {
    std::visit(
        [&](auto& node) {
            using N = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<N, BoundUnary> || std::is_same_v<N, BoundCast> ||
                          std::is_same_v<N, BoundIsNull>) {
                f(*node.operand);
            } else if constexpr (std::is_same_v<N, BoundBinary>) {
                f(*node.lhs);
                f(*node.rhs);
            } else if constexpr (std::is_same_v<N, BoundLogical>) {
                for (auto& operand : node.operands) {
                    f(operand);
                }
            } else if constexpr (std::is_same_v<N, BoundBetween>) {
                f(*node.operand);
                f(*node.low);
                f(*node.high);
            } else if constexpr (std::is_same_v<N, BoundInList>) {
                f(*node.operand);
                for (auto& item : node.items) {
                    f(item);
                }
            } else if constexpr (std::is_same_v<N, BoundLike>) {
                f(*node.operand);
                f(*node.pattern);
            } else if constexpr (std::is_same_v<N, BoundCase>) {
                if (node.operand) {
                    f(**node.operand);
                }
                for (auto& when : node.whens) {
                    f(*when.condition);
                    f(*when.result);
                }
                if (node.else_result) {
                    f(**node.else_result);
                }
            } else if constexpr (std::is_same_v<N, BoundFunction> || std::is_same_v<N, BoundAggregate>) {
                for (auto& arg : node.args) {
                    f(arg);
                }
            } else if constexpr (std::is_same_v<N, BoundSubquery>) {
                if (node.operand) {
                    f(**node.operand);
                }
            }
        },
        e.node);
}

/// Calls f on every expression held directly by a logical plan node (not its inputs).
template <typename P, typename F>
void for_each_plan_expr(P& plan, F&& f) {
    std::visit(
        [&](auto& node) {
            using N = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<N, LogicalValues>) {
                for (auto& row : node.rows) {
                    for (auto& e : row) {
                        f(e);
                    }
                }
            } else if constexpr (std::is_same_v<N, LogicalFilter>) {
                f(node.predicate);
            } else if constexpr (std::is_same_v<N, LogicalProject>) {
                for (auto& e : node.exprs) {
                    f(e);
                }
            } else if constexpr (std::is_same_v<N, LogicalJoin>) {
                if (node.condition) {
                    f(*node.condition);
                }
            } else if constexpr (std::is_same_v<N, LogicalAggregate>) {
                for (auto& e : node.groups) {
                    f(e);
                }
                for (auto& e : node.aggregates) {
                    f(e);
                }
            } else if constexpr (std::is_same_v<N, LogicalSort>) {
                for (auto& key : node.keys) {
                    f(key.expr);
                }
            } else if constexpr (std::is_same_v<N, LogicalLimit>) {
                if (node.limit) {
                    f(*node.limit);
                }
                if (node.offset) {
                    f(*node.offset);
                }
            } else if constexpr (std::is_same_v<N, LogicalInsert>) {
                for (auto& e : node.checks) {
                    f(e);
                }
            } else if constexpr (std::is_same_v<N, LogicalUpdate>) {
                for (auto& assignment : node.assignments) {
                    f(assignment.value);
                }
                for (auto& e : node.checks) {
                    f(e);
                }
            }
        },
        plan.node);
}

/// Calls g on each input plan of a logical plan node.
template <typename P, typename G>
void for_each_plan_input(P& plan, G&& g) {
    std::visit(
        [&](auto& node) {
            using N = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<N, LogicalJoin>) {
                g(*node.left);
                g(*node.right);
            } else if constexpr (requires { node.input; }) {
                g(*node.input);
            }
        },
        plan.node);
}

/// Calls f on every expression held directly by a physical plan node (not its inputs).
template <typename P, typename F>
void for_each_physical_expr(P& plan, F&& f) {
    std::visit(
        [&](auto& node) {
            using N = std::decay_t<decltype(node)>;
            const auto opt = [&](auto& e) {
                if (e) {
                    f(*e);
                }
            };
            const auto all = [&](auto& exprs) {
                for (auto& e : exprs) {
                    f(e);
                }
            };
            if constexpr (std::is_same_v<N, PhysicalSeqScan>) {
                opt(node.filter);
            } else if constexpr (std::is_same_v<N, PhysicalIndexScan>) {
                all(node.equal_keys);
                if (node.lower) {
                    f(node.lower->value);
                }
                if (node.upper) {
                    f(node.upper->value);
                }
                opt(node.filter);
            } else if constexpr (std::is_same_v<N, PhysicalValues>) {
                for (auto& row : node.rows) {
                    all(row);
                }
            } else if constexpr (std::is_same_v<N, PhysicalFilter>) {
                f(node.predicate);
            } else if constexpr (std::is_same_v<N, PhysicalProject>) {
                all(node.exprs);
            } else if constexpr (std::is_same_v<N, PhysicalHashJoin>) {
                all(node.left_keys);
                all(node.right_keys);
                opt(node.residual);
            } else if constexpr (std::is_same_v<N, PhysicalNestedLoopJoin>) {
                opt(node.condition);
            } else if constexpr (std::is_same_v<N, PhysicalHashAggregate>) {
                all(node.groups);
                all(node.aggregates);
            } else if constexpr (std::is_same_v<N, PhysicalSort>) {
                for (auto& key : node.keys) {
                    f(key.expr);
                }
            } else if constexpr (std::is_same_v<N, PhysicalTopN>) {
                for (auto& key : node.keys) {
                    f(key.expr);
                }
                f(node.limit);
                opt(node.offset);
            } else if constexpr (std::is_same_v<N, PhysicalLimit>) {
                opt(node.limit);
                opt(node.offset);
            } else if constexpr (std::is_same_v<N, PhysicalInsert>) {
                all(node.checks);
            } else if constexpr (std::is_same_v<N, PhysicalUpdate>) {
                for (auto& assignment : node.assignments) {
                    f(assignment.value);
                }
                all(node.checks);
            }
        },
        plan.node);
}

/// Calls g on each input plan of a physical plan node.
template <typename P, typename G>
void for_each_physical_input(P& plan, G&& g) {
    std::visit(
        [&](auto& node) {
            using N = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<N, PhysicalHashJoin> || std::is_same_v<N, PhysicalNestedLoopJoin>) {
                g(*node.left);
                g(*node.right);
            } else if constexpr (requires { node.input; }) {
                g(*node.input);
            }
        },
        plan.node);
}

}  // namespace blackbox::storage::sql::detail
