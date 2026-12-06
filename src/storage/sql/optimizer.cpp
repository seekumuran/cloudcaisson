#include "blackbox/storage/sql/optimizer.hpp"

#include "plan_walk.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>

namespace blackbox::storage::sql {
namespace {

using detail::for_each_child;
using ColumnId = std::uint32_t;
using IdSet = std::set<ColumnId>;
using PositionMap = std::unordered_map<ColumnId, std::uint32_t>;

/// What the optimizer knows about one column id.
struct ColumnInfo {
    std::string name;
    LogicalType type;
    bool nullable{true};
    double base_rows{kDefaultRowCount};  ///< Rows of the relation that produced the column.
    double distinct{0.0};                ///< 0: unknown.
    double null_fraction{0.0};
    std::optional<Value> min;
    std::optional<Value> max;
    double width{8.0};
    bool unique{false};  ///< Sole column of a PRIMARY KEY / UNIQUE constraint.
};

enum class RelKind : std::uint8_t {
    scan,
    values,
    filter,
    project,
    join,
    aggregate,
    distinct,
    sort,
    limit,
    insert,
    update,
    delete_,
    ddl,
};

struct Rel;
using RelPtr = std::unique_ptr<Rel>;

/// Optimizer-internal plan node. Expressions reference column ids (BoundColumnRef::index).
struct Rel {
    RelKind kind{RelKind::values};
    std::vector<ColumnId> outputs;
    std::vector<RelPtr> children;

    // scan / DML
    std::shared_ptr<const TableSchema> table;
    std::string alias;
    std::vector<ColumnId> table_columns;  ///< scan: the id of each table column
    std::optional<TableStatistics> stats;
    bool for_update{false};

    std::vector<BoundExpr> predicates;  ///< scan filter / filter / join condition conjuncts
    std::vector<BoundExpr> exprs;       ///< project expressions / aggregate groups
    std::vector<BoundExpr> aggregates;
    std::vector<std::vector<BoundExpr>> rows;
    std::vector<SortKey> keys;
    std::optional<BoundExpr> limit;
    std::optional<BoundExpr> offset;
    JoinKind join_kind{JoinKind::inner};
    std::vector<BoundAssignment> assignments;
    std::vector<BoundExpr> checks;
    std::optional<LogicalPlan> ddl;

