#include "blackbox/storage/sql/binder.hpp"

#include "blackbox/storage/sql/parser.hpp"
#include "plan_walk.hpp"

#include <algorithm>
#include <limits>
#include <set>
#include <string>
#include <type_traits>
#include <utility>

namespace blackbox::storage::sql {
namespace {

// Internal error propagation, converted to SqlResult at the public entry point.
struct BindFailure {
    SqlError error;
};

[[noreturn]] void fail(SqlErrc code, std::string message, SourcePos pos = {}) {
    throw BindFailure{SqlError{code, std::move(message), pos}};
}

std::string quoted(std::string_view name) { return "\"" + std::string(name) + "\""; }

// ---------------------------------------------------------------------------------------------
// Bound-expression helpers
// ---------------------------------------------------------------------------------------------

BoundExpr make(BoundNode node, LogicalType type, bool nullable, SourcePos pos) {
    return BoundExpr{std::move(node), type, nullable, pos};
}

BoundExpr constant(Value value, LogicalType type, SourcePos pos) {
    const bool null = is_null(value);
    return make(BoundConstant{std::move(value)}, type, null, pos);
}

using detail::for_each_child;

bool contains_aggregate(const BoundExpr& e) {
    if (e.is<BoundAggregate>()) {
        return true;
    }
    bool found = false;
    for_each_child(e, [&](const BoundExpr& child) { found = found || contains_aggregate(child); });
    return found;
}

bool plan_references_outer(const LogicalPlan& plan, std::uint32_t depth);

/// Whether `e` reads the row of the query `depth` levels above the expression's own query.
bool expr_references_outer(const BoundExpr& e, std::uint32_t depth) {
    if (const auto* outer = std::get_if<BoundOuterRef>(&e.node)) {
        return outer->depth == depth;
    }
    if (const auto* subquery = std::get_if<BoundSubquery>(&e.node)) {
        if (plan_references_outer(*subquery->plan, depth + 1)) {
            return true;
        }
    }
    bool found = false;
    for_each_child(e, [&](const BoundExpr& child) { found = found || expr_references_outer(child, depth); });
    return found;
}

bool plan_references_outer(const LogicalPlan& plan, std::uint32_t depth) {
    const auto any = [depth](const std::vector<BoundExpr>& exprs) {
        return std::any_of(exprs.begin(), exprs.end(),
                           [depth](const BoundExpr& e) { return expr_references_outer(e, depth); });
    };
    const auto opt = [depth](const std::optional<BoundExpr>& e) { return e && expr_references_outer(*e, depth); };
    return std::visit(
        [&](const auto& node) -> bool {
            using N = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<N, LogicalScan> || std::is_same_v<N, LogicalCreateTable> ||
                          std::is_same_v<N, LogicalCreateIndex>) {
                return false;
            } else if constexpr (std::is_same_v<N, LogicalValues>) {
                return std::any_of(node.rows.begin(), node.rows.end(), any);
            } else if constexpr (std::is_same_v<N, LogicalJoin>) {
                return opt(node.condition) || plan_references_outer(*node.left, depth) ||
                       plan_references_outer(*node.right, depth);
            } else {
                bool found = plan_references_outer(*node.input, depth);
                if constexpr (std::is_same_v<N, LogicalFilter>) {
                    found = found || expr_references_outer(node.predicate, depth);
                } else if constexpr (std::is_same_v<N, LogicalProject>) {
                    found = found || any(node.exprs);
                } else if constexpr (std::is_same_v<N, LogicalAggregate>) {
                    found = found || any(node.groups) || any(node.aggregates);
                } else if constexpr (std::is_same_v<N, LogicalSort>) {
                    for (const SortKey& key : node.keys) {
                        found = found || expr_references_outer(key.expr, depth);
                    }
                } else if constexpr (std::is_same_v<N, LogicalLimit>) {
                    found = found || opt(node.limit) || opt(node.offset);
                }
                return found;
            }
        },
        plan.node);
}

/// Turns column references of a query into outer references `depth` levels up.
void make_outer(BoundExpr& e, std::uint32_t depth) {
    if (const auto* column = std::get_if<BoundColumnRef>(&e.node)) {
        e.node = BoundOuterRef{depth, column->index, column->name};
        return;
    }
    for_each_child(e, [depth](BoundExpr& child) { make_outer(child, depth); });
}

// ---------------------------------------------------------------------------------------------
// AST helpers
// ---------------------------------------------------------------------------------------------

std::optional<AggregateFunction> aggregate_function(std::string_view name) noexcept {
    if (name == "count") {
        return AggregateFunction::count;
    }
    if (name == "sum") {
        return AggregateFunction::sum;
    }
    if (name == "avg") {
        return AggregateFunction::avg;
    }
    if (name == "min") {
        return AggregateFunction::min;
    }
    if (name == "max") {
        return AggregateFunction::max;
    }
    return std::nullopt;
}

/// Whether the AST contains an aggregate call outside any subquery.
bool ast_has_aggregate(const Expr& e) {
    return std::visit(
        [](const auto& node) -> bool {
            using N = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<N, FunctionCall>) {
                if (aggregate_function(node.name)) {
                    return true;
                }
                return std::any_of(node.args.begin(), node.args.end(), ast_has_aggregate);
            } else if constexpr (std::is_same_v<N, UnaryExpr> || std::is_same_v<N, IsNullExpr> ||
                                 std::is_same_v<N, CastExpr> || std::is_same_v<N, InSubqueryExpr>) {
                return ast_has_aggregate(*node.operand);
            } else if constexpr (std::is_same_v<N, BinaryExpr>) {
                return ast_has_aggregate(*node.lhs) || ast_has_aggregate(*node.rhs);
            } else if constexpr (std::is_same_v<N, LogicalExpr>) {
                return std::any_of(node.operands.begin(), node.operands.end(), ast_has_aggregate);
            } else if constexpr (std::is_same_v<N, BetweenExpr>) {
                return ast_has_aggregate(*node.operand) || ast_has_aggregate(*node.low) ||
                       ast_has_aggregate(*node.high);
            } else if constexpr (std::is_same_v<N, InListExpr>) {
                return ast_has_aggregate(*node.operand) ||
                       std::any_of(node.items.begin(), node.items.end(), ast_has_aggregate);
            } else if constexpr (std::is_same_v<N, LikeExpr>) {
                return ast_has_aggregate(*node.operand) || ast_has_aggregate(*node.pattern);
            } else if constexpr (std::is_same_v<N, CaseExpr>) {
                if (node.operand && ast_has_aggregate(**node.operand)) {
                    return true;
                }
                for (const WhenClause& when : node.whens) {
                    if (ast_has_aggregate(*when.condition) || ast_has_aggregate(*when.result)) {
                        return true;
                    }
                }
                return node.else_result && ast_has_aggregate(**node.else_result);
            } else {
                return false;  // Literals, columns, parameters, EXISTS and scalar subqueries.
            }
        },
        e.node);
}

// ---------------------------------------------------------------------------------------------
// Scopes
// ---------------------------------------------------------------------------------------------

struct ScopeColumn {
    std::string qualifier;
    std::string name;
    LogicalType type;
    bool nullable{true};
    bool hidden{false};  ///< Not visible unqualified (the duplicate side of JOIN USING).
};

/// FULL JOIN USING column: unqualified references read coalesce(left, right).
struct MergedColumn {
    std::string name;
    std::uint32_t left{0};
    std::uint32_t right{0};
};

struct Scope {
    std::vector<ScopeColumn> columns;  ///< Position = column index in the FROM row.
    std::vector<MergedColumn> merged;
    std::vector<std::string> qualifiers;
    const Scope* outer{nullptr};

    [[nodiscard]] bool has_qualifier(std::string_view q) const {
        return std::find(qualifiers.begin(), qualifiers.end(), q) != qualifiers.end();
    }
};

std::string display_name(const ScopeColumn& column) {
    return column.qualifier.empty() ? column.name : column.qualifier + "." + column.name;
}

BoundExpr column_ref(const Scope& scope, std::uint32_t index, SourcePos pos) {
    const ScopeColumn& column = scope.columns[index];
    return make(BoundColumnRef{index, display_name(column)}, column.type, column.nullable, pos);
}

/// Rules for one clause's expressions.
struct ExprContext {
    ExprContext(const Scope* scope_in, std::string_view clause_in, bool aggregates = false, bool subqueries = true,
                bool parameters = true) noexcept
        : scope(scope_in),
          clause(clause_in),
          allow_aggregates(aggregates),
          allow_subqueries(subqueries),
          allow_parameters(parameters) {}

    const Scope* scope;
    std::string_view clause;  ///< For messages: "WHERE", "GROUP BY", ...
    bool allow_aggregates;
    bool allow_subqueries;
    bool allow_parameters;
    bool inside_aggregate{false};
};

// ---------------------------------------------------------------------------------------------
// The binder
// ---------------------------------------------------------------------------------------------

struct SelectOutput {
    BoundExpr expr;
    std::string name;
};

class BinderImpl {
public:
    explicit BinderImpl(const Catalog& catalog) : catalog_(catalog) {}