    double estimated_rows{0.0};
};

RelPtr make_rel(RelKind kind) {
    auto rel = std::make_unique<Rel>();
    rel->kind = kind;
    return rel;
}

// ---------------------------------------------------------------------------------------------
// Expression helpers
// ---------------------------------------------------------------------------------------------

BoundExpr bool_constant(std::optional<bool> value) {
    BoundExpr e;
    e.type = LogicalType::of(TypeId::boolean);
    e.nullable = !value.has_value();
    e.node = BoundConstant{value ? Value{*value} : Value{NullValue{}}};
    return e;
}

std::optional<std::optional<bool>> as_bool_constant(const BoundExpr& e) {
    const auto* c = std::get_if<BoundConstant>(&e.node);
    if (c == nullptr) {
        return std::nullopt;
    }
    if (is_null(c->value)) {
        return std::optional<bool>{};
    }
    if (const auto* b = std::get_if<bool>(&c->value)) {
        return std::optional<bool>{*b};
    }
    return std::nullopt;
}

bool is_comparison(BinaryOp op) noexcept {
    return op == BinaryOp::eq || op == BinaryOp::neq || op == BinaryOp::lt || op == BinaryOp::lt_eq ||
           op == BinaryOp::gt || op == BinaryOp::gt_eq;
}

BinaryOp flip(BinaryOp op) noexcept {
    switch (op) {
        case BinaryOp::lt: return BinaryOp::gt;
        case BinaryOp::lt_eq: return BinaryOp::gt_eq;
        case BinaryOp::gt: return BinaryOp::lt;
        case BinaryOp::gt_eq: return BinaryOp::lt_eq;
        default: return op;
    }
}

/// Constant folding with SQL three-valued logic. Does not look inside subquery plans.
BoundExpr simplify(BoundExpr e) {
    for_each_child(e, [](BoundExpr& child) { child = simplify(std::move(child)); });
    if (auto* logical = std::get_if<BoundLogical>(&e.node)) {
        const bool is_and = logical->op == LogicalOp::logical_and;
        std::vector<BoundExpr> kept;
        bool saw_null = false;
        for (BoundExpr& operand : logical->operands) {
            // Flatten nested operands of the same kind.
            if (auto* inner = std::get_if<BoundLogical>(&operand.node); inner && inner->op == logical->op) {
                for (BoundExpr& nested : inner->operands) {
                    kept.push_back(std::move(nested));
                }
                continue;
            }
            kept.push_back(std::move(operand));
        }
        std::vector<BoundExpr> operands;
        for (BoundExpr& operand : kept) {
            if (const auto constant = as_bool_constant(operand)) {
                if (!constant->has_value()) {
                    saw_null = true;
                    continue;
                }
                if (**constant == is_and) {
                    continue;  // TRUE in AND, FALSE in OR: neutral.
                }
                return bool_constant(!is_and);  // FALSE in AND, TRUE in OR: absorbing.
            }
            operands.push_back(std::move(operand));
        }
        if (operands.empty()) {
            return saw_null ? bool_constant(std::nullopt) : bool_constant(is_and);
        }
        if (saw_null) {
            operands.push_back(bool_constant(std::nullopt));
        }
        if (operands.size() == 1) {
            return std::move(operands[0]);
        }
        logical->operands = std::move(operands);
        return e;
    }
    if (auto* unary = std::get_if<BoundUnary>(&e.node); unary && unary->op == UnaryOp::logical_not) {
        if (const auto constant = as_bool_constant(*unary->operand)) {
            return bool_constant(constant->has_value() ? std::optional<bool>{!**constant} : std::nullopt);
        }
        return e;
    }
    if (auto* binary = std::get_if<BoundBinary>(&e.node); binary && is_comparison(binary->op)) {
        const auto* l = std::get_if<BoundConstant>(&binary->lhs->node);
        const auto* r = std::get_if<BoundConstant>(&binary->rhs->node);
        if (l != nullptr && r != nullptr) {
            if (is_null(l->value) || is_null(r->value)) {
                return bool_constant(std::nullopt);
            }
            if (const auto order = compare_values(l->value, r->value)) {
                switch (binary->op) {
                    case BinaryOp::eq: return bool_constant(*order == 0);
                    case BinaryOp::neq: return bool_constant(*order != 0);
                    case BinaryOp::lt: return bool_constant(*order < 0);
                    case BinaryOp::lt_eq: return bool_constant(*order <= 0);
                    case BinaryOp::gt: return bool_constant(*order > 0);
                    default: return bool_constant(*order >= 0);
                }
            }
        }
        return e;
    }
    if (auto* is_null_expr = std::get_if<BoundIsNull>(&e.node)) {
        if (const auto* c = std::get_if<BoundConstant>(&is_null_expr->operand->node)) {
            return bool_constant(is_null(c->value) != is_null_expr->negated);
        }
    }
    return e;
}

void split_conjuncts(BoundExpr e, std::vector<BoundExpr>& out) {
    if (auto* logical = std::get_if<BoundLogical>(&e.node); logical && logical->op == LogicalOp::logical_and) {
        for (BoundExpr& operand : logical->operands) {
            split_conjuncts(std::move(operand), out);
        }
        return;
    }
    out.push_back(std::move(e));
}

BoundExpr conjunction(std::vector<BoundExpr> conjuncts) {
    if (conjuncts.size() == 1) {
        return std::move(conjuncts[0]);
    }
    const bool nullable =
        std::any_of(conjuncts.begin(), conjuncts.end(), [](const BoundExpr& c) { return c.nullable; });
    BoundExpr e;
    e.type = LogicalType::of(TypeId::boolean);
    e.nullable = nullable;
    e.node = BoundLogical{LogicalOp::logical_and, std::move(conjuncts)};
    return e;
}

bool has_subquery(const BoundExpr& e) {
    if (e.is<BoundSubquery>()) {
        return true;
    }
    bool found = false;
    for_each_child(e, [&](const BoundExpr& child) { found = found || has_subquery(child); });
    return found;
}

// --- column-id references, including outer references from inside subqueries ---------------

void collect_outer_refs(const LogicalPlan& plan, std::uint32_t depth, IdSet& out);

void collect_outer_expr(const BoundExpr& e, std::uint32_t depth, IdSet& out) {
    if (const auto* outer = std::get_if<BoundOuterRef>(&e.node); outer && outer->depth == depth) {
        out.insert(outer->index);
    }
    if (const auto* subquery = std::get_if<BoundSubquery>(&e.node)) {
        collect_outer_refs(*subquery->plan, depth + 1, out);
    }
    for_each_child(e, [&](const BoundExpr& child) { collect_outer_expr(child, depth, out); });
}

void collect_outer_refs(const LogicalPlan& plan, std::uint32_t depth, IdSet& out) {
    detail::for_each_plan_expr(plan, [&](const BoundExpr& e) { collect_outer_expr(e, depth, out); });
    detail::for_each_plan_input(plan, [&](const LogicalPlan& input) { collect_outer_refs(input, depth, out); });
}

void collect_refs(const BoundExpr& e, IdSet& out) {
    if (const auto* column = std::get_if<BoundColumnRef>(&e.node)) {
        out.insert(column->index);
    }
    if (const auto* subquery = std::get_if<BoundSubquery>(&e.node)) {
        collect_outer_refs(*subquery->plan, 1, out);
    }
    for_each_child(e, [&](const BoundExpr& child) { collect_refs(child, out); });
}

IdSet refs(const BoundExpr& e) {
    IdSet out;
    collect_refs(e, out);
    return out;
}

bool subset(const IdSet& a, const IdSet& b) { return std::includes(b.begin(), b.end(), a.begin(), a.end()); }

bool intersects(const IdSet& a, const IdSet& b) {
    return std::any_of(a.begin(), a.end(), [&](ColumnId id) { return b.count(id) != 0; });
}

// --- positions -> ids (lowering) ------------------------------------------------------------

void outer_to_ids(LogicalPlan& plan, std::uint32_t depth, const std::vector<ColumnId>& layout);

void outer_expr_to_ids(BoundExpr& e, std::uint32_t depth, const std::vector<ColumnId>& layout) {
    if (auto* outer = std::get_if<BoundOuterRef>(&e.node); outer && outer->depth == depth) {
        outer->index = layout.at(outer->index);
    }
    if (auto* subquery = std::get_if<BoundSubquery>(&e.node)) {
        outer_to_ids(*subquery->plan, depth + 1, layout);
    }
    for_each_child(e, [&](BoundExpr& child) { outer_expr_to_ids(child, depth, layout); });
}

void outer_to_ids(LogicalPlan& plan, std::uint32_t depth, const std::vector<ColumnId>& layout) {
    detail::for_each_plan_expr(plan, [&](BoundExpr& e) { outer_expr_to_ids(e, depth, layout); });
    detail::for_each_plan_input(plan, [&](LogicalPlan& input) { outer_to_ids(input, depth, layout); });
}

/// Rewrites positions in `layout` into column ids, including the subqueries' outer references.
BoundExpr to_ids(BoundExpr e, const std::vector<ColumnId>& layout) {
    if (auto* column = std::get_if<BoundColumnRef>(&e.node)) {
        column->index = layout.at(column->index);
    }
    if (auto* subquery = std::get_if<BoundSubquery>(&e.node)) {
        outer_to_ids(*subquery->plan, 1, layout);
    }
    for_each_child(e, [&](BoundExpr& child) { child = to_ids(std::move(child), layout); });
    return e;
}

// --- physical plan traversal (for remapping outer references) -------------------------------

using detail::for_each_physical_expr;
using detail::for_each_physical_input;

std::uint32_t position_of(const PositionMap& positions, ColumnId id) {
    const auto it = positions.find(id);
    if (it == positions.end()) {
        throw std::logic_error("optimizer: column id " + std::to_string(id) + " is not available here");
    }
    return it->second;
}

void remap_outer_physical(PhysicalPlan& plan, std::uint32_t depth, const PositionMap& positions);

void remap_outer_expr(BoundExpr& e, std::uint32_t depth, const PositionMap& positions) {
    if (auto* outer = std::get_if<BoundOuterRef>(&e.node); outer && outer->depth == depth) {
        outer->index = position_of(positions, outer->index);
    }
    if (auto* subquery = std::get_if<BoundSubquery>(&e.node); subquery && subquery->physical) {
        PhysicalPlan copy = *subquery->physical;
        remap_outer_physical(copy, depth + 1, positions);
        subquery->physical = std::make_shared<const PhysicalPlan>(std::move(copy));
    }
    for_each_child(e, [&](BoundExpr& child) { remap_outer_expr(child, depth, positions); });
}

void remap_outer_physical(PhysicalPlan& plan, std::uint32_t depth, const PositionMap& positions) {
    for_each_physical_expr(plan, [&](BoundExpr& e) { remap_outer_expr(e, depth, positions); });
    for_each_physical_input(plan, [&](PhysicalPlan& input) { remap_outer_physical(input, depth, positions); });
}

PositionMap positions_of(const std::vector<ColumnId>& layout) {
    PositionMap positions;
    for (std::size_t i = 0; i < layout.size(); ++i) {
        positions.emplace(layout[i], static_cast<std::uint32_t>(i));
    }
    return positions;
}

// --- NULL rejection (for outer-join simplification) -----------------------------------------

/// True if `e` references `ids` and is NULL whenever a referenced column of `ids` is NULL.
bool null_if_null(const BoundExpr& e, const IdSet& ids) {
    if (const auto* column = std::get_if<BoundColumnRef>(&e.node)) {
        return ids.count(column->index) != 0;
    }
    if (const auto* binary = std::get_if<BoundBinary>(&e.node)) {
        return null_if_null(*binary->lhs, ids) || null_if_null(*binary->rhs, ids);
    }
    if (const auto* unary = std::get_if<BoundUnary>(&e.node)) {
        return null_if_null(*unary->operand, ids);
    }
    if (const auto* cast = std::get_if<BoundCast>(&e.node)) {
        return null_if_null(*cast->operand, ids);
    }
    if (const auto* like = std::get_if<BoundLike>(&e.node)) {
        return null_if_null(*like->operand, ids) || null_if_null(*like->pattern, ids);
    }
    if (const auto* between = std::get_if<BoundBetween>(&e.node)) {
        return null_if_null(*between->operand, ids);
    }
    if (const auto* in = std::get_if<BoundInList>(&e.node)) {
        return null_if_null(*in->operand, ids);
    }
    if (const auto* function = std::get_if<BoundFunction>(&e.node)) {
        if (function->function == ScalarFunction::coalesce || function->function == ScalarFunction::nullif ||
            function->function == ScalarFunction::now) {
            return false;
        }
        return std::any_of(function->args.begin(), function->args.end(),
                           [&](const BoundExpr& arg) { return null_if_null(arg, ids); });
    }
    return false;
}

/// True if a WHERE conjunct can never be TRUE when the columns `ids` are all NULL.
bool rejects_nulls(const BoundExpr& e, const IdSet& ids) {
    if (const auto* logical = std::get_if<BoundLogical>(&e.node)) {
        if (logical->op == LogicalOp::logical_and) {
            return std::any_of(logical->operands.begin(), logical->operands.end(),
                               [&](const BoundExpr& o) { return rejects_nulls(o, ids); });
        }
        return std::all_of(logical->operands.begin(), logical->operands.end(),
                           [&](const BoundExpr& o) { return rejects_nulls(o, ids); });
    }
    if (const auto* is_null_expr = std::get_if<BoundIsNull>(&e.node)) {
        return is_null_expr->negated && null_if_null(*is_null_expr->operand, ids);
    }
    return null_if_null(e, ids);
}

/// Replaces references to ids in `definitions` by their defining expressions.
BoundExpr substitute(BoundExpr e, const std::map<ColumnId, const BoundExpr*>& definitions) {
    if (const auto* column = std::get_if<BoundColumnRef>(&e.node)) {
        const auto it = definitions.find(column->index);
        if (it != definitions.end()) {
            BoundExpr replacement = *it->second;
            replacement.pos = e.pos;
            return replacement;
        }
        return e;
    }
    for_each_child(e, [&](BoundExpr& child) { child = substitute(std::move(child), definitions); });
    return e;
}

/// Strips implicit integer-widening casts (SMALLINT -> INTEGER -> BIGINT) around a column.
const BoundExpr& strip_widening(const BoundExpr& e) {
    const BoundExpr* current = &e;
    while (const auto* cast = std::get_if<BoundCast>(&current->node)) {
        if (!cast->implicit || !is_integer(cast->operand->type.id) || !is_integer(current->type.id)) {
            break;
        }
        current = &*cast->operand;
    }
    return *current;
}

std::optional<ColumnId> column_of(const BoundExpr& e) {
    if (const auto* column = std::get_if<BoundColumnRef>(&strip_widening(e).node)) {
        return column->index;
    }
    return std::nullopt;
}

double type_width(const LogicalType& type) {
    switch (type.id) {
        case TypeId::boolean: return 1.0;
        case TypeId::smallint: return 2.0;
        case TypeId::integer:
        case TypeId::real:
        case TypeId::date: return 4.0;
        case TypeId::char_: return static_cast<double>(std::max<std::uint32_t>(type.length, 1));
        case TypeId::varchar: return type.length == 0 ? 32.0 : std::min(32.0, static_cast<double>(type.length));
        case TypeId::text: return 32.0;
        case TypeId::blob: return 64.0;
        default: return 8.0;
    }
}

// ---------------------------------------------------------------------------------------------
// The optimizer
// ---------------------------------------------------------------------------------------------

struct Emitted {
    PhysicalPlan plan;
    std::vector<ColumnId> layout;  ///< Column id of each output position.
};

class OptimizerImpl {
public:
    OptimizerImpl(const StatisticsCatalog* statistics, const OptimizerOptions& options)
        : statistics_(statistics), options_(options), cost_(options.cost) {}

    PhysicalPlan optimize(const LogicalPlan& logical) {
        RelPtr rel = lower(logical);
        if (options_.predicate_pushdown) {
            rel = push(std::move(rel), {});
        }
        if (options_.join_reordering) {
            rel = reorder(std::move(rel));
        }
        estimate(*rel);
        const IdSet required(rel->outputs.begin(), rel->outputs.end());
        Emitted emitted = emit(*rel, required);
        emitted = exact_layout(std::move(emitted), rel->outputs);
        if (emitted.plan.columns.size() == logical.columns.size()) {
            emitted.plan.columns = logical.columns;
        }
        return std::move(emitted.plan);
    }

private:
    // -----------------------------------------------------------------------------------------
    // Lowering: LogicalPlan -> Rel with column ids
    // -----------------------------------------------------------------------------------------

    ColumnId new_column(ColumnInfo info) {
        columns_.push_back(std::move(info));
        return static_cast<ColumnId>(columns_.size() - 1);
    }

    ColumnId new_column(const OutputColumn& column) {
        ColumnInfo info;
        info.name = column.name;
        info.type = column.type;
        info.nullable = column.nullable;
        info.width = type_width(column.type);
        return new_column(std::move(info));
    }

    std::vector<BoundExpr> lower_list(const std::vector<BoundExpr>& exprs, const std::vector<ColumnId>& layout) {
        std::vector<BoundExpr> out;
        out.reserve(exprs.size());
        for (const BoundExpr& e : exprs) {
            out.push_back(to_ids(e, layout));
        }
        return out;
    }

    void add_conjuncts(std::vector<BoundExpr>& out, const BoundExpr& e, const std::vector<ColumnId>& layout) {
        split_conjuncts(to_ids(e, layout), out);
    }

    static void mark_for_update(Rel& rel) {
        Rel* current = &rel;
        while (current->kind == RelKind::filter) {
            current = current->children[0].get();
        }
        if (current->kind == RelKind::scan) {
            current->for_update = true;
        }
    }

    RelPtr lower(const LogicalPlan& plan) {
        return std::visit([&](const auto& node) { return lower_node(node, plan); }, plan.node);
    }

    RelPtr lower_node(const LogicalScan& scan, const LogicalPlan&) {
        RelPtr rel = make_rel(RelKind::scan);
        rel->table = scan.table;
        rel->alias = scan.alias;
        if (statistics_ != nullptr) {
            rel->stats = statistics_->get(scan.table->id);
        }
        const double rows = rel->stats ? rel->stats->row_count : kDefaultRowCount;
        const TableSchema& table = *scan.table;
        for (std::size_t i = 0; i < table.columns.size(); ++i) {
            const ColumnSchema& column = table.columns[i];
            ColumnInfo info;
            info.name = column.name;
            info.type = column.type;
            info.nullable = column.nullable;
            info.base_rows = rows;
            info.width = type_width(column.type);
            const auto single = [&](const KeySchema& key) { return key.columns.size() == 1 && key.columns[0] == i; };
            info.unique = (table.primary_key && single(*table.primary_key)) ||
                          std::any_of(table.unique_keys.begin(), table.unique_keys.end(), single);
            if (rel->stats && i < rel->stats->columns.size()) {
                const ColumnStatistics& stats = rel->stats->columns[i];
                info.distinct = stats.distinct_count;
                info.null_fraction = stats.null_fraction;
                info.min = stats.min;
                info.max = stats.max;
                if (stats.average_width > 0.0) {
                    info.width = stats.average_width;
                }
            }
            rel->table_columns.push_back(new_column(std::move(info)));
        }
        rel->outputs = rel->table_columns;
        return rel;
    }

    RelPtr lower_node(const LogicalValues& values, const LogicalPlan& plan) {
        RelPtr rel = make_rel(RelKind::values);
        for (const OutputColumn& column : plan.columns) {
            rel->outputs.push_back(new_column(column));
        }
        for (const std::vector<BoundExpr>& row : values.rows) {
            rel->rows.push_back(lower_list(row, {}));
        }
        for (const ColumnId id : rel->outputs) {
            columns_[id].base_rows = static_cast<double>(values.rows.size());
        }
        return rel;
    }

    RelPtr lower_node(const LogicalFilter& filter, const LogicalPlan&) {
        RelPtr child = lower(*filter.input);
        RelPtr rel = make_rel(RelKind::filter);
        add_conjuncts(rel->predicates, filter.predicate, child->outputs);
        rel->outputs = child->outputs;
        rel->children.push_back(std::move(child));
        return rel;
    }

    RelPtr lower_node(const LogicalProject& project, const LogicalPlan& plan) {
        RelPtr child = lower(*project.input);
        RelPtr rel = make_rel(RelKind::project);
        rel->exprs = lower_list(project.exprs, child->outputs);
        for (std::size_t i = 0; i < rel->exprs.size(); ++i) {
            const BoundExpr& e = rel->exprs[i];
            // A plain column passes through under its own id.
            if (const auto* column = std::get_if<BoundColumnRef>(&e.node); column && e.type == columns_[column->index].type) {
                rel->outputs.push_back(column->index);
            } else {
                rel->outputs.push_back(new_column(plan.columns[i]));
            }
        }
        rel->children.push_back(std::move(child));
        return rel;
    }

    RelPtr lower_node(const LogicalJoin& join, const LogicalPlan&) {
        RelPtr left = lower(*join.left);
        RelPtr right = lower(*join.right);
        RelPtr rel = make_rel(RelKind::join);
        std::vector<ColumnId> layout = left->outputs;
        layout.insert(layout.end(), right->outputs.begin(), right->outputs.end());
        if (join.condition) {
            add_conjuncts(rel->predicates, *join.condition, layout);
        }
        rel->join_kind = join.kind;
        // Outputs keep the logical (left ++ right) order: the parent was bound against it.
        rel->outputs = layout;
        if (join.kind == JoinKind::right) {
            // a RIGHT JOIN b  ==  b LEFT JOIN a
            std::swap(left, right);
            rel->join_kind = JoinKind::left;
        }
        rel->children.push_back(std::move(left));
        rel->children.push_back(std::move(right));
        return rel;
    }

    RelPtr lower_node(const LogicalAggregate& aggregate, const LogicalPlan& plan) {
        RelPtr child = lower(*aggregate.input);
        RelPtr rel = make_rel(RelKind::aggregate);
        rel->exprs = lower_list(aggregate.groups, child->outputs);
        rel->aggregates = lower_list(aggregate.aggregates, child->outputs);
        for (const OutputColumn& column : plan.columns) {
            rel->outputs.push_back(new_column(column));
        }
        rel->children.push_back(std::move(child));
        return rel;
    }

    RelPtr lower_node(const LogicalDistinct& distinct, const LogicalPlan&) {
        RelPtr child = lower(*distinct.input);
        RelPtr rel = make_rel(RelKind::distinct);
        rel->outputs = child->outputs;
        rel->children.push_back(std::move(child));
        return rel;
    }

    RelPtr lower_node(const LogicalSort& sort, const LogicalPlan&) {
        RelPtr child = lower(*sort.input);
        RelPtr rel = make_rel(RelKind::sort);
        for (const SortKey& key : sort.keys) {
            rel->keys.push_back(SortKey{to_ids(key.expr, child->outputs), key.order});
        }
        rel->outputs = child->outputs;
        rel->children.push_back(std::move(child));
        return rel;
    }

    RelPtr lower_node(const LogicalLimit& limit, const LogicalPlan&) {
        RelPtr child = lower(*limit.input);
        RelPtr rel = make_rel(RelKind::limit);
        if (limit.limit) {
            rel->limit = to_ids(*limit.limit, {});
        }
        if (limit.offset) {
            rel->offset = to_ids(*limit.offset, {});
        }
        rel->outputs = child->outputs;
        rel->children.push_back(std::move(child));
        return rel;
    }

    RelPtr lower_node(const LogicalInsert& insert, const LogicalPlan& plan) {
        RelPtr child = lower(*insert.input);
        RelPtr rel = make_rel(RelKind::insert);
        rel->table = insert.table;
        rel->checks = lower_list(insert.checks, child->outputs);
        rel->outputs.push_back(new_column(plan.columns.at(0)));
        rel->children.push_back(std::move(child));
        return rel;
    }

    RelPtr lower_node(const LogicalUpdate& update, const LogicalPlan& plan) {
        RelPtr child = lower(*update.input);
        mark_for_update(*child);
        RelPtr rel = make_rel(RelKind::update);
        rel->table = update.table;
        for (const BoundAssignment& assignment : update.assignments) {
            rel->assignments.push_back(BoundAssignment{assignment.column, to_ids(assignment.value, child->outputs)});
        }
        rel->checks = lower_list(update.checks, child->outputs);
        rel->outputs.push_back(new_column(plan.columns.at(0)));
        rel->children.push_back(std::move(child));
        return rel;
    }

    RelPtr lower_node(const LogicalDelete& del, const LogicalPlan& plan) {
        RelPtr child = lower(*del.input);
        mark_for_update(*child);
        RelPtr rel = make_rel(RelKind::delete_);
        rel->table = del.table;
        rel->outputs.push_back(new_column(plan.columns.at(0)));
        rel->children.push_back(std::move(child));
        return rel;
    }

    RelPtr lower_node(const LogicalCreateTable&, const LogicalPlan& plan) {
        RelPtr rel = make_rel(RelKind::ddl);
        rel->ddl = plan;
        return rel;
    }

    RelPtr lower_node(const LogicalCreateIndex&, const LogicalPlan& plan) {
        RelPtr rel = make_rel(RelKind::ddl);
        rel->ddl = plan;
        return rel;
    }

    // -----------------------------------------------------------------------------------------
    // Rule-based rewrites: constant folding and predicate pushdown
    // -----------------------------------------------------------------------------------------

    /// An empty relation with the same output ids.
    static RelPtr empty_like(const Rel& rel) {
        RelPtr empty = make_rel(RelKind::values);
        empty->outputs = rel.outputs;
        return empty;
    }

    static RelPtr with_filter(RelPtr rel, std::vector<BoundExpr> predicates) {
        if (predicates.empty()) {
            return rel;
        }
        RelPtr filter = make_rel(RelKind::filter);
        filter->outputs = rel->outputs;
        filter->predicates = std::move(predicates);
        filter->children.push_back(std::move(rel));
        return filter;
    }

    /// Folds constants; returns false if some conjunct is constant FALSE or NULL (no row passes).
    static bool normalize(std::vector<BoundExpr>& predicates) {
        std::vector<BoundExpr> out;
        for (BoundExpr& predicate : predicates) {
            std::vector<BoundExpr> parts;
            split_conjuncts(simplify(std::move(predicate)), parts);
            for (BoundExpr& part : parts) {
                if (const auto constant = as_bool_constant(part)) {
                    if (constant->has_value() && **constant) {
                        continue;
                    }
                    return false;
                }
                out.push_back(std::move(part));
            }
        }
        predicates = std::move(out);
        return true;
    }

    static IdSet id_set(const std::vector<ColumnId>& ids) { return IdSet(ids.begin(), ids.end()); }

    /// Pushes `predicates` (over rel's outputs) as deep into `rel` as possible.
    RelPtr push(RelPtr rel, std::vector<BoundExpr> predicates) {
        if (!normalize(predicates)) {
            return empty_like(*rel);
        }
        switch (rel->kind) {
            case RelKind::filter: {
                for (BoundExpr& predicate : rel->predicates) {
                    predicates.push_back(std::move(predicate));
                }
                return push(std::move(rel->children[0]), std::move(predicates));
            }
            case RelKind::scan:
                for (BoundExpr& predicate : predicates) {
                    rel->predicates.push_back(std::move(predicate));
                }
                if (!normalize(rel->predicates)) {
                    return empty_like(*rel);
                }
                return rel;
            case RelKind::project: return push_through_project(std::move(rel), std::move(predicates));
            case RelKind::join: return push_into_join(std::move(rel), std::move(predicates));
            case RelKind::aggregate: return push_through_aggregate(std::move(rel), std::move(predicates));
            case RelKind::distinct:
            case RelKind::sort:
                rel->children[0] = push(std::move(rel->children[0]), std::move(predicates));
                return rel;
            case RelKind::limit:
            case RelKind::values:
            case RelKind::insert:
            case RelKind::update:
            case RelKind::delete_:
            case RelKind::ddl:
                for (RelPtr& child : rel->children) {
                    child = push(std::move(child), {});
                }
                return with_filter(std::move(rel), std::move(predicates));
        }
        return rel;
    }