    BoundStatement bind_statement(const Statement& statement) {
        LogicalPlan plan = std::visit([this](const auto& s) { return bind(s); }, statement);
        BoundStatement result;
        for (std::size_t i = 0; i < parameters_.size(); ++i) {
            if (parameters_[i].id == TypeId::unknown) {
                fail(SqlErrc::undetermined_parameter,
                     "could not determine the type of parameter $" + std::to_string(i + 1), parameter_pos_[i]);
            }
        }
        result.plan = std::move(plan);
        result.parameter_types = std::move(parameters_);
        return result;
    }

private:
    // -----------------------------------------------------------------------------------------
    // Coercion
    // -----------------------------------------------------------------------------------------

    /// Converts `e` to `target` under `mode`: infers parameter types, converts constants now
    /// (with range checks), relabels strings for unbounded targets, otherwise inserts a cast.
    BoundExpr coerce(BoundExpr e, const LogicalType& target, CastMode mode, std::string_view context = {}) {
        if (e.type == target || target.id == TypeId::unknown || target.id == TypeId::null_) {
            return e;
        }
        if (const auto* parameter = std::get_if<BoundParameter>(&e.node); parameter && e.type.id == TypeId::unknown) {
            parameters_[parameter->index - 1] = target;
            e.type = target;
            return e;
        }
        if (e.type.id == TypeId::unknown) {
            fail(SqlErrc::undetermined_parameter, "could not determine the type of a parameter expression", e.pos);
        }
        const auto mismatch = [&] {
            fail(SqlErrc::type_mismatch,
                 (context.empty() ? std::string() : std::string(context) + ": ") + "cannot convert " +
                     to_string(e.type) + " to " + to_string(target),
                 e.pos);
        };
        if (const auto* c = std::get_if<BoundConstant>(&e.node)) {
            // A string constant used as a date / timestamp is parsed as one.
            const CastMode effective = is_string(e.type.id) && is_temporal(target.id) ? CastMode::explicit_ : mode;
            if (!can_cast(e.type, target, effective)) {
                mismatch();
            }
            SqlResult<Value> converted = cast_value(c->value, e.type, target, effective);
            if (!converted) {
                SqlError error = converted.error();
                error.pos = e.pos;
                if (!context.empty()) {
                    error.message = std::string(context) + ": " + error.message;
                }
                throw BindFailure{std::move(error)};
            }
            return constant(std::move(converted).value(), target, e.pos);
        }
        if (!can_cast(e.type, target, mode)) {
            mismatch();
        }
        if (is_string(e.type.id) && (target.id == TypeId::text || (target.id == TypeId::varchar && target.length == 0))) {
            e.type = target;  // No conversion needed: every string fits an unbounded string.
            return e;
        }
        const SourcePos pos = e.pos;
        const bool nullable = e.nullable;
        return make(BoundCast{std::move(e), mode != CastMode::explicit_}, target, nullable, pos);
    }

    /// The common type of `exprs` (string constants adapt to a temporal partner), converting
    /// each to it.
    LogicalType unify(std::vector<BoundExpr*> exprs, std::string_view what) {
        const bool any_temporal = std::any_of(exprs.begin(), exprs.end(), [](const BoundExpr* e) {
            return is_temporal(e->type.id) && !e->is<BoundConstant>();
        });
        LogicalType result = LogicalType::of(TypeId::null_);
        for (const BoundExpr* e : exprs) {
            if (any_temporal && is_string(e->type.id) && e->is<BoundConstant>()) {
                continue;
            }
            const auto common = common_type(result, e->type);
            if (!common) {
                fail(SqlErrc::type_mismatch,
                     std::string(what) + ": types " + to_string(result) + " and " + to_string(e->type) +
                         " are not compatible",
                     e->pos);
            }
            result = *common;
        }
        if (result.id == TypeId::null_ &&
            std::any_of(exprs.begin(), exprs.end(), [](const BoundExpr* e) { return e->type.id == TypeId::unknown; })) {
            result = LogicalType::of(TypeId::unknown);
        }
        for (BoundExpr* e : exprs) {
            *e = coerce(std::move(*e), result, CastMode::implicit, what);
        }
        return result;
    }

    BoundExpr require_boolean(BoundExpr e, std::string_view what) {
        if (e.type.id != TypeId::boolean && e.type.id != TypeId::null_ && e.type.id != TypeId::unknown) {
            fail(SqlErrc::type_mismatch, "argument of " + std::string(what) + " must be BOOLEAN, not " + to_string(e.type),
                 e.pos);
        }
        return coerce(std::move(e), LogicalType::of(TypeId::boolean), CastMode::implicit, what);
    }

    BoundExpr require_string(BoundExpr e, std::string_view what) {
        if (!is_string(e.type.id) && e.type.id != TypeId::null_ && e.type.id != TypeId::unknown) {
            fail(SqlErrc::type_mismatch, std::string(what) + " requires a string argument, not " + to_string(e.type),
                 e.pos);
        }
        if (!is_string(e.type.id)) {
            return coerce(std::move(e), LogicalType::of(TypeId::text), CastMode::implicit, what);
        }
        return e;
    }

    BoundExpr require_numeric(BoundExpr e, std::string_view what) {
        if (e.type.id == TypeId::unknown) {
            fail(SqlErrc::undetermined_parameter,
                 "could not determine the type of a parameter used with " + std::string(what), e.pos);
        }
        if (!is_numeric(e.type.id) && e.type.id != TypeId::null_) {
            fail(SqlErrc::type_mismatch, std::string(what) + " requires a numeric argument, not " + to_string(e.type),
                 e.pos);
        }
        return e;
    }

    BoundExpr require_integer(BoundExpr e, std::string_view what) {
        if (e.type.id != TypeId::unknown && e.type.id != TypeId::null_ && !is_integer(e.type.id)) {
            fail(SqlErrc::type_mismatch, std::string(what) + " requires an integer, not " + to_string(e.type), e.pos);
        }
        return coerce(std::move(e), LogicalType::of(TypeId::bigint), CastMode::implicit, what);
    }

    // -----------------------------------------------------------------------------------------
    // Expressions
    // -----------------------------------------------------------------------------------------

    BoundExpr bind_expr(const Expr& e, ExprContext& ctx) {
        return std::visit([&](const auto& node) { return bind_node(node, e.pos, ctx); }, e.node);
    }

    std::vector<BoundExpr> bind_list(const std::vector<Expr>& exprs, ExprContext& ctx) {
        std::vector<BoundExpr> out;
        out.reserve(exprs.size());
        for (const Expr& e : exprs) {
            out.push_back(bind_expr(e, ctx));
        }
        return out;
    }

    BoundExpr bind_node(const Literal& literal, SourcePos pos, ExprContext&) {
        return std::visit(
            [pos](const auto& v) -> BoundExpr {
                using V = std::decay_t<decltype(v)>;
                if constexpr (std::is_same_v<V, NullValue>) {
                    return constant(NullValue{}, LogicalType::of(TypeId::null_), pos);
                } else if constexpr (std::is_same_v<V, bool>) {
                    return constant(v, LogicalType::of(TypeId::boolean), pos);
                } else if constexpr (std::is_same_v<V, std::int64_t>) {
                    const bool fits = v >= std::numeric_limits<std::int32_t>::min() &&
                                      v <= std::numeric_limits<std::int32_t>::max();
                    return constant(v, LogicalType::of(fits ? TypeId::integer : TypeId::bigint), pos);
                } else if constexpr (std::is_same_v<V, double>) {
                    return constant(v, LogicalType::of(TypeId::double_), pos);
                } else if constexpr (std::is_same_v<V, std::string>) {
                    return constant(v, LogicalType::of(TypeId::text), pos);
                } else {
                    return constant(v, LogicalType::of(TypeId::blob), pos);
                }
            },
            literal.value);
    }

    BoundExpr bind_node(const ColumnRef& ref, SourcePos pos, ExprContext& ctx) {
        std::uint32_t depth = 0;
        bool qualifier_seen = false;
        for (const Scope* scope = ctx.scope; scope != nullptr; scope = scope->outer, ++depth) {
            std::optional<BoundExpr> found = lookup(*scope, ref, pos, qualifier_seen);
            if (found) {
                if (depth > 0) {
                    make_outer(*found, depth);
                }
                return std::move(*found);
            }
        }
        if (ref.table && !qualifier_seen) {
            fail(SqlErrc::unknown_table, "missing FROM-clause entry for table " + quoted(*ref.table), pos);
        }
        const std::string name = ref.table ? *ref.table + "." + ref.column : ref.column;
        if (ctx.scope == nullptr) {
            fail(SqlErrc::unknown_column,
                 "column " + quoted(name) + " cannot be used in " + std::string(ctx.clause), pos);
        }
        fail(SqlErrc::unknown_column, "column " + quoted(name) + " does not exist", pos);
    }