    /// Moves predicates below an operator whose outputs are defined by `definitions` (computed
    /// outputs only). Predicates with subqueries that read a computed output stay above.
    RelPtr push_with_definitions(RelPtr rel, std::vector<BoundExpr> predicates,
                                 const std::map<ColumnId, const BoundExpr*>& definitions, bool allowed) {
        IdSet computed;
        for (const auto& [id, expr] : definitions) {
            computed.insert(id);
        }
        std::vector<BoundExpr> below;
        std::vector<BoundExpr> above;
        for (BoundExpr& predicate : predicates) {
            const IdSet used = refs(predicate);
            if (!allowed || (has_subquery(predicate) && intersects(used, computed))) {
                above.push_back(std::move(predicate));
            } else {
                below.push_back(substitute(std::move(predicate), definitions));
            }
        }
        rel->children[0] = push(std::move(rel->children[0]), std::move(below));
        return with_filter(std::move(rel), std::move(above));
    }

    RelPtr push_through_project(RelPtr rel, std::vector<BoundExpr> predicates) {
        std::map<ColumnId, const BoundExpr*> definitions;
        for (std::size_t i = 0; i < rel->exprs.size(); ++i) {
            const auto* column = std::get_if<BoundColumnRef>(&rel->exprs[i].node);
            if (column == nullptr || column->index != rel->outputs[i]) {
                definitions.emplace(rel->outputs[i], &rel->exprs[i]);
            }
        }
        return push_with_definitions(std::move(rel), std::move(predicates), definitions, true);
    }

    RelPtr push_through_aggregate(RelPtr rel, std::vector<BoundExpr> predicates) {
        // Only predicates over grouping keys move below, and only when there are groups (a global
        // aggregate returns one row even for empty input).
        std::map<ColumnId, const BoundExpr*> definitions;
        for (std::size_t i = 0; i < rel->exprs.size(); ++i) {
            definitions.emplace(rel->outputs[i], &rel->exprs[i]);
        }
        const IdSet group_ids(rel->outputs.begin(),
                              rel->outputs.begin() + static_cast<std::ptrdiff_t>(rel->exprs.size()));
        std::vector<BoundExpr> pushable;
        std::vector<BoundExpr> above;
        for (BoundExpr& predicate : predicates) {
            if (!rel->exprs.empty() && subset(refs(predicate), group_ids)) {
                pushable.push_back(std::move(predicate));
            } else {
                above.push_back(std::move(predicate));
            }
        }
        RelPtr pushed = push_with_definitions(std::move(rel), std::move(pushable), definitions, true);
        return with_filter(std::move(pushed), std::move(above));
    }

    RelPtr push_into_join(RelPtr rel, std::vector<BoundExpr> predicates) {
        const IdSet left = id_set(rel->children[0]->outputs);
        const IdSet right = id_set(rel->children[1]->outputs);
        std::vector<BoundExpr> to_left;
        std::vector<BoundExpr> to_right;
        std::vector<BoundExpr> above;

        if (rel->join_kind == JoinKind::left) {
            // A WHERE conjunct that rejects NULLs of the right side makes the LEFT JOIN inner.
            for (const BoundExpr& predicate : predicates) {
                if (rejects_nulls(predicate, right)) {
                    rel->join_kind = JoinKind::inner;
                    return push_into_join(std::move(rel), std::move(predicates));
                }
            }
        }

        switch (rel->join_kind) {
            case JoinKind::inner:
            case JoinKind::cross: {
                for (BoundExpr& predicate : rel->predicates) {
                    predicates.push_back(std::move(predicate));
                }
                rel->predicates.clear();
                if (!normalize(predicates)) {
                    return empty_like(*rel);
                }
                for (BoundExpr& predicate : predicates) {
                    const IdSet used = refs(predicate);
                    if (subset(used, left)) {
                        to_left.push_back(std::move(predicate));
                    } else if (subset(used, right)) {
                        to_right.push_back(std::move(predicate));
                    } else {
                        rel->predicates.push_back(std::move(predicate));
                    }
                }
                rel->join_kind = rel->predicates.empty() ? JoinKind::cross : JoinKind::inner;
                break;
            }
            case JoinKind::left: {
                for (BoundExpr& predicate : predicates) {
                    if (subset(refs(predicate), left)) {
                        to_left.push_back(std::move(predicate));
                    } else {
                        above.push_back(std::move(predicate));
                    }
                }
                std::vector<BoundExpr> conditions;
                for (BoundExpr& condition : rel->predicates) {
                    if (subset(refs(condition), right)) {
                        to_right.push_back(std::move(condition));  // filters the nullable side
                    } else {
                        conditions.push_back(std::move(condition));
                    }
                }
                rel->predicates = std::move(conditions);
                break;
            }
            default:  // FULL: nothing moves.
                above = std::move(predicates);
                break;
        }
        rel->children[0] = push(std::move(rel->children[0]), std::move(to_left));
        rel->children[1] = push(std::move(rel->children[1]), std::move(to_right));
        return with_filter(std::move(rel), std::move(above));
    }

    // -----------------------------------------------------------------------------------------
    // Cardinality and selectivity
    // -----------------------------------------------------------------------------------------

    double distinct_of(ColumnId id) const {
        const ColumnInfo& info = columns_[id];
        const double rows = std::max(info.base_rows, 1.0);
        if (info.distinct > 0.0) {
            return std::min(info.distinct, rows);
        }
        if (info.unique) {
            return rows;
        }
        return std::min(kDefaultDistinct, rows);
    }

    static std::optional<Value> constant_of(const BoundExpr& e) {
        if (const auto* c = std::get_if<BoundConstant>(&strip_widening(e).node)) {
            return c->value;
        }
        return std::nullopt;
    }

    /// Fraction of the column's non-NULL values below (or above) `value`, from min/max.
    std::optional<double> range_fraction(ColumnId id, const Value& value, bool below) const {
        const ColumnInfo& info = columns_[id];
        if (!info.min || !info.max) {
            return std::nullopt;
        }
        const auto lo = numeric_position(*info.min);
        const auto hi = numeric_position(*info.max);
        const auto at = numeric_position(value);
        if (!lo || !hi || !at) {
            return std::nullopt;
        }
        if (*hi <= *lo) {
            return (below ? *at > *lo : *at < *hi) ? 1.0 : 0.0;
        }
        const double fraction = std::clamp((*at - *lo) / (*hi - *lo), 0.0, 1.0);
        return below ? fraction : 1.0 - fraction;
    }

    double comparison_selectivity(BinaryOp op, ColumnId id, const BoundExpr& other) const {
        const ColumnInfo& info = columns_[id];
        const double present = 1.0 - info.null_fraction;
        const std::optional<Value> value = constant_of(other);
        if (op == BinaryOp::eq || op == BinaryOp::neq) {
            double equal = present / distinct_of(id);
            if (value && info.min && info.max) {
                const auto low = compare_values(*value, *info.min);
                const auto high = compare_values(*value, *info.max);
                if ((low && *low < 0) || (high && *high > 0)) {
                    equal = 0.0;  // Outside the column's range.
                }
            }
            return op == BinaryOp::eq ? equal : present - equal;
        }
        if (value) {
            const bool below = op == BinaryOp::lt || op == BinaryOp::lt_eq;
            if (const auto fraction = range_fraction(id, *value, below)) {
                return present * *fraction;
            }
        }
        return present * kDefaultRangeSelectivity;
    }

    double selectivity(const BoundExpr& e) const {
        if (const auto constant = as_bool_constant(e)) {
            return constant->has_value() && **constant ? 1.0 : 0.0;
        }
        if (const auto* logical = std::get_if<BoundLogical>(&e.node)) {
            double result = logical->op == LogicalOp::logical_and ? 1.0 : 0.0;
            for (const BoundExpr& operand : logical->operands) {
                const double s = selectivity(operand);
                result = logical->op == LogicalOp::logical_and ? result * s : result + s - result * s;
            }
            return result;
        }
        if (const auto* unary = std::get_if<BoundUnary>(&e.node); unary && unary->op == UnaryOp::logical_not) {
            return 1.0 - selectivity(*unary->operand);
        }
        if (const auto* binary = std::get_if<BoundBinary>(&e.node); binary && is_comparison(binary->op)) {
            const auto l = column_of(*binary->lhs);
            const auto r = column_of(*binary->rhs);
            if (l && r) {
                if (binary->op == BinaryOp::eq) {
                    return 1.0 / std::max(distinct_of(*l), distinct_of(*r));
                }
                return binary->op == BinaryOp::neq ? 1.0 - 1.0 / std::max(distinct_of(*l), distinct_of(*r))
                                                   : kDefaultRangeSelectivity;
            }
            if (l) {
                return comparison_selectivity(binary->op, *l, *binary->rhs);
            }
            if (r) {
                return comparison_selectivity(flip(binary->op), *r, *binary->lhs);
            }
            return binary->op == BinaryOp::eq ? 0.5 : kDefaultRangeSelectivity;
        }
        if (const auto* is_null_expr = std::get_if<BoundIsNull>(&e.node)) {
            double nulls = 0.01;
            if (const auto id = column_of(*is_null_expr->operand)) {
                nulls = columns_[*id].null_fraction;
            }
            return is_null_expr->negated ? 1.0 - nulls : nulls;
        }
        if (const auto* between = std::get_if<BoundBetween>(&e.node)) {
            double s = kDefaultRangeSelectivity * kDefaultRangeSelectivity;
            if (const auto id = column_of(*between->operand)) {
                const auto low = constant_of(*between->low);
                const auto high = constant_of(*between->high);
                if (low && high) {
                    const auto below_high = range_fraction(*id, *high, true);
                    const auto below_low = range_fraction(*id, *low, true);
                    if (below_high && below_low) {
                        s = std::max(0.0, *below_high - *below_low) * (1.0 - columns_[*id].null_fraction);
                    }
                }
            }
            return between->negated ? 1.0 - s : s;
        }
        if (const auto* in = std::get_if<BoundInList>(&e.node)) {
            double s = 0.5;
            if (const auto id = column_of(*in->operand)) {
                s = std::min(1.0, static_cast<double>(in->items.size()) * (1.0 - columns_[*id].null_fraction) /
                                      distinct_of(*id));
            }
            return in->negated ? 1.0 - s : s;
        }
        if (const auto* like = std::get_if<BoundLike>(&e.node)) {
            double s = 0.25;
            if (const auto pattern = constant_of(*like->pattern)) {
                if (const auto* text = std::get_if<std::string>(&*pattern)) {
                    const bool prefix = !text->empty() && text->front() != '%' && text->front() != '_';
                    const bool exact = text->find_first_of("%_") == std::string::npos;
                    s = exact ? 0.005 : (prefix ? 0.05 : 0.25);
                }
            }
            return like->negated ? 1.0 - s : s;
        }
        return 0.5;
    }