    /// Resolves in one scope; nullopt if the name is not there (try the next outer scope).
    static std::optional<BoundExpr> lookup(const Scope& scope, const ColumnRef& ref, SourcePos pos,
                                           bool& qualifier_seen) {
        std::optional<std::uint32_t> match;
        if (ref.table) {
            if (!scope.has_qualifier(*ref.table)) {
                return std::nullopt;
            }
            qualifier_seen = true;
            for (std::uint32_t i = 0; i < scope.columns.size(); ++i) {
                const ScopeColumn& column = scope.columns[i];
                if (column.qualifier == *ref.table && column.name == ref.column) {
                    if (match) {
                        fail(SqlErrc::ambiguous_column,
                             "column reference " + quoted(*ref.table + "." + ref.column) + " is ambiguous", pos);
                    }
                    match = i;
                }
            }
            if (!match) {
                fail(SqlErrc::unknown_column,
                     "column " + quoted(*ref.table + "." + ref.column) + " does not exist", pos);
            }
            return column_ref(scope, *match, pos);
        }
        for (const MergedColumn& merged : scope.merged) {
            if (merged.name == ref.column) {
                BoundExpr left = column_ref(scope, merged.left, pos);
                BoundExpr right = column_ref(scope, merged.right, pos);
                const LogicalType type = left.type;
                const bool nullable = left.nullable && right.nullable;
                BoundFunction coalesce{ScalarFunction::coalesce, {}};
                coalesce.args.push_back(std::move(left));
                coalesce.args.push_back(std::move(right));
                return make(std::move(coalesce), type, nullable, pos);
            }
        }
        for (std::uint32_t i = 0; i < scope.columns.size(); ++i) {
            const ScopeColumn& column = scope.columns[i];
            if (!column.hidden && column.name == ref.column) {
                if (match) {
                    fail(SqlErrc::ambiguous_column, "column reference " + quoted(ref.column) + " is ambiguous", pos);
                }
                match = i;
            }
        }
        if (!match) {
            return std::nullopt;
        }
        return column_ref(scope, *match, pos);
    }

    BoundExpr bind_node(const Parameter& parameter, SourcePos pos, ExprContext& ctx) {
        if (!ctx.allow_parameters) {
            fail(SqlErrc::unsupported, "parameters are not allowed in " + std::string(ctx.clause), pos);
        }
        if (parameters_.size() < parameter.index) {
            parameters_.resize(parameter.index, LogicalType::of(TypeId::unknown));
            parameter_pos_.resize(parameter.index);
        }
        parameter_pos_[parameter.index - 1] = pos;
        return make(BoundParameter{parameter.index}, LogicalType::of(TypeId::unknown), true, pos);
    }

    BoundExpr bind_node(const UnaryExpr& unary, SourcePos pos, ExprContext& ctx) {
        BoundExpr operand = bind_expr(*unary.operand, ctx);
        if (unary.op == UnaryOp::logical_not) {
            operand = require_boolean(std::move(operand), "NOT");
            const bool nullable = operand.nullable;
            return make(BoundUnary{UnaryOp::logical_not, std::move(operand)}, LogicalType::of(TypeId::boolean),
                        nullable, pos);
        }
        operand = require_numeric(std::move(operand), unary.op == UnaryOp::negate ? "unary -" : "unary +");
        const LogicalType type = operand.type;
        const bool nullable = operand.nullable;
        return make(BoundUnary{unary.op, std::move(operand)}, type, nullable, pos);
    }

    BoundExpr bind_node(const BinaryExpr& binary, SourcePos pos, ExprContext& ctx) {
        BoundExpr lhs = bind_expr(*binary.lhs, ctx);
        BoundExpr rhs = bind_expr(*binary.rhs, ctx);
        const std::string op_name = "operator " + std::string(to_string(binary.op));
        const bool nullable = lhs.nullable || rhs.nullable;
        LogicalType result;
        switch (binary.op) {
            case BinaryOp::eq:
            case BinaryOp::neq:
            case BinaryOp::lt:
            case BinaryOp::lt_eq:
            case BinaryOp::gt:
            case BinaryOp::gt_eq: {
                const LogicalType common = unify({&lhs, &rhs}, op_name);
                if (common.id == TypeId::blob && binary.op != BinaryOp::eq && binary.op != BinaryOp::neq) {
                    fail(SqlErrc::type_mismatch, op_name + " cannot order BLOB values", pos);
                }
                result = LogicalType::of(TypeId::boolean);
                break;
            }
            case BinaryOp::concat:
                lhs = require_string(std::move(lhs), op_name);
                rhs = require_string(std::move(rhs), op_name);
                result = LogicalType::of(TypeId::text);
                break;
            default: result = arithmetic(binary.op, lhs, rhs, op_name, pos); break;
        }
        return make(BoundBinary{binary.op, std::move(lhs), std::move(rhs)}, result, nullable, pos);
    }

    LogicalType arithmetic(BinaryOp op, BoundExpr& lhs, BoundExpr& rhs, const std::string& op_name, SourcePos pos) {
        // An untyped parameter takes the other side's type.
        if (lhs.type.id == TypeId::unknown && rhs.type.id != TypeId::unknown) {
            lhs = coerce(std::move(lhs), rhs.type, CastMode::implicit, op_name);
        } else if (rhs.type.id == TypeId::unknown && lhs.type.id != TypeId::unknown) {
            rhs = coerce(std::move(rhs), lhs.type, CastMode::implicit, op_name);
        }
        lhs = require_numeric(std::move(lhs), op_name);
        rhs = require_numeric(std::move(rhs), op_name);
        const LogicalType common = unify({&lhs, &rhs}, op_name);
        if (op == BinaryOp::modulo && (common.id == TypeId::real || common.id == TypeId::double_)) {
            fail(SqlErrc::type_mismatch, op_name + " requires integer or DECIMAL operands", pos);
        }
        if (common.id == TypeId::decimal) {
            if (op == BinaryOp::multiply) {
                return LogicalType::decimal(kMaxDecimalPrecision, std::min(kMaxDecimalPrecision, common.scale * 2));
            }
            if (op == BinaryOp::divide) {
                return LogicalType::of(TypeId::double_);
            }
        }
        return common;
    }

    BoundExpr bind_node(const LogicalExpr& logical, SourcePos pos, ExprContext& ctx) {
        BoundLogical node{logical.op, {}};
        bool nullable = false;
        for (const Expr& operand : logical.operands) {
            BoundExpr bound = require_boolean(bind_expr(operand, ctx), to_string(logical.op));
            nullable = nullable || bound.nullable;
            node.operands.push_back(std::move(bound));
        }
        return make(std::move(node), LogicalType::of(TypeId::boolean), nullable, pos);
    }

    BoundExpr bind_node(const IsNullExpr& e, SourcePos pos, ExprContext& ctx) {
        return make(BoundIsNull{bind_expr(*e.operand, ctx), e.negated}, LogicalType::of(TypeId::boolean), false, pos);
    }

    BoundExpr bind_node(const BetweenExpr& e, SourcePos pos, ExprContext& ctx) {
        BoundExpr operand = bind_expr(*e.operand, ctx);
        BoundExpr low = bind_expr(*e.low, ctx);
        BoundExpr high = bind_expr(*e.high, ctx);
        const LogicalType common = unify({&operand, &low, &high}, "BETWEEN");
        if (common.id == TypeId::blob) {
            fail(SqlErrc::type_mismatch, "BETWEEN cannot order BLOB values", pos);
        }
        const bool nullable = operand.nullable || low.nullable || high.nullable;
        return make(BoundBetween{std::move(operand), std::move(low), std::move(high), e.negated},
                    LogicalType::of(TypeId::boolean), nullable, pos);
    }

    BoundExpr bind_node(const InListExpr& e, SourcePos pos, ExprContext& ctx) {
        BoundInList node{bind_expr(*e.operand, ctx), bind_list(e.items, ctx), e.negated};
        std::vector<BoundExpr*> all{&*node.operand};
        bool nullable = node.operand->nullable;
        for (BoundExpr& item : node.items) {
            all.push_back(&item);
            nullable = nullable || item.nullable;
        }
        unify(std::move(all), "IN");
        return make(std::move(node), LogicalType::of(TypeId::boolean), nullable, pos);
    }

    BoundExpr bind_node(const LikeExpr& e, SourcePos pos, ExprContext& ctx) {
        BoundExpr operand = require_string(bind_expr(*e.operand, ctx), "LIKE");
        BoundExpr pattern = require_string(bind_expr(*e.pattern, ctx), "LIKE");
        const bool nullable = operand.nullable || pattern.nullable;
        return make(BoundLike{std::move(operand), std::move(pattern), e.negated}, LogicalType::of(TypeId::boolean),
                    nullable, pos);
    }

    LogicalPlan bind_subquery(const SelectStmt& query, SourcePos pos, ExprContext& ctx) {
        if (!ctx.allow_subqueries) {
            fail(SqlErrc::unsupported, "subqueries are not allowed in " + std::string(ctx.clause), pos);
        }
        return bind_select(query, ctx.scope);
    }

    static void require_single_column(const LogicalPlan& plan, SourcePos pos) {
        if (plan.columns.size() != 1) {
            fail(SqlErrc::arity_mismatch,
                 "subquery must return exactly one column, not " + std::to_string(plan.columns.size()), pos);
        }
    }

    BoundExpr bind_node(const InSubqueryExpr& e, SourcePos pos, ExprContext& ctx) {
        BoundExpr operand = bind_expr(*e.operand, ctx);
        LogicalPlan plan = bind_subquery(*e.query, pos, ctx);
        require_single_column(plan, pos);
        const OutputColumn column = plan.columns[0];
        BoundExpr probe = make(BoundColumnRef{0, column.name}, column.type, column.nullable, pos);
        const LogicalType common = unify({&operand, &probe}, "IN");
        if (!(probe.type == column.type)) {
            // Convert the subquery's column to the common type.
            LogicalPlan wrapped{LogicalProject{std::move(plan), {}}, {}};
            auto& project = std::get<LogicalProject>(wrapped.node);
            project.exprs.push_back(std::move(probe));
            wrapped.columns.push_back(OutputColumn{std::nullopt, column.name, common, column.nullable});
            plan = std::move(wrapped);
        }
        const bool nullable = operand.nullable || column.nullable;
        return make(BoundSubquery{SubqueryKind::in, std::move(plan), Box<BoundExpr>(std::move(operand)), e.negated,
                                  nullptr},
                    LogicalType::of(TypeId::boolean), nullable, pos);
    }

    BoundExpr bind_node(const ExistsExpr& e, SourcePos pos, ExprContext& ctx) {
        LogicalPlan plan = bind_subquery(*e.query, pos, ctx);
        return make(BoundSubquery{SubqueryKind::exists, std::move(plan), std::nullopt, false, nullptr},
                    LogicalType::of(TypeId::boolean), false, pos);
    }

    BoundExpr bind_node(const SubqueryExpr& e, SourcePos pos, ExprContext& ctx) {
        LogicalPlan plan = bind_subquery(*e.query, pos, ctx);
        require_single_column(plan, pos);
        const LogicalType type = plan.columns[0].type;
        return make(BoundSubquery{SubqueryKind::scalar, std::move(plan), std::nullopt, false, nullptr}, type, true,
                    pos);
    }

    BoundExpr bind_node(const CastExpr& e, SourcePos pos, ExprContext& ctx) {
        SqlResult<LogicalType> target = logical_type_from(e.type);
        if (!target) {
            fail(target.error().code, target.error().message, pos);
        }
        BoundExpr operand = bind_expr(*e.operand, ctx);
        if (!can_cast(operand.type, target.value(), CastMode::explicit_)) {
            fail(SqlErrc::type_mismatch,
                 "cannot cast " + to_string(operand.type) + " to " + to_string(target.value()), pos);
        }
        BoundExpr result = coerce(std::move(operand), target.value(), CastMode::explicit_, "CAST");
        result.pos = pos;
        return result;
    }

    BoundExpr bind_node(const CaseExpr& e, SourcePos pos, ExprContext& ctx) {
        BoundCase node;
        if (e.operand) {
            node.operand = Box<BoundExpr>(bind_expr(**e.operand, ctx));
        }
        for (const WhenClause& when : e.whens) {
            BoundExpr condition = bind_expr(*when.condition, ctx);
            if (!e.operand) {
                condition = require_boolean(std::move(condition), "CASE WHEN");
            }
            node.whens.push_back(BoundWhen{std::move(condition), bind_expr(*when.result, ctx)});
        }
        if (e.else_result) {
            node.else_result = Box<BoundExpr>(bind_expr(**e.else_result, ctx));
        }
        if (node.operand) {
            std::vector<BoundExpr*> compared{&**node.operand};
            for (BoundWhen& when : node.whens) {
                compared.push_back(&*when.condition);
            }
            unify(std::move(compared), "CASE");
        }
        std::vector<BoundExpr*> results;
        bool nullable = !node.else_result;
        for (BoundWhen& when : node.whens) {
            results.push_back(&*when.result);
            nullable = nullable || when.result->nullable;
        }
        if (node.else_result) {
            results.push_back(&**node.else_result);
            nullable = nullable || (*node.else_result)->nullable;
        }
        const LogicalType type = unify(std::move(results), "CASE result");
        return make(std::move(node), type, nullable, pos);
    }

    BoundExpr bind_node(const FunctionCall& call, SourcePos pos, ExprContext& ctx) {
        if (const auto aggregate = aggregate_function(call.name)) {
            return bind_aggregate(*aggregate, call, pos, ctx);
        }
        if (call.distinct || call.star) {
            fail(SqlErrc::invalid_arguments,
                 std::string(call.star ? "*" : "DISTINCT") + " is only allowed in aggregate functions", pos);
        }
        return bind_scalar_function(call, pos, ctx);
    }

    BoundExpr bind_aggregate(AggregateFunction function, const FunctionCall& call, SourcePos pos, ExprContext& ctx) {
        if (ctx.inside_aggregate) {
            fail(SqlErrc::aggregate_misuse, "aggregate function calls cannot be nested", pos);
        }
        if (!ctx.allow_aggregates) {
            fail(SqlErrc::aggregate_misuse, "aggregate functions are not allowed in " + std::string(ctx.clause), pos);
        }
        if (call.star) {
            if (function != AggregateFunction::count) {
                fail(SqlErrc::invalid_arguments, call.name + "(*) is not valid; only count(*)", pos);
            }
            return make(BoundAggregate{AggregateFunction::count_star, {}, false}, LogicalType::of(TypeId::bigint),
                        false, pos);
        }
        if (call.args.size() != 1) {
            fail(SqlErrc::invalid_arguments,
                 "aggregate " + call.name + " takes exactly one argument, got " + std::to_string(call.args.size()), pos);
        }
        ctx.inside_aggregate = true;
        BoundExpr arg = bind_expr(call.args[0], ctx);
        ctx.inside_aggregate = false;
        LogicalType type;
        bool nullable = true;
        switch (function) {
            case AggregateFunction::count:
                type = LogicalType::of(TypeId::bigint);
                nullable = false;
                if (arg.type.id == TypeId::unknown) {
                    arg = coerce(std::move(arg), LogicalType::of(TypeId::text), CastMode::implicit);
                }
                break;
            case AggregateFunction::sum:
                arg = require_numeric(std::move(arg), "sum");
                if (is_integer(arg.type.id)) {
                    type = LogicalType::of(TypeId::bigint);
                } else if (arg.type.id == TypeId::decimal) {
                    type = LogicalType::decimal(kMaxDecimalPrecision, arg.type.scale);
                } else {
                    type = LogicalType::of(TypeId::double_);
                }
                break;
            case AggregateFunction::avg:
                arg = require_numeric(std::move(arg), "avg");
                type = LogicalType::of(TypeId::double_);
                break;
            case AggregateFunction::min:
            case AggregateFunction::max:
                if (arg.type.id == TypeId::unknown) {
                    fail(SqlErrc::undetermined_parameter, "could not determine the type of the argument of " + call.name,
                         arg.pos);
                }
                if (arg.type.id == TypeId::blob) {
                    fail(SqlErrc::type_mismatch, call.name + " cannot order BLOB values", arg.pos);
                }
                type = arg.type;
                break;
            case AggregateFunction::count_star: break;
        }
        BoundAggregate node{function, {}, call.distinct};
        node.args.push_back(std::move(arg));
        return make(std::move(node), type, nullable, pos);
    }

    void expect_args(const FunctionCall& call, std::size_t min, std::size_t max, SourcePos pos) {
        if (call.args.size() < min || call.args.size() > max) {
            const std::string expected =
                min == max ? std::to_string(min) : std::to_string(min) + " to " + std::to_string(max);
            fail(SqlErrc::invalid_arguments, "function " + call.name + " expects " + expected +
                                                 " argument(s), got " + std::to_string(call.args.size()),
                 pos);
        }
    }

    BoundExpr bind_scalar_function(const FunctionCall& call, SourcePos pos, ExprContext& ctx) {
        const std::string& name = call.name;
        std::vector<BoundExpr> args;
        const auto finish = [&](ScalarFunction function, LogicalType type, bool nullable) {
            return make(BoundFunction{function, std::move(args)}, type, nullable, pos);
        };
        const auto any_nullable = [&] {
            return std::any_of(args.begin(), args.end(), [](const BoundExpr& a) { return a.nullable; });
        };
        if (name == "abs") {
            expect_args(call, 1, 1, pos);
            args.push_back(require_numeric(bind_expr(call.args[0], ctx), name));
            const LogicalType type = args[0].type;
            return finish(ScalarFunction::abs, type, any_nullable());
        }
        if (name == "round") {
            expect_args(call, 1, 2, pos);
            args.push_back(require_numeric(bind_expr(call.args[0], ctx), name));
            if (call.args.size() == 2) {
                args.push_back(require_integer(bind_expr(call.args[1], ctx), "round digits"));
            }
            LogicalType type = args[0].type;
            if (type.id == TypeId::real) {
                type = LogicalType::of(TypeId::double_);
            } else if (type.id == TypeId::decimal && call.args.size() == 1) {
                type = LogicalType::decimal(std::max<std::uint32_t>(1, type.length - type.scale), 0);
            }
            return finish(ScalarFunction::round, type, any_nullable());
        }
        if (name == "lower" || name == "upper" || name == "trim") {
            expect_args(call, 1, 1, pos);
            args.push_back(require_string(bind_expr(call.args[0], ctx), name));
            const ScalarFunction function = name == "lower"   ? ScalarFunction::lower
                                            : name == "upper" ? ScalarFunction::upper
                                                              : ScalarFunction::trim;
            return finish(function, LogicalType::of(TypeId::text), any_nullable());
        }
        if (name == "length" || name == "char_length") {
            expect_args(call, 1, 1, pos);
            args.push_back(require_string(bind_expr(call.args[0], ctx), name));
            return finish(ScalarFunction::length, LogicalType::of(TypeId::integer), any_nullable());
        }
        if (name == "octet_length") {
            expect_args(call, 1, 1, pos);
            BoundExpr arg = bind_expr(call.args[0], ctx);
            if (arg.type.id != TypeId::blob) {
                arg = require_string(std::move(arg), name);
            }
            args.push_back(std::move(arg));
            return finish(ScalarFunction::octet_length, LogicalType::of(TypeId::integer), any_nullable());
        }
        if (name == "substr" || name == "substring") {
            expect_args(call, 2, 3, pos);
            args.push_back(require_string(bind_expr(call.args[0], ctx), name));
            for (std::size_t i = 1; i < call.args.size(); ++i) {
                args.push_back(require_integer(bind_expr(call.args[i], ctx), name));
            }
            return finish(ScalarFunction::substr, LogicalType::of(TypeId::text), any_nullable());
        }
        if (name == "coalesce") {
            expect_args(call, 1, std::numeric_limits<std::size_t>::max(), pos);
            args = bind_list(call.args, ctx);
            std::vector<BoundExpr*> all;
            for (BoundExpr& arg : args) {
                all.push_back(&arg);
            }
            const LogicalType type = unify(std::move(all), name);
            const bool nullable = std::all_of(args.begin(), args.end(), [](const BoundExpr& a) { return a.nullable; });
            return finish(ScalarFunction::coalesce, type, nullable);
        }
        if (name == "nullif") {
            expect_args(call, 2, 2, pos);
            args = bind_list(call.args, ctx);
            const LogicalType type = unify({&args[0], &args[1]}, name);
            return finish(ScalarFunction::nullif, type, true);
        }
        if (name == "now" || name == "current_timestamp") {
            expect_args(call, 0, 0, pos);
            return finish(ScalarFunction::now, LogicalType::of(TypeId::timestamp), false);
        }
        fail(SqlErrc::unknown_function, "function " + quoted(name) + " does not exist", pos);
    }