    double conjunct_selectivity(const std::vector<BoundExpr>& predicates) const {
        double s = 1.0;
        for (const BoundExpr& predicate : predicates) {
            s *= std::clamp(selectivity(predicate), 0.0, 1.0);
        }
        return s;
    }

    static double scan_base_rows(const Rel& rel) { return rel.stats ? rel.stats->row_count : kDefaultRowCount; }

    double group_count(const std::vector<BoundExpr>& groups, double input_rows) const {
        double groups_estimate = 1.0;
        for (const BoundExpr& group : groups) {
            const auto id = column_of(group);
            groups_estimate *= id ? distinct_of(*id) : std::min(kDefaultDistinct, std::max(input_rows, 1.0));
        }
        return std::min(groups_estimate, std::max(input_rows, 1.0));
    }

    double estimate(Rel& rel) {
        for (RelPtr& child : rel.children) {
            estimate(*child);
        }
        const auto child_rows = [&](std::size_t i) { return rel.children[i]->estimated_rows; };
        double rows = 0.0;
        switch (rel.kind) {
            case RelKind::scan: rows = scan_base_rows(rel) * conjunct_selectivity(rel.predicates); break;
            case RelKind::values: rows = static_cast<double>(rel.rows.size()); break;
            case RelKind::filter: rows = child_rows(0) * conjunct_selectivity(rel.predicates); break;
            case RelKind::project:
            case RelKind::sort:
            case RelKind::insert:
            case RelKind::update:
            case RelKind::delete_: rows = child_rows(0); break;
            case RelKind::distinct: {
                double distinct = 1.0;
                for (const ColumnId id : rel.outputs) {
                    distinct *= distinct_of(id);
                }
                rows = std::min(child_rows(0), distinct);
                break;
            }
            case RelKind::aggregate:
                rows = rel.exprs.empty() ? 1.0 : group_count(rel.exprs, child_rows(0));
                break;
            case RelKind::limit: {
                rows = child_rows(0);
                if (rel.limit) {
                    if (const auto value = constant_of(*rel.limit)) {
                        if (const auto* n = std::get_if<std::int64_t>(&*value)) {
                            rows = std::min(rows, static_cast<double>(*n));
                        }
                    }
                }
                break;
            }
            case RelKind::join: {
                const double inner = child_rows(0) * child_rows(1) * conjunct_selectivity(rel.predicates);
                switch (rel.join_kind) {
                    case JoinKind::left: rows = std::max(inner, child_rows(0)); break;
                    case JoinKind::full: rows = std::max({inner, child_rows(0), child_rows(1)}); break;
                    default: rows = inner; break;
                }
                break;
            }
            case RelKind::ddl: rows = 0.0; break;
        }
        rel.estimated_rows = std::max(rows, 0.0);
        return rel.estimated_rows;
    }

    // -----------------------------------------------------------------------------------------
    // Cost-based join reordering
    // -----------------------------------------------------------------------------------------

    static bool is_inner_join(const Rel& rel) {
        return rel.kind == RelKind::join && (rel.join_kind == JoinKind::inner || rel.join_kind == JoinKind::cross);
    }

    void gather(RelPtr rel, std::vector<RelPtr>& leaves, std::vector<BoundExpr>& conditions) {
        if (is_inner_join(*rel)) {
            for (BoundExpr& condition : rel->predicates) {
                conditions.push_back(std::move(condition));
            }
            gather(std::move(rel->children[0]), leaves, conditions);
            gather(std::move(rel->children[1]), leaves, conditions);
            return;
        }
        leaves.push_back(reorder(std::move(rel)));
    }

    RelPtr reorder(RelPtr rel) {
        if (!is_inner_join(*rel)) {
            for (RelPtr& child : rel->children) {
                child = reorder(std::move(child));
            }
            return rel;
        }
        std::vector<RelPtr> leaves;
        std::vector<BoundExpr> conditions;
        gather(std::move(rel), leaves, conditions);
        for (RelPtr& leaf : leaves) {
            estimate(*leaf);
        }
        if (leaves.size() > 64) {
            return left_deep(std::move(leaves), std::move(conditions));  // Beyond the bitmask width.
        }
        return order_joins(std::move(leaves), std::move(conditions));
    }

    /// Joins leaves in their original order, attaching each condition at the first join that
    /// has all its columns.
    RelPtr left_deep(std::vector<RelPtr> leaves, std::vector<BoundExpr> conditions) {
        std::vector<bool> placed(conditions.size(), false);
        RelPtr current = std::move(leaves[0]);
        IdSet available = id_set(current->outputs);
        for (std::size_t i = 1; i < leaves.size(); ++i) {
            RelPtr join = make_rel(RelKind::join);
            const IdSet right = id_set(leaves[i]->outputs);
            available.insert(right.begin(), right.end());
            for (std::size_t c = 0; c < conditions.size(); ++c) {
                if (!placed[c] && (subset(refs(conditions[c]), available) || i + 1 == leaves.size())) {
                    join->predicates.push_back(std::move(conditions[c]));
                    placed[c] = true;
                }
            }
            join->join_kind = join->predicates.empty() ? JoinKind::cross : JoinKind::inner;
            join->outputs = current->outputs;
            join->outputs.insert(join->outputs.end(), leaves[i]->outputs.begin(), leaves[i]->outputs.end());
            join->children.push_back(std::move(current));
            join->children.push_back(std::move(leaves[i]));
            estimate(*join);
            current = std::move(join);
        }
        return current;
    }

    struct JoinGraph {
        std::vector<double> leaf_rows;
        std::vector<std::uint64_t> condition_masks;
        std::vector<double> condition_selectivity;
    };

    static double subset_rows(const JoinGraph& graph, std::uint64_t set) {
        double rows = 1.0;
        for (std::size_t i = 0; i < graph.leaf_rows.size(); ++i) {
            if ((set >> i) & 1U) {
                rows *= std::max(graph.leaf_rows[i], 1.0);
            }
        }
        for (std::size_t c = 0; c < graph.condition_masks.size(); ++c) {
            const std::uint64_t mask = graph.condition_masks[c];
            if (mask != 0 && (mask & ~set) == 0) {
                rows *= graph.condition_selectivity[c];
            }
        }
        return rows;
    }

    static bool connected(const JoinGraph& graph, std::uint64_t a, std::uint64_t b) {
        return std::any_of(graph.condition_masks.begin(), graph.condition_masks.end(), [&](std::uint64_t mask) {
            return (mask & a) != 0 && (mask & b) != 0 && (mask & ~(a | b)) == 0;
        });
    }

    RelPtr order_joins(std::vector<RelPtr> leaves, std::vector<BoundExpr> conditions) {
        const std::size_t n = leaves.size();
        JoinGraph graph;
        std::vector<IdSet> leaf_ids;
        for (const RelPtr& leaf : leaves) {
            graph.leaf_rows.push_back(leaf->estimated_rows);
            leaf_ids.push_back(id_set(leaf->outputs));
        }
        for (const BoundExpr& condition : conditions) {
            const IdSet used = refs(condition);
            std::uint64_t mask = 0;
            for (std::size_t i = 0; i < n; ++i) {
                if (intersects(used, leaf_ids[i])) {
                    mask |= std::uint64_t{1} << i;
                }
            }
            graph.condition_masks.push_back(mask);
            graph.condition_selectivity.push_back(std::clamp(selectivity(condition), 0.0, 1.0));
        }

        // split[S] = the left part of S's best split (0 for single leaves).
        std::map<std::uint64_t, std::uint64_t> split;
        if (n <= std::min<std::size_t>(options_.exhaustive_join_limit, 16)) {
            const std::uint64_t full = (std::uint64_t{1} << n) - 1;
            std::vector<double> cost(full + 1, std::numeric_limits<double>::infinity());
            for (std::size_t i = 0; i < n; ++i) {
                cost[std::uint64_t{1} << i] = 0.0;
            }
            for (std::uint64_t set = 1; set <= full; ++set) {
                if (std::popcount(set) < 2) {
                    continue;
                }
                const double rows = subset_rows(graph, set);
                for (int pass = 0; pass < 2 && cost[set] == std::numeric_limits<double>::infinity(); ++pass) {
                    // Pass 0 avoids cross products; pass 1 allows them if the graph is disconnected.
                    for (std::uint64_t left = (set - 1) & set; left != 0; left = (left - 1) & set) {
                        const std::uint64_t right = set & ~left;
                        if (pass == 0 && !connected(graph, left, right)) {
                            continue;
                        }
                        const double candidate = cost[left] + cost[right] + rows;
                        if (candidate < cost[set]) {
                            cost[set] = candidate;
                            split[set] = left;
                        }
                    }
                }
            }
        } else {
            // Greedy: repeatedly join the pair of components with the smallest result,
            // preferring pairs connected by a condition.
            std::vector<std::uint64_t> components;
            for (std::size_t i = 0; i < n; ++i) {
                components.push_back(std::uint64_t{1} << i);
            }
            while (components.size() > 1) {
                std::size_t best_a = 0;
                std::size_t best_b = 1;
                double best = std::numeric_limits<double>::infinity();
                bool best_connected = false;
                for (std::size_t a = 0; a < components.size(); ++a) {
                    for (std::size_t b = a + 1; b < components.size(); ++b) {
                        const bool linked = connected(graph, components[a], components[b]);
                        const double rows = subset_rows(graph, components[a] | components[b]);
                        if ((linked && !best_connected) || (linked == best_connected && rows < best)) {
                            best = rows;
                            best_a = a;
                            best_b = b;
                            best_connected = linked;
                        }
                    }
                }
                const std::uint64_t merged = components[best_a] | components[best_b];
                split[merged] = components[best_a];
                components[best_a] = merged;
                components.erase(components.begin() + static_cast<std::ptrdiff_t>(best_b));
            }
        }

        std::vector<bool> placed(conditions.size(), false);
        const std::uint64_t full = n == 64 ? ~std::uint64_t{0} : (std::uint64_t{1} << n) - 1;
        return build_join(full, split, leaves, conditions, graph, placed, true);
    }