    // -----------------------------------------------------------------------------------------
    // FROM
    // -----------------------------------------------------------------------------------------

    static void add_qualifier(Scope& scope, const std::string& qualifier) {
        if (scope.has_qualifier(qualifier)) {
            fail(SqlErrc::duplicate_alias, "table name " + quoted(qualifier) + " specified more than once");
        }
        scope.qualifiers.push_back(qualifier);
    }

    std::shared_ptr<const TableSchema> table_or_fail(const std::string& name) const {
        std::shared_ptr<const TableSchema> table = catalog_.find_table(name);
        if (!table) {
            fail(SqlErrc::unknown_table, "table " + quoted(name) + " does not exist");
        }
        return table;
    }

    static void append_table_columns(Scope& scope, LogicalPlan& plan, const TableSchema& table,
                                     const std::string& qualifier) {
        for (const ColumnSchema& column : table.columns) {
            scope.columns.push_back(ScopeColumn{qualifier, column.name, column.type, column.nullable, false});
            plan.columns.push_back(OutputColumn{qualifier, column.name, column.type, column.nullable});
        }
    }

    LogicalPlan bind_table_ref(const TableRef& ref, Scope& scope) {
        return std::visit([&](const auto& node) { return bind_from_item(node, scope); }, ref.node);
    }

    LogicalPlan bind_from_item(const NamedTable& named, Scope& scope) {
        std::shared_ptr<const TableSchema> table = table_or_fail(named.name);
        const std::string qualifier = named.alias.value_or(named.name);
        add_qualifier(scope, qualifier);
        LogicalPlan plan{LogicalScan{table, qualifier}, {}};
        append_table_columns(scope, plan, *table, qualifier);
        return plan;
    }

    LogicalPlan bind_from_item(const DerivedTable& derived, Scope& scope) {
        LogicalPlan plan = bind_select(*derived.query, nullptr);
        add_qualifier(scope, derived.alias);
        for (OutputColumn& column : plan.columns) {
            column.qualifier = derived.alias;
            scope.columns.push_back(ScopeColumn{derived.alias, column.name, column.type, column.nullable, false});
        }
        return plan;
    }

    /// The single visible column named `name` among scope.columns[begin, end).
    static std::uint32_t using_column(const Scope& scope, std::size_t begin, std::size_t end, const std::string& name,
                                      std::string_view side) {
        std::optional<std::uint32_t> match;
        for (std::size_t i = begin; i < end; ++i) {
            if (!scope.columns[i].hidden && scope.columns[i].name == name) {
                if (match) {
                    fail(SqlErrc::ambiguous_column, "common column name " + quoted(name) + " appears more than once in " +
                                                        std::string(side) + " table");
                }
                match = static_cast<std::uint32_t>(i);
            }
        }
        if (!match) {
            fail(SqlErrc::unknown_column, "column " + quoted(name) + " specified in USING clause does not exist in " +
                                              std::string(side) + " table");
        }
        return *match;
    }

    LogicalPlan bind_from_item(const JoinedTable& join, Scope& scope) {
        const std::size_t left_begin = scope.columns.size();
        LogicalPlan left = bind_table_ref(*join.left, scope);
        const std::size_t right_begin = scope.columns.size();
        LogicalPlan right = bind_table_ref(*join.right, scope);
        const std::size_t right_end = scope.columns.size();

        const bool left_nullable = join.kind == JoinKind::right || join.kind == JoinKind::full;
        const bool right_nullable = join.kind == JoinKind::left || join.kind == JoinKind::full;
        for (std::size_t i = left_begin; i < right_end; ++i) {
            if (i < right_begin ? left_nullable : right_nullable) {
                scope.columns[i].nullable = true;
            }
        }

        std::optional<BoundExpr> condition;
        if (const auto* on = std::get_if<JoinOn>(&join.condition)) {
            ExprContext ctx{&scope, "JOIN conditions"};
            condition = require_boolean(bind_expr(on->condition, ctx), "JOIN/ON");
        } else if (const auto* using_clause = std::get_if<JoinUsing>(&join.condition)) {
            BoundLogical equalities{LogicalOp::logical_and, {}};
            std::set<std::string> seen;
            for (const std::string& name : using_clause->columns) {
                if (!seen.insert(name).second) {
                    fail(SqlErrc::duplicate_column, "column " + quoted(name) + " appears more than once in USING clause");
                }
                const std::uint32_t l = using_column(scope, left_begin, right_begin, name, "left");
                const std::uint32_t r = using_column(scope, right_begin, right_end, name, "right");
                BoundExpr lhs = column_ref(scope, l, {});
                BoundExpr rhs = column_ref(scope, r, {});
                const LogicalType common = unify({&lhs, &rhs}, "JOIN/USING " + quoted(name));
                const bool nullable = lhs.nullable || rhs.nullable;
                equalities.operands.push_back(make(BoundBinary{BinaryOp::eq, std::move(lhs), std::move(rhs)},
                                                   LogicalType::of(TypeId::boolean), nullable, {}));
                switch (join.kind) {
                    case JoinKind::right: scope.columns[l].hidden = true; break;
                    case JoinKind::full:
                        scope.columns[l].hidden = true;
                        scope.columns[r].hidden = true;
                        scope.merged.push_back(MergedColumn{name, l, r});
                        scope.columns[l].type = common;
                        scope.columns[r].type = common;
                        break;
                    default: scope.columns[r].hidden = true; break;
                }
            }
            if (equalities.operands.size() == 1) {
                condition = std::move(equalities.operands[0]);
            } else {
                const bool nullable = std::any_of(equalities.operands.begin(), equalities.operands.end(),
                                                  [](const BoundExpr& e) { return e.nullable; });
                condition = make(std::move(equalities), LogicalType::of(TypeId::boolean), nullable, {});
            }
        }

        LogicalPlan plan{LogicalJoin{join.kind, std::move(left), std::move(right), std::move(condition)}, {}};
        const auto& joined = std::get<LogicalJoin>(plan.node);
        for (const OutputColumn& column : joined.left->columns) {
            plan.columns.push_back(column);
            plan.columns.back().nullable = column.nullable || left_nullable;
        }
        for (const OutputColumn& column : joined.right->columns) {
            plan.columns.push_back(column);
            plan.columns.back().nullable = column.nullable || right_nullable;
        }
        return plan;
    }

    // -----------------------------------------------------------------------------------------
    // SELECT
    // -----------------------------------------------------------------------------------------

    static std::string output_name(const Expr& e) {
        if (const auto* column = std::get_if<ColumnRef>(&e.node)) {
            return column->column;
        }
        if (const auto* call = std::get_if<FunctionCall>(&e.node)) {
            return call->name;
        }
        if (const auto* cast = std::get_if<CastExpr>(&e.node)) {
            return output_name(*cast->operand);
        }
        return "?column?";
    }

    void expand_wildcard(const Wildcard& wildcard, const Scope& scope, std::vector<SelectOutput>& items) {
        if (wildcard.table) {
            if (!scope.has_qualifier(*wildcard.table)) {
                fail(SqlErrc::unknown_table, "missing FROM-clause entry for table " + quoted(*wildcard.table));
            }
            for (std::uint32_t i = 0; i < scope.columns.size(); ++i) {
                if (scope.columns[i].qualifier == *wildcard.table) {
                    items.push_back(SelectOutput{column_ref(scope, i, {}), scope.columns[i].name});
                }
            }
            return;
        }
        if (scope.columns.empty()) {
            fail(SqlErrc::unknown_table, "SELECT * with no tables specified is not valid");
        }
        for (std::uint32_t i = 0; i < scope.columns.size(); ++i) {
            const ScopeColumn& column = scope.columns[i];
            if (!column.hidden) {
                items.push_back(SelectOutput{column_ref(scope, i, {}), column.name});
                continue;
            }
            for (const MergedColumn& merged : scope.merged) {
                if (merged.left == i) {
                    bool unused = false;
                    std::optional<BoundExpr> coalesced = lookup(scope, ColumnRef{std::nullopt, merged.name}, {}, unused);
                    items.push_back(SelectOutput{std::move(*coalesced), merged.name});
                }
            }
        }
    }

    struct Grouping {
        std::vector<BoundExpr> groups;
        std::vector<BoundExpr> aggregates;
    };

    /// Rewrites an expression over the FROM row into one over the Aggregate's output row.
    void rewrite_grouped(BoundExpr& e, Grouping& grouping) {
        for (std::size_t i = 0; i < grouping.groups.size(); ++i) {
            if (e == grouping.groups[i]) {
                e.node = BoundColumnRef{static_cast<std::uint32_t>(i), to_string(grouping.groups[i])};
                return;
            }
        }
        if (e.is<BoundAggregate>()) {
            std::size_t slot = 0;
            while (slot < grouping.aggregates.size() && !(grouping.aggregates[slot] == e)) {
                ++slot;
            }
            if (slot == grouping.aggregates.size()) {
                grouping.aggregates.push_back(e);
            }
            e.node = BoundColumnRef{static_cast<std::uint32_t>(grouping.groups.size() + slot),
                                    to_string(grouping.aggregates[slot])};
            return;
        }
        if (const auto* column = std::get_if<BoundColumnRef>(&e.node)) {
            fail(SqlErrc::grouping_error,
                 "column " + quoted(column->name) +
                     " must appear in the GROUP BY clause or be used in an aggregate function",
                 e.pos);
        }
        if (const auto* subquery = std::get_if<BoundSubquery>(&e.node)) {
            if (plan_references_outer(*subquery->plan, 1)) {
                fail(SqlErrc::unsupported, "correlated subqueries are not supported in an aggregating query's "
                                           "select list, HAVING or ORDER BY",
                     e.pos);
            }
        }
        for_each_child(e, [&](BoundExpr& child) { rewrite_grouped(child, grouping); });
    }

    static bool is_bare_name(const Expr& e) {
        const auto* column = std::get_if<ColumnRef>(&e.node);
        return column != nullptr && !column->table;
    }

    /// 1-based select-list position from an integer literal, if `e` is one.
    static std::optional<std::size_t> ordinal(const Expr& e, std::size_t count, std::string_view clause) {
        const auto* literal = std::get_if<Literal>(&e.node);
        if (literal == nullptr) {
            return std::nullopt;
        }
        const auto* value = std::get_if<std::int64_t>(&literal->value);
        if (value == nullptr) {
            return std::nullopt;
        }
        if (*value < 1 || static_cast<std::uint64_t>(*value) > count) {
            fail(SqlErrc::invalid_value,
                 std::string(clause) + " position " + std::to_string(*value) + " is not in select list", e.pos);
        }
        return static_cast<std::size_t>(*value - 1);
    }

    LogicalPlan bind_select(const SelectStmt& select, const Scope* outer) {
        Scope scope;
        scope.outer = outer;
        LogicalPlan plan;
        if (select.from) {
            plan = bind_table_ref(*select.from, scope);
        } else {
            plan = LogicalPlan{LogicalValues{{std::vector<BoundExpr>{}}}, {}};
        }

        if (select.where) {
            ExprContext ctx{&scope, "WHERE"};
            BoundExpr predicate = require_boolean(bind_expr(*select.where, ctx), "WHERE");
            std::vector<OutputColumn> columns = plan.columns;
            plan = LogicalPlan{LogicalFilter{std::move(plan), std::move(predicate)}, std::move(columns)};
        }

        bool aggregating = !select.group_by.empty() || select.having.has_value();
        for (const SelectItem& item : select.items) {
            if (const auto* e = std::get_if<SelectExpr>(&item)) {
                aggregating = aggregating || ast_has_aggregate(e->expr);
            }
        }
        for (const OrderItem& item : select.order_by) {
            aggregating = aggregating || ast_has_aggregate(item.expr);
        }

        // Select list, over the FROM row.
        std::vector<SelectOutput> items;
        {
            ExprContext ctx{&scope, "the select list", aggregating};
            for (const SelectItem& item : select.items) {
                if (const auto* wildcard = std::get_if<Wildcard>(&item)) {
                    expand_wildcard(*wildcard, scope, items);
                } else {
                    const auto& e = std::get<SelectExpr>(item);
                    items.push_back(SelectOutput{bind_expr(e.expr, ctx), e.alias.value_or(output_name(e.expr))});
                }
            }
        }

        Grouping grouping;
        std::optional<BoundExpr> having;
        if (aggregating) {
            ExprContext group_ctx{&scope, "GROUP BY"};
            for (const Expr& e : select.group_by) {
                std::optional<BoundExpr> group;
                if (const auto position = ordinal(e, items.size(), "GROUP BY")) {
                    group = items[*position].expr;
                } else if (is_bare_name(e)) {
                    const auto& name = std::get<ColumnRef>(e.node).column;
                    bool unused = false;
                    if (!lookup(scope, std::get<ColumnRef>(e.node), e.pos, unused)) {
                        for (const SelectOutput& item : items) {
                            if (item.name == name) {
                                group = item.expr;
                                break;
                            }
                        }
                    }
                }
                if (!group) {
                    group = bind_expr(e, group_ctx);
                }
                if (contains_aggregate(*group)) {
                    fail(SqlErrc::aggregate_misuse, "aggregate functions are not allowed in GROUP BY", e.pos);
                }
                grouping.groups.push_back(std::move(*group));
            }
            for (SelectOutput& item : items) {
                rewrite_grouped(item.expr, grouping);
            }
            if (select.having) {
                ExprContext ctx{&scope, "HAVING", true};
                BoundExpr bound = require_boolean(bind_expr(*select.having, ctx), "HAVING");
                rewrite_grouped(bound, grouping);
                having = std::move(bound);
            }
        }

        // ORDER BY keys: positions in the projection (hidden extra columns appended as needed).
        std::vector<SelectOutput> hidden;
        std::vector<SortKey> keys;
        for (const OrderItem& item : select.order_by) {
            std::optional<std::size_t> target = ordinal(item.expr, items.size(), "ORDER BY");
            if (!target && is_bare_name(item.expr)) {
                const std::string& name = std::get<ColumnRef>(item.expr.node).column;
                for (std::size_t i = 0; i < items.size(); ++i) {
                    if (items[i].name == name) {
                        if (target && !(items[*target].expr == items[i].expr)) {
                            fail(SqlErrc::ambiguous_column, "ORDER BY " + quoted(name) + " is ambiguous", item.expr.pos);
                        }
                        target = target.value_or(i);
                    }
                }
            }
            if (!target) {
                ExprContext ctx{&scope, "ORDER BY", aggregating};
                BoundExpr bound = bind_expr(item.expr, ctx);
                if (aggregating) {
                    rewrite_grouped(bound, grouping);
                }
                for (std::size_t i = 0; i < items.size() && !target; ++i) {
                    if (items[i].expr == bound) {
                        target = i;
                    }
                }
                for (std::size_t i = 0; i < hidden.size() && !target; ++i) {
                    if (hidden[i].expr == bound) {
                        target = items.size() + i;
                    }
                }
                if (!target) {
                    if (select.distinct) {
                        fail(SqlErrc::invalid_value,
                             "for SELECT DISTINCT, ORDER BY expressions must appear in select list", item.expr.pos);
                    }
                    target = items.size() + hidden.size();
                    std::string name = to_string(bound);
                    hidden.push_back(SelectOutput{std::move(bound), std::move(name)});
                }
            }
            const std::size_t index = *target;
            const SelectOutput& source = index < items.size() ? items[index] : hidden[index - items.size()];
            keys.push_back(SortKey{make(BoundColumnRef{static_cast<std::uint32_t>(index), source.name},
                                        source.expr.type, source.expr.nullable, item.expr.pos),
                                   item.order});
        }

        if (aggregating) {
            std::vector<OutputColumn> columns;
            for (const BoundExpr& group : grouping.groups) {
                columns.push_back(OutputColumn{std::nullopt, to_string(group), group.type, group.nullable});
            }
            for (const BoundExpr& aggregate : grouping.aggregates) {
                columns.push_back(OutputColumn{std::nullopt, to_string(aggregate), aggregate.type, aggregate.nullable});
            }
            plan = LogicalPlan{LogicalAggregate{std::move(plan), std::move(grouping.groups), std::move(grouping.aggregates)},
                               std::move(columns)};
            if (having) {
                std::vector<OutputColumn> same = plan.columns;
                plan = LogicalPlan{LogicalFilter{std::move(plan), std::move(*having)}, std::move(same)};
            }
        }

        const std::size_t visible = items.size();
        LogicalProject project{std::move(plan), {}};
        std::vector<OutputColumn> columns;
        for (std::vector<SelectOutput>* list : {&items, &hidden}) {
            for (SelectOutput& item : *list) {
                columns.push_back(OutputColumn{std::nullopt, item.name, item.expr.type, item.expr.nullable});
                project.exprs.push_back(std::move(item.expr));
            }
        }
        plan = LogicalPlan{std::move(project), columns};
        if (select.distinct) {
            plan = LogicalPlan{LogicalDistinct{std::move(plan)}, columns};
        }
        if (!keys.empty()) {
            plan = LogicalPlan{LogicalSort{std::move(plan), std::move(keys)}, columns};
        }
        if (select.limit || select.offset) {
            LogicalLimit limit{std::move(plan), std::nullopt, std::nullopt};
            if (select.limit) {
                limit.limit = bind_limit(*select.limit, "LIMIT");
            }
            if (select.offset) {
                limit.offset = bind_limit(*select.offset, "OFFSET");
            }
            plan = LogicalPlan{std::move(limit), columns};
        }
        if (!hidden.empty()) {
            LogicalProject strip{std::move(plan), {}};
            columns.resize(visible);
            for (std::uint32_t i = 0; i < visible; ++i) {
                strip.exprs.push_back(make(BoundColumnRef{i, columns[i].name}, columns[i].type, columns[i].nullable, {}));
            }
            plan = LogicalPlan{std::move(strip), std::move(columns)};
        }
        return plan;
    }