    RelPtr build_join(std::uint64_t set, const std::map<std::uint64_t, std::uint64_t>& split,
                      std::vector<RelPtr>& leaves, std::vector<BoundExpr>& conditions, const JoinGraph& graph,
                      std::vector<bool>& placed, bool root) {
        if (std::popcount(set) == 1) {
            return std::move(leaves[static_cast<std::size_t>(std::countr_zero(set))]);
        }
        const std::uint64_t left_set = split.at(set);
        const std::uint64_t right_set = set & ~left_set;
        RelPtr left = build_join(left_set, split, leaves, conditions, graph, placed, false);
        RelPtr right = build_join(right_set, split, leaves, conditions, graph, placed, false);
        RelPtr join = make_rel(RelKind::join);
        for (std::size_t c = 0; c < conditions.size(); ++c) {
            const std::uint64_t mask = graph.condition_masks[c];
            const bool fits = (mask & ~set) == 0 && (mask != 0 || root);
            if (!placed[c] && fits) {
                join->predicates.push_back(std::move(conditions[c]));
                placed[c] = true;
            }
        }
        join->join_kind = join->predicates.empty() ? JoinKind::cross : JoinKind::inner;
        join->outputs = left->outputs;
        join->outputs.insert(join->outputs.end(), right->outputs.begin(), right->outputs.end());
        join->children.push_back(std::move(left));
        join->children.push_back(std::move(right));
        estimate(*join);
        return join;
    }

    // -----------------------------------------------------------------------------------------
    // Emission: Rel -> PhysicalPlan with projection pruning and physical operator choice
    // -----------------------------------------------------------------------------------------

    std::vector<OutputColumn> describe(const std::vector<ColumnId>& layout) const {
        std::vector<OutputColumn> out;
        for (const ColumnId id : layout) {
            const ColumnInfo& info = columns_[id];
            out.push_back(OutputColumn{std::nullopt, info.name, info.type, info.nullable});
        }
        return out;
    }

    /// Converts an id-based expression into a positional one over `positions`, optimizing any
    /// subqueries it contains.
    BoundExpr to_positions(BoundExpr e, const PositionMap& positions) {
        if (auto* column = std::get_if<BoundColumnRef>(&e.node)) {
            column->index = position_of(positions, column->index);
        }
        if (auto* subquery = std::get_if<BoundSubquery>(&e.node)) {
            PhysicalPlan physical = optimize_subquery(*subquery->plan);
            remap_outer_physical(physical, 1, positions);
            subquery->physical = std::make_shared<const PhysicalPlan>(std::move(physical));
        }
        for_each_child(e, [&](BoundExpr& child) { child = to_positions(std::move(child), positions); });
        return e;
    }

    PhysicalPlan optimize_subquery(const LogicalPlan& subquery) {
        // Same pipeline; ids stay unique across the statement because columns_ is shared.
        RelPtr rel = lower(subquery);
        if (options_.predicate_pushdown) {
            rel = push(std::move(rel), {});
        }
        if (options_.join_reordering) {
            rel = reorder(std::move(rel));
        }
        estimate(*rel);
        Emitted emitted = emit(*rel, id_set(rel->outputs));
        emitted = exact_layout(std::move(emitted), rel->outputs);
        emitted.plan.columns = subquery.columns;
        return std::move(emitted.plan);
    }

    std::vector<BoundExpr> positions_list(const std::vector<BoundExpr>& exprs, const PositionMap& positions) {
        std::vector<BoundExpr> out;
        out.reserve(exprs.size());
        for (const BoundExpr& e : exprs) {
            out.push_back(to_positions(e, positions));
        }
        return out;
    }

    std::optional<BoundExpr> combined(const std::vector<BoundExpr>& predicates, const PositionMap& positions) {
        if (predicates.empty()) {
            return std::nullopt;
        }
        return to_positions(conjunction(predicates), positions);
    }

    /// Makes the layout exactly `ids` (in order), adding a projection if needed.
    Emitted exact_layout(Emitted emitted, const std::vector<ColumnId>& ids) {
        if (emitted.layout == ids) {
            return emitted;
        }
        const PositionMap positions = positions_of(emitted.layout);
        std::vector<BoundExpr> exprs;
        for (const ColumnId id : ids) {
            const ColumnInfo& info = columns_[id];
            BoundExpr e;
            e.node = BoundColumnRef{position_of(positions, id), info.name};
            e.type = info.type;
            e.nullable = info.nullable;
            exprs.push_back(std::move(e));
        }
        const double rows = emitted.plan.rows;
        const double cost = emitted.plan.cost + rows * static_cast<double>(exprs.size()) * cost_.cpu_operator;
        PhysicalPlan plan{PhysicalProject{std::move(emitted.plan), std::move(exprs)}, describe(ids), rows, cost};
        return Emitted{std::move(plan), ids};
    }

    IdSet prune(const IdSet& required, const std::vector<ColumnId>& available) const {
        if (!options_.projection_pruning) {
            return id_set(available);
        }
        IdSet kept;
        for (const ColumnId id : available) {
            if (required.count(id) != 0) {
                kept.insert(id);
            }
        }
        return kept;
    }

    Emitted emit(const Rel& rel, const IdSet& required) {
        switch (rel.kind) {
            case RelKind::scan: return emit_scan(rel, required);
            case RelKind::values: return emit_values(rel, required);
            case RelKind::filter: return emit_filter(rel, required);
            case RelKind::project: return emit_project(rel, required);
            case RelKind::join: return emit_join(rel, required);
            case RelKind::aggregate: return emit_aggregate(rel, required);
            case RelKind::distinct: return emit_distinct(rel);
            case RelKind::sort: return emit_sort(rel, required);
            case RelKind::limit: return emit_limit(rel, required);
            case RelKind::insert:
            case RelKind::update:
            case RelKind::delete_: return emit_dml(rel);
            case RelKind::ddl: return emit_ddl(rel);
        }
        throw std::logic_error("optimizer: unknown operator");
    }

    // --- scans and index selection ---

    struct AccessPath {
        double cost{0.0};
        double rows{0.0};
        std::optional<IndexRef> index;
        std::vector<std::size_t> equal;  ///< predicate indexes, one per leading index column
        std::optional<std::pair<std::size_t, bool>> lower;  ///< predicate index, from BETWEEN?
        std::optional<std::pair<std::size_t, bool>> upper;
        std::vector<std::size_t> residual;
    };

    enum class SargOp : std::uint8_t { eq, lower, upper, between };

    struct Sarg {
        SargOp op;
        bool inclusive;
        const BoundExpr* value;
        const BoundExpr* value2;  ///< BETWEEN upper bound.
    };

    /// Whether `predicate` constrains column `id` against a value independent of the scan.
    static std::optional<Sarg> sarg(const BoundExpr& predicate, ColumnId id, const IdSet& scan_ids) {
        const auto independent = [&](const BoundExpr& value) { return !intersects(refs(value), scan_ids); };
        if (const auto* binary = std::get_if<BoundBinary>(&predicate.node); binary && is_comparison(binary->op)) {
            BinaryOp op = binary->op;
            const BoundExpr* value = nullptr;
            if (column_of(*binary->lhs) == id && independent(*binary->rhs)) {
                value = &*binary->rhs;
            } else if (column_of(*binary->rhs) == id && independent(*binary->lhs)) {
                value = &*binary->lhs;
                op = flip(op);
            }
            if (value == nullptr || op == BinaryOp::neq) {
                return std::nullopt;
            }
            switch (op) {
                case BinaryOp::eq: return Sarg{SargOp::eq, true, value, nullptr};
                case BinaryOp::gt: return Sarg{SargOp::lower, false, value, nullptr};
                case BinaryOp::gt_eq: return Sarg{SargOp::lower, true, value, nullptr};
                case BinaryOp::lt: return Sarg{SargOp::upper, false, value, nullptr};
                default: return Sarg{SargOp::upper, true, value, nullptr};
            }
        }
        if (const auto* between = std::get_if<BoundBetween>(&predicate.node)) {
            if (!between->negated && column_of(*between->operand) == id && independent(*between->low) &&
                independent(*between->high)) {
                return Sarg{SargOp::between, true, &*between->low, &*between->high};
            }
        }
        return std::nullopt;
    }

    double scan_pages(const Rel& rel) const {
        double width = cost_.row_overhead;
        for (const ColumnId id : rel.table_columns) {
            width += columns_[id].width;
        }
        return std::max(1.0, std::ceil(scan_base_rows(rel) * width / cost_.page_size));
    }

    AccessPath sequential_path(const Rel& rel) const {
        AccessPath path;
        const double rows = scan_base_rows(rel);
        path.cost = scan_pages(rel) * cost_.sequential_page + rows * cost_.cpu_tuple +
                    rows * static_cast<double>(rel.predicates.size()) * cost_.cpu_operator;
        path.rows = rel.estimated_rows;
        for (std::size_t i = 0; i < rel.predicates.size(); ++i) {
            path.residual.push_back(i);
        }
        return path;
    }