    BoundExpr bind_limit(const Expr& e, std::string_view clause) {
        ExprContext ctx{nullptr, clause, false, false};
        BoundExpr bound = require_integer(bind_expr(e, ctx), clause);
        if (const auto* c = std::get_if<BoundConstant>(&bound.node)) {
            const auto* value = std::get_if<std::int64_t>(&c->value);
            if (value == nullptr || *value < 0) {
                fail(SqlErrc::invalid_value, std::string(clause) + " must be a non-negative integer", e.pos);
            }
        } else if (!bound.is<BoundParameter>()) {
            fail(SqlErrc::unsupported, std::string(clause) + " must be a constant or a parameter", e.pos);
        }
        return bound;
    }

    LogicalPlan bind(const SelectStmt& select) { return bind_select(select, nullptr); }

    // -----------------------------------------------------------------------------------------
    // CREATE TABLE
    // -----------------------------------------------------------------------------------------

    /// DEFAULT: a column-free, parameter-free, subquery-free expression of the column's type.
    BoundExpr bind_default(const Expr& e, const ColumnSchema& column) {
        ExprContext ctx{nullptr, "DEFAULT expressions", false, false, false};
        BoundExpr bound = bind_expr(e, ctx);
        return coerce(std::move(bound), column.type, CastMode::assignment, "DEFAULT for column " + quoted(column.name));
    }

    static Scope table_scope(const TableSchema& table) {
        Scope scope;
        scope.qualifiers.push_back(table.name);
        for (const ColumnSchema& column : table.columns) {
            scope.columns.push_back(ScopeColumn{table.name, column.name, column.type, column.nullable, false});
        }
        return scope;
    }

    BoundExpr bind_check(const Expr& e, const Scope& scope) {
        ExprContext ctx{&scope, "CHECK constraints", false, false, false};
        return require_boolean(bind_expr(e, ctx), "CHECK");
    }

    std::vector<std::uint32_t> resolve_columns(const TableSchema& table, const std::vector<std::string>& names,
                                               std::string_view what) {
        std::vector<std::uint32_t> indexes;
        for (const std::string& name : names) {
            const auto index = table.find_column(name);
            if (!index) {
                fail(SqlErrc::unknown_column,
                     "column " + quoted(name) + " named in " + std::string(what) + " does not exist");
            }
            if (std::find(indexes.begin(), indexes.end(), *index) != indexes.end()) {
                fail(SqlErrc::duplicate_column, "column " + quoted(name) + " appears twice in " + std::string(what));
            }
            indexes.push_back(*index);
        }
        return indexes;
    }

    static void set_primary_key(TableSchema& schema, KeySchema key) {
        if (schema.primary_key) {
            fail(SqlErrc::invalid_constraint,
                 "multiple primary keys for table " + quoted(schema.name) + " are not allowed");
        }
        schema.primary_key = std::move(key);
    }

    struct PendingForeignKey {
        std::optional<std::string> name;
        std::vector<std::uint32_t> columns;
        std::string table;
        std::vector<std::string> referenced;
    };

    void bind_foreign_key(TableSchema& schema, const PendingForeignKey& pending) {
        const bool self = pending.table == schema.name;
        std::shared_ptr<const TableSchema> other;
        if (!self) {
            other = table_or_fail(pending.table);
        }
        const TableSchema& target = self ? schema : *other;
        std::vector<std::uint32_t> referenced;
        if (pending.referenced.empty()) {
            if (!target.primary_key) {
                fail(SqlErrc::invalid_constraint,
                     "there is no primary key for referenced table " + quoted(target.name));
            }
            referenced = target.primary_key->columns;
        } else {
            referenced = resolve_columns(target, pending.referenced, "REFERENCES");
        }
        if (referenced.size() != pending.columns.size()) {
            fail(SqlErrc::arity_mismatch, "number of referencing and referenced columns for foreign key disagree");
        }
        const auto matches = [&](const KeySchema& key) {
            return key.columns.size() == referenced.size() &&
                   std::is_permutation(key.columns.begin(), key.columns.end(), referenced.begin());
        };
        const bool keyed = (target.primary_key && matches(*target.primary_key)) ||
                           std::any_of(target.unique_keys.begin(), target.unique_keys.end(), matches);
        if (!keyed) {
            fail(SqlErrc::invalid_constraint, "there is no unique constraint matching given keys for referenced table " +
                                                  quoted(target.name));
        }
        for (std::size_t i = 0; i < referenced.size(); ++i) {
            const ColumnSchema& from = schema.columns[pending.columns[i]];
            const ColumnSchema& to = target.columns[referenced[i]];
            if (!same_family(from.type.id, to.type.id)) {
                fail(SqlErrc::type_mismatch, "foreign key column " + quoted(from.name) + " of type " +
                                                 to_string(from.type) + " is incompatible with referenced column " +
                                                 quoted(to.name) + " of type " + to_string(to.type));
            }
        }
        schema.foreign_keys.push_back(
            ForeignKeySchema{pending.name, pending.columns, self ? kSelfReference : target.id, std::move(referenced)});
    }

    LogicalPlan bind(const CreateTableStmt& create) {
        if (catalog_.find_table(create.name) && !create.if_not_exists) {
            fail(SqlErrc::duplicate_table, "table " + quoted(create.name) + " already exists");
        }
        TableSchema schema;
        schema.name = create.name;
        std::vector<std::pair<std::optional<std::string>, Expr>> checks;
        std::vector<PendingForeignKey> foreign_keys;

        for (const ColumnDef& def : create.columns) {
            if (schema.find_column(def.name)) {
                fail(SqlErrc::duplicate_column, "column " + quoted(def.name) + " specified more than once");
            }
            SqlResult<LogicalType> type = logical_type_from(def.type);
            if (!type) {
                fail(type.error().code, "column " + quoted(def.name) + ": " + type.error().message);
            }
            schema.columns.push_back(ColumnSchema{def.name, type.value(), true, std::nullopt});
        }
        for (std::uint32_t i = 0; i < create.columns.size(); ++i) {
            for (const ColumnConstraint& constraint : create.columns[i].constraints) {
                ColumnSchema& column = schema.columns[i];
                if (std::holds_alternative<NotNullConstraint>(constraint)) {
                    column.nullable = false;
                } else if (std::holds_alternative<PrimaryKeyConstraint>(constraint)) {
                    set_primary_key(schema, KeySchema{std::nullopt, {i}});
                } else if (std::holds_alternative<UniqueConstraint>(constraint)) {
                    schema.unique_keys.push_back(KeySchema{std::nullopt, {i}});
                } else if (const auto* def = std::get_if<DefaultConstraint>(&constraint)) {
                    if (column.default_value) {
                        fail(SqlErrc::invalid_constraint,
                             "multiple default values specified for column " + quoted(column.name));
                    }
                    (void)bind_default(def->value, column);
                    column.default_value = def->value;
                } else if (const auto* check = std::get_if<CheckConstraint>(&constraint)) {
                    checks.emplace_back(std::nullopt, check->condition);
                } else if (const auto* ref = std::get_if<ReferencesConstraint>(&constraint)) {
                    PendingForeignKey fk{std::nullopt, {i}, ref->table, {}};
                    if (ref->column) {
                        fk.referenced.push_back(*ref->column);
                    }
                    foreign_keys.push_back(std::move(fk));
                }
            }
        }
        std::set<std::string> constraint_names;
        for (const TableConstraint& constraint : create.constraints) {
            if (constraint.name && !constraint_names.insert(*constraint.name).second) {
                fail(SqlErrc::invalid_constraint, "constraint " + quoted(*constraint.name) + " is defined twice");
            }
            if (const auto* pk = std::get_if<TablePrimaryKey>(&constraint.node)) {
                set_primary_key(schema, KeySchema{constraint.name, resolve_columns(schema, pk->columns, "PRIMARY KEY")});
            } else if (const auto* unique = std::get_if<TableUnique>(&constraint.node)) {
                schema.unique_keys.push_back(
                    KeySchema{constraint.name, resolve_columns(schema, unique->columns, "UNIQUE")});
            } else if (const auto* check = std::get_if<TableCheck>(&constraint.node)) {
                checks.emplace_back(constraint.name, check->condition);
            } else {
                const auto& fk = std::get<TableForeignKey>(constraint.node);
                foreign_keys.push_back(PendingForeignKey{constraint.name, resolve_columns(schema, fk.columns, "FOREIGN KEY"),
                                                         fk.referenced_table, fk.referenced_columns});
            }
        }
        if (schema.primary_key) {
            for (const std::uint32_t column : schema.primary_key->columns) {
                schema.columns[column].nullable = false;
            }
        }
        const Scope scope = table_scope(schema);
        for (auto& [name, condition] : checks) {
            (void)bind_check(condition, scope);
            schema.checks.push_back(CheckSchema{std::move(name), std::move(condition)});
        }
        for (const PendingForeignKey& fk : foreign_keys) {
            bind_foreign_key(schema, fk);
        }
        return LogicalPlan{LogicalCreateTable{std::move(schema), create.if_not_exists}, {}};
    }