    std::optional<AccessPath> index_path(const Rel& rel, const IndexRef& index) const {
        const IdSet scan_ids = id_set(rel.table_columns);
        std::vector<bool> used(rel.predicates.size(), false);
        AccessPath path;
        path.index = index;
        std::vector<std::size_t> matched;
        std::size_t k = 0;
        for (; k < index.columns.size(); ++k) {
            const ColumnId id = rel.table_columns[index.columns[k]];
            std::optional<std::size_t> found;
            for (std::size_t p = 0; p < rel.predicates.size() && !found; ++p) {
                const auto s = used[p] ? std::nullopt : sarg(rel.predicates[p], id, scan_ids);
                if (s && s->op == SargOp::eq) {
                    found = p;
                }
            }
            if (!found) {
                break;
            }
            used[*found] = true;
            path.equal.push_back(*found);
            matched.push_back(*found);
        }
        if (k < index.columns.size()) {
            const ColumnId id = rel.table_columns[index.columns[k]];
            for (std::size_t p = 0; p < rel.predicates.size(); ++p) {
                const auto s = used[p] ? std::nullopt : sarg(rel.predicates[p], id, scan_ids);
                if (!s || s->op == SargOp::eq) {
                    continue;
                }
                const bool takes_lower = (s->op == SargOp::lower || s->op == SargOp::between) && !path.lower;
                const bool takes_upper = (s->op == SargOp::upper || s->op == SargOp::between) && !path.upper;
                if (s->op == SargOp::between && !(takes_lower && takes_upper)) {
                    continue;
                }
                if (!takes_lower && !takes_upper) {
                    continue;
                }
                used[p] = true;
                matched.push_back(p);
                if (takes_lower) {
                    path.lower = std::pair<std::size_t, bool>{p, s->op == SargOp::between};
                }
                if (takes_upper) {
                    path.upper = std::pair<std::size_t, bool>{p, s->op == SargOp::between};
                }
            }
        }
        if (matched.empty()) {
            return std::nullopt;
        }
        for (std::size_t p = 0; p < rel.predicates.size(); ++p) {
            if (!used[p]) {
                path.residual.push_back(p);
            }
        }
        const double base = scan_base_rows(rel);
        double s = 1.0;
        for (const std::size_t p : matched) {
            s *= std::clamp(selectivity(rel.predicates[p]), 0.0, 1.0);
        }
        double fetched = base * s;
        if (index.unique && path.equal.size() == index.columns.size()) {
            fetched = std::min(fetched, 1.0);
        }
        const double pages = std::min(std::ceil(fetched), scan_pages(rel));
        path.cost = cost_.random_page * (1.0 + pages) + fetched * (cost_.cpu_index_tuple + cost_.cpu_tuple) +
                    fetched * static_cast<double>(path.residual.size()) * cost_.cpu_operator +
                    std::log2(base + 2.0) * cost_.cpu_operator;
        path.rows = std::min(rel.estimated_rows, fetched);
        return path;
    }

    Emitted emit_scan(const Rel& rel, const IdSet& required) {
        const TableSchema& table = *rel.table;
        IdSet needed = prune(required, rel.table_columns);
        if (rel.for_update && options_.projection_pruning && required.empty()) {
            needed.clear();
        }
        std::vector<std::uint32_t> columns;
        std::vector<ColumnId> layout;
        for (std::uint32_t i = 0; i < table.columns.size(); ++i) {
            if (needed.count(rel.table_columns[i]) != 0) {
                columns.push_back(i);
                layout.push_back(rel.table_columns[i]);
            }
        }
        const PositionMap row = positions_of(rel.table_columns);  // filters see the full table row

        AccessPath best = sequential_path(rel);
        if (options_.index_selection) {
            for (const IndexRef& index : table_indexes(table)) {
                if (auto path = index_path(rel, index); path && path->cost < best.cost) {
                    best = std::move(*path);
                }
            }
        }
        std::vector<BoundExpr> residual;
        for (const std::size_t p : best.residual) {
            residual.push_back(rel.predicates[p]);
        }
        std::optional<BoundExpr> filter = combined(residual, row);
        PhysicalPlan plan;
        plan.columns = describe(layout);
        for (OutputColumn& column : plan.columns) {
            column.qualifier = rel.alias;
        }
        plan.rows = rel.estimated_rows;
        plan.cost = best.cost;
        if (!best.index) {
            plan.node = PhysicalSeqScan{rel.table, rel.alias, std::move(columns), std::move(filter), rel.for_update};
            return Emitted{std::move(plan), std::move(layout)};
        }
        const IndexRef& index = *best.index;
        const IdSet scan_ids = id_set(rel.table_columns);
        PhysicalIndexScan scan{rel.table, rel.alias, index, {}, std::nullopt, std::nullopt,
                               std::move(columns), std::move(filter), rel.for_update};
        for (std::size_t k = 0; k < best.equal.size(); ++k) {
            const ColumnId id = rel.table_columns[index.columns[k]];
            const auto s = sarg(rel.predicates[best.equal[k]], id, scan_ids);
            scan.equal_keys.push_back(to_positions(*s->value, row));
        }
        const std::size_t k = best.equal.size();
        const auto bound = [&](const std::pair<std::size_t, bool>& which, bool lower) {
            const ColumnId id = rel.table_columns[index.columns[k]];
            const auto s = sarg(rel.predicates[which.first], id, scan_ids);
            const BoundExpr& value = s->op == SargOp::between ? (lower ? *s->value : *s->value2) : *s->value;
            return KeyBound{to_positions(value, row), s->inclusive};
        };
        if (best.lower) {
            scan.lower = bound(*best.lower, true);
        }
        if (best.upper) {
            scan.upper = bound(*best.upper, false);
        }
        plan.node = std::move(scan);
        return Emitted{std::move(plan), std::move(layout)};
    }

    Emitted emit_values(const Rel& rel, const IdSet& required) {
        std::vector<std::size_t> kept;
        std::vector<ColumnId> layout;
        for (std::size_t i = 0; i < rel.outputs.size(); ++i) {
            if (!options_.projection_pruning || required.count(rel.outputs[i]) != 0) {
                kept.push_back(i);
                layout.push_back(rel.outputs[i]);
            }
        }
        PhysicalValues values;
        const PositionMap none;
        for (const std::vector<BoundExpr>& row : rel.rows) {
            std::vector<BoundExpr> out;
            for (const std::size_t i : kept) {
                out.push_back(to_positions(row[i], none));
            }
            values.rows.push_back(std::move(out));
        }
        const double rows = static_cast<double>(rel.rows.size());
        PhysicalPlan plan{std::move(values), describe(layout), rows, rows * cost_.cpu_tuple};
        return Emitted{std::move(plan), std::move(layout)};
    }

    static void add_refs(IdSet& set, const std::vector<BoundExpr>& exprs) {
        for (const BoundExpr& e : exprs) {
            collect_refs(e, set);
        }
    }

    Emitted emit_filter(const Rel& rel, const IdSet& required) {
        IdSet child_required = required;
        add_refs(child_required, rel.predicates);
        Emitted child = emit(*rel.children[0], child_required);
        const PositionMap positions = positions_of(child.layout);
        BoundExpr predicate = to_positions(conjunction(rel.predicates), positions);
        const double cost = child.plan.cost + child.plan.rows * static_cast<double>(rel.predicates.size()) *
                                                  cost_.cpu_operator;
        std::vector<OutputColumn> columns = child.plan.columns;
        PhysicalPlan plan{PhysicalFilter{std::move(child.plan), std::move(predicate)}, std::move(columns),
                          rel.estimated_rows, cost};
        return Emitted{std::move(plan), std::move(child.layout)};
    }

    Emitted emit_project(const Rel& rel, const IdSet& required) {
        std::vector<std::size_t> kept;
        IdSet child_required;
        for (std::size_t i = 0; i < rel.exprs.size(); ++i) {
            if (!options_.projection_pruning || required.count(rel.outputs[i]) != 0) {
                kept.push_back(i);
                collect_refs(rel.exprs[i], child_required);
            }
        }
        Emitted child = emit(*rel.children[0], child_required);
        std::vector<ColumnId> layout;
        for (const std::size_t i : kept) {
            layout.push_back(rel.outputs[i]);
        }
        if (child.layout == layout) {
            return child;  // Identity projection.
        }
        const PositionMap positions = positions_of(child.layout);
        std::vector<BoundExpr> exprs;
        for (const std::size_t i : kept) {
            exprs.push_back(to_positions(rel.exprs[i], positions));
        }
        const double rows = child.plan.rows;
        const double cost = child.plan.cost + rows * static_cast<double>(exprs.size()) * cost_.cpu_operator;
        std::vector<OutputColumn> columns = describe(layout);
        PhysicalPlan plan{PhysicalProject{std::move(child.plan), std::move(exprs)}, std::move(columns), rows, cost};
        return Emitted{std::move(plan), std::move(layout)};
    }