    [[noreturn]] LogicalPlan bind(const TransactionStmt&) {
        fail(SqlErrc::unsupported, "transaction control statements are executed by a session, not planned");
    }

    LogicalPlan bind(const CreateIndexStmt& create) {
        std::shared_ptr<const TableSchema> table = table_or_fail(create.table);
        if (catalog_.find_index_table(create.name) && !create.if_not_exists) {
            fail(SqlErrc::duplicate_table, "index " + quoted(create.name) + " already exists");
        }
        IndexSchema index{create.name, resolve_columns(*table, create.columns, "CREATE INDEX"), create.unique};
        return LogicalPlan{LogicalCreateIndex{std::move(table), std::move(index), create.if_not_exists}, {}};
    }

    // -----------------------------------------------------------------------------------------
    // INSERT / UPDATE / DELETE
    // -----------------------------------------------------------------------------------------

    static std::vector<OutputColumn> row_count_output() {
        return {OutputColumn{std::nullopt, "rows", LogicalType::of(TypeId::bigint), false}};
    }

    static void check_not_null(const BoundExpr& value, const ColumnSchema& column) {
        if (!column.nullable && value.is<BoundConstant>() && is_null(value.as<BoundConstant>().value)) {
            fail(SqlErrc::not_null_violation,
                 "null value in column " + quoted(column.name) + " violates not-null constraint", value.pos);
        }
    }

    /// The value an omitted column gets.
    BoundExpr omitted_value(const ColumnSchema& column) {
        if (column.default_value) {
            return bind_default(*column.default_value, column);
        }
        if (!column.nullable) {
            fail(SqlErrc::not_null_violation, "column " + quoted(column.name) +
                                                  " is NOT NULL and has no default, so it must be given a value");
        }
        return constant(NullValue{}, column.type, {});
    }

    BoundExpr assign(BoundExpr value, const ColumnSchema& column) {
        BoundExpr converted = coerce(std::move(value), column.type, CastMode::assignment, "column " + quoted(column.name));
        check_not_null(converted, column);
        return converted;
    }

    std::vector<BoundExpr> bind_checks(const TableSchema& table) {
        const Scope scope = table_scope(table);
        std::vector<BoundExpr> checks;
        for (const CheckSchema& check : table.checks) {
            checks.push_back(bind_check(check.condition, scope));
        }
        return checks;
    }

    LogicalPlan bind(const InsertStmt& insert) {
        std::shared_ptr<const TableSchema> table = table_or_fail(insert.table);
        std::vector<std::uint32_t> targets;
        if (insert.columns.empty()) {
            for (std::uint32_t i = 0; i < table->columns.size(); ++i) {
                targets.push_back(i);
            }
        } else {
            targets = resolve_columns(*table, insert.columns, "INSERT");
        }
        // position[c] = index of table column c among the supplied values.
        std::vector<std::optional<std::size_t>> position(table->columns.size());
        for (std::size_t k = 0; k < targets.size(); ++k) {
            position[targets[k]] = k;
        }
        std::vector<OutputColumn> row_columns;
        for (const ColumnSchema& column : table->columns) {
            row_columns.push_back(OutputColumn{std::nullopt, column.name, column.type, column.nullable});
        }

        LogicalPlan input;
        if (const auto* values = std::get_if<ValuesSource>(&insert.source)) {
            LogicalValues rows;
            for (const std::vector<Expr>& row : values->rows) {
                if (row.size() != targets.size()) {
                    fail(SqlErrc::arity_mismatch, "INSERT has " + std::to_string(row.size()) + " expressions but " +
                                                      std::to_string(targets.size()) + " target columns",
                         row.empty() ? SourcePos{} : row.front().pos);
                }
                ExprContext ctx{nullptr, "VALUES"};
                std::vector<BoundExpr> full;
                for (std::size_t c = 0; c < table->columns.size(); ++c) {
                    const ColumnSchema& column = table->columns[c];
                    full.push_back(position[c] ? assign(bind_expr(row[*position[c]], ctx), column) : omitted_value(column));
                }
                rows.rows.push_back(std::move(full));
            }
            input = LogicalPlan{std::move(rows), row_columns};
        } else {
            LogicalPlan source = bind_select(std::get<SelectStmt>(insert.source), nullptr);
            if (source.columns.size() != targets.size()) {
                fail(SqlErrc::arity_mismatch, "INSERT has " + std::to_string(source.columns.size()) +
                                                  " SELECT columns but " + std::to_string(targets.size()) +
                                                  " target columns");
            }
            std::vector<BoundExpr> exprs;
            for (std::size_t c = 0; c < table->columns.size(); ++c) {
                const ColumnSchema& column = table->columns[c];
                if (position[c]) {
                    const OutputColumn& from = source.columns[*position[c]];
                    exprs.push_back(assign(make(BoundColumnRef{static_cast<std::uint32_t>(*position[c]), from.name},
                                                from.type, from.nullable, {}),
                                           column));
                } else {
                    exprs.push_back(omitted_value(column));
                }
            }
            input = LogicalPlan{LogicalProject{std::move(source), std::move(exprs)}, row_columns};
        }
        std::vector<BoundExpr> checks = bind_checks(*table);
        return LogicalPlan{LogicalInsert{table, std::move(input), std::move(checks)}, row_count_output()};
    }

    LogicalPlan filtered_scan(const std::shared_ptr<const TableSchema>& table, const Scope& scope,
                              const std::optional<Expr>& where) {
        LogicalPlan plan{LogicalScan{table, table->name}, {}};
        for (const ColumnSchema& column : table->columns) {
            plan.columns.push_back(OutputColumn{table->name, column.name, column.type, column.nullable});
        }
        if (where) {
            ExprContext ctx{&scope, "WHERE"};
            BoundExpr predicate = require_boolean(bind_expr(*where, ctx), "WHERE");
            std::vector<OutputColumn> columns = plan.columns;
            plan = LogicalPlan{LogicalFilter{std::move(plan), std::move(predicate)}, std::move(columns)};
        }
        return plan;
    }

    LogicalPlan bind(const UpdateStmt& update) {
        std::shared_ptr<const TableSchema> table = table_or_fail(update.table);
        const Scope scope = table_scope(*table);
        LogicalPlan input = filtered_scan(table, scope, update.where);
        std::vector<BoundAssignment> assignments;
        std::set<std::uint32_t> assigned;
        for (const Assignment& assignment : update.assignments) {
            const auto column = table->find_column(assignment.column);
            if (!column) {
                fail(SqlErrc::unknown_column, "column " + quoted(assignment.column) + " of table " + quoted(table->name) +
                                                  " does not exist",
                     assignment.value.pos);
            }
            if (!assigned.insert(*column).second) {
                fail(SqlErrc::duplicate_column, "multiple assignments to column " + quoted(assignment.column),
                     assignment.value.pos);
            }
            ExprContext ctx{&scope, "UPDATE ... SET"};
            assignments.push_back(
                BoundAssignment{*column, assign(bind_expr(assignment.value, ctx), table->columns[*column])});
        }
        std::vector<BoundExpr> checks = bind_checks(*table);
        return LogicalPlan{LogicalUpdate{table, std::move(input), std::move(assignments), std::move(checks)},
                           row_count_output()};
    }

    LogicalPlan bind(const DeleteStmt& del) {
        std::shared_ptr<const TableSchema> table = table_or_fail(del.table);
        const Scope scope = table_scope(*table);
        LogicalPlan input = filtered_scan(table, scope, del.where);
        return LogicalPlan{LogicalDelete{table, std::move(input)}, row_count_output()};
    }

    const Catalog& catalog_;
    std::vector<LogicalType> parameters_;
    std::vector<SourcePos> parameter_pos_;
};

}  // namespace

SqlResult<BoundStatement> Binder::bind(const Statement& statement) const {
    try {
        BinderImpl impl(catalog_);
        return impl.bind_statement(statement);
    } catch (BindFailure& failure) {
        return std::move(failure.error);
    }
}

SqlResult<BoundStatement> plan_query(const Catalog& catalog, std::string_view sql) {
    SqlResult<Statement> statement = parse_statement(sql);
    if (!statement) {
        return statement.error();
    }
    return Binder(catalog).bind(statement.value());
}

}  // namespace blackbox::storage::sql