    Emitted emit_join(const Rel& rel, const IdSet& required) {
        const Rel* left_rel = rel.children[0].get();
        const Rel* right_rel = rel.children[1].get();
        IdSet condition_refs;
        add_refs(condition_refs, rel.predicates);
        IdSet wanted = required;
        wanted.insert(condition_refs.begin(), condition_refs.end());

        // Equi-join keys: one side over the left input, the other over the right.
        const IdSet left_ids = id_set(left_rel->outputs);
        const IdSet right_ids = id_set(right_rel->outputs);
        struct KeyPair {
            const BoundExpr* left;
            const BoundExpr* right;
        };
        std::vector<KeyPair> keys;
        std::vector<BoundExpr> residual;
        for (const BoundExpr& condition : rel.predicates) {
            if (const auto* binary = std::get_if<BoundBinary>(&condition.node); binary && binary->op == BinaryOp::eq) {
                const IdSet l = refs(*binary->lhs);
                const IdSet r = refs(*binary->rhs);
                if (!l.empty() && !r.empty() && subset(l, left_ids) && subset(r, right_ids)) {
                    keys.push_back(KeyPair{&*binary->lhs, &*binary->rhs});
                    continue;
                }
                if (!l.empty() && !r.empty() && subset(l, right_ids) && subset(r, left_ids)) {
                    keys.push_back(KeyPair{&*binary->rhs, &*binary->lhs});
                    continue;
                }
            }
            residual.push_back(condition);
        }

        // For inner joins the hash table goes on the smaller side (the right input).
        bool swapped = false;
        if (rel.join_kind == JoinKind::inner || rel.join_kind == JoinKind::cross) {
            swapped = left_rel->estimated_rows < right_rel->estimated_rows;
        }
        if (swapped) {
            std::swap(left_rel, right_rel);
            for (KeyPair& key : keys) {
                std::swap(key.left, key.right);
            }
        }
        Emitted left = emit(*left_rel, prune(wanted, left_rel->outputs));
        Emitted right = emit(*right_rel, prune(wanted, right_rel->outputs));
        std::vector<ColumnId> layout = left.layout;
        layout.insert(layout.end(), right.layout.begin(), right.layout.end());
        const PositionMap both = positions_of(layout);

        const double l_rows = std::max(left.plan.rows, 1.0);
        const double r_rows = std::max(right.plan.rows, 1.0);
        const double out_rows = rel.estimated_rows;
        const double children_cost = left.plan.cost + right.plan.cost;
        const double conditions = static_cast<double>(std::max<std::size_t>(rel.predicates.size(), 1));
        const double nested_cost =
            children_cost + l_rows * r_rows * conditions * cost_.cpu_operator + out_rows * cost_.cpu_tuple;
        const double hash_cost = children_cost + r_rows * cost_.hash_build + l_rows * cost_.hash_probe +
                                 out_rows * static_cast<double>(residual.size()) * cost_.cpu_operator +
                                 out_rows * cost_.cpu_tuple;
        const JoinKind kind = rel.join_kind;
        std::vector<OutputColumn> columns = left.plan.columns;
        columns.insert(columns.end(), right.plan.columns.begin(), right.plan.columns.end());

        PhysicalPlan plan;
        if (options_.hash_joins && !keys.empty() && hash_cost <= nested_cost) {
            const PositionMap left_positions = positions_of(left.layout);
            const PositionMap right_positions = positions_of(right.layout);
            PhysicalHashJoin join{kind == JoinKind::cross ? JoinKind::inner : kind,
                                  std::move(left.plan),
                                  std::move(right.plan),
                                  {},
                                  {},
                                  combined(residual, both)};
            for (const KeyPair& key : keys) {
                join.left_keys.push_back(to_positions(*key.left, left_positions));
                join.right_keys.push_back(to_positions(*key.right, right_positions));
            }
            plan = PhysicalPlan{std::move(join), std::move(columns), out_rows, hash_cost};
        } else {
            plan = PhysicalPlan{PhysicalNestedLoopJoin{kind, std::move(left.plan), std::move(right.plan),
                                                       combined(rel.predicates, both)},
                                std::move(columns), out_rows, nested_cost};
        }
        return Emitted{std::move(plan), std::move(layout)};
    }

    Emitted emit_aggregate(const Rel& rel, const IdSet& required) {
        const std::size_t groups = rel.exprs.size();
        std::vector<std::size_t> kept;
        for (std::size_t j = 0; j < rel.aggregates.size(); ++j) {
            if (!options_.projection_pruning || required.count(rel.outputs[groups + j]) != 0) {
                kept.push_back(j);
            }
        }
        IdSet child_required;
        add_refs(child_required, rel.exprs);
        for (const std::size_t j : kept) {
            collect_refs(rel.aggregates[j], child_required);
        }
        Emitted child = emit(*rel.children[0], child_required);
        const PositionMap positions = positions_of(child.layout);
        PhysicalHashAggregate aggregate{{}, positions_list(rel.exprs, positions), {}};
        std::vector<ColumnId> layout(rel.outputs.begin(), rel.outputs.begin() + static_cast<std::ptrdiff_t>(groups));
        for (const std::size_t j : kept) {
            aggregate.aggregates.push_back(to_positions(rel.aggregates[j], positions));
            layout.push_back(rel.outputs[groups + j]);
        }
        const double cost = child.plan.cost + child.plan.rows * cost_.hash_build +
                            child.plan.rows * static_cast<double>(kept.size()) * cost_.cpu_operator +
                            rel.estimated_rows * cost_.cpu_tuple;
        aggregate.input = std::move(child.plan);
        PhysicalPlan plan{std::move(aggregate), describe(layout), rel.estimated_rows, cost};
        return Emitted{std::move(plan), std::move(layout)};
    }

    Emitted emit_distinct(const Rel& rel) {
        Emitted child = exact_layout(emit(*rel.children[0], id_set(rel.outputs)), rel.outputs);
        const double cost = child.plan.cost + child.plan.rows * cost_.hash_build;
        std::vector<OutputColumn> columns = child.plan.columns;
        PhysicalPlan plan{PhysicalHashDistinct{std::move(child.plan)}, std::move(columns), rel.estimated_rows, cost};
        return Emitted{std::move(plan), std::move(child.layout)};
    }

    std::vector<SortKey> sort_keys(const std::vector<SortKey>& keys, const PositionMap& positions) {
        std::vector<SortKey> out;
        for (const SortKey& key : keys) {
            out.push_back(SortKey{to_positions(key.expr, positions), key.order});
        }
        return out;
    }

    Emitted emit_sort(const Rel& rel, const IdSet& required) {
        IdSet child_required = required;
        for (const SortKey& key : rel.keys) {
            collect_refs(key.expr, child_required);
        }
        Emitted child = emit(*rel.children[0], child_required);
        const PositionMap positions = positions_of(child.layout);
        const double n = std::max(child.plan.rows, 1.0);
        const double cost = child.plan.cost + 2.0 * n * std::log2(n + 1.0) * cost_.cpu_operator;
        std::vector<OutputColumn> columns = child.plan.columns;
        std::vector<SortKey> keys = sort_keys(rel.keys, positions);
        PhysicalPlan plan{PhysicalSort{std::move(child.plan), std::move(keys)}, std::move(columns), rel.estimated_rows,
                          cost};
        return Emitted{std::move(plan), std::move(child.layout)};
    }

    Emitted emit_limit(const Rel& rel, const IdSet& required) {
        const PositionMap none;
        std::optional<BoundExpr> limit;
        std::optional<BoundExpr> offset;
        if (rel.limit) {
            limit = to_positions(*rel.limit, none);
        }
        if (rel.offset) {
            offset = to_positions(*rel.offset, none);
        }
        const Rel& input = *rel.children[0];
        if (input.kind == RelKind::sort && limit) {
            // Sort + Limit -> TopN.
            IdSet child_required = required;
            for (const SortKey& key : input.keys) {
                collect_refs(key.expr, child_required);
            }
            Emitted child = emit(*input.children[0], child_required);
            const PositionMap positions = positions_of(child.layout);
            const double n = std::max(child.plan.rows, 1.0);
            const double k = std::max(rel.estimated_rows, 1.0);
            const double cost = child.plan.cost + 2.0 * n * std::log2(k + 1.0) * cost_.cpu_operator;
            std::vector<OutputColumn> columns = child.plan.columns;
            std::vector<SortKey> keys = sort_keys(input.keys, positions);
            PhysicalPlan plan{PhysicalTopN{std::move(child.plan), std::move(keys), std::move(*limit), std::move(offset)},
                              std::move(columns), rel.estimated_rows, cost};
            return Emitted{std::move(plan), std::move(child.layout)};
        }
        Emitted child = emit(input, required);
        std::vector<OutputColumn> columns = child.plan.columns;
        const double cost = child.plan.cost;
        PhysicalPlan plan{PhysicalLimit{std::move(child.plan), std::move(limit), std::move(offset)},
                          std::move(columns), rel.estimated_rows, cost};
        return Emitted{std::move(plan), std::move(child.layout)};
    }

    Emitted emit_dml(const Rel& rel) {
        const Rel& input = *rel.children[0];
        IdSet child_required;
        if (rel.kind != RelKind::delete_ || !options_.projection_pruning) {
            child_required = id_set(input.outputs);
        }
        Emitted child = emit(input, child_required);
        if (rel.kind != RelKind::delete_) {
            child = exact_layout(std::move(child), input.outputs);  // full table rows, in order
        }
        const PositionMap positions = positions_of(child.layout);
        const double rows = child.plan.rows;
        const double cost = child.plan.cost + rows * (cost_.random_page + cost_.cpu_tuple);
        PhysicalPlan plan;
        plan.columns = describe(rel.outputs);
        plan.rows = 1.0;
        plan.cost = cost;
        if (rel.kind == RelKind::insert) {
            std::vector<BoundExpr> checks = positions_list(rel.checks, positions);
            plan.node = PhysicalInsert{rel.table, std::move(child.plan), std::move(checks)};
        } else if (rel.kind == RelKind::update) {
            std::vector<BoundAssignment> assignments;
            for (const BoundAssignment& assignment : rel.assignments) {
                assignments.push_back(BoundAssignment{assignment.column, to_positions(assignment.value, positions)});
            }
            std::vector<BoundExpr> checks = positions_list(rel.checks, positions);
            plan.node = PhysicalUpdate{rel.table, std::move(child.plan), std::move(assignments), std::move(checks)};
        } else {
            plan.node = PhysicalDelete{rel.table, std::move(child.plan)};
        }
        return Emitted{std::move(plan), rel.outputs};
    }

    static Emitted emit_ddl(const Rel& rel) {
        PhysicalPlan plan;
        if (const auto* create = std::get_if<LogicalCreateTable>(&rel.ddl->node)) {
            plan.node = PhysicalCreateTable{create->schema, create->if_not_exists};
        } else {
            const auto& index = std::get<LogicalCreateIndex>(rel.ddl->node);
            plan.node = PhysicalCreateIndex{index.table, index.index, index.if_not_exists};
        }
        return Emitted{std::move(plan), {}};
    }

    const StatisticsCatalog* statistics_;
    const OptimizerOptions& options_;
    const CostModel& cost_;
    std::vector<ColumnInfo> columns_;
};

}  // namespace

PhysicalPlan Optimizer::optimize(const LogicalPlan& plan) const {
    OptimizerImpl impl(statistics_, options_);
    return impl.optimize(plan);
}

}  // namespace blackbox::storage::sql
