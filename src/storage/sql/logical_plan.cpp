#include "blackbox/storage/sql/logical_plan.hpp"

#include <string>
#include <type_traits>

namespace blackbox::storage::sql {
namespace {

bool same_table(const std::shared_ptr<const TableSchema>& a, const std::shared_ptr<const TableSchema>& b) {
    return a == b || (a && b && *a == *b);
}

/// Renders expressions; collects subquery plans so explain() can print them under their operator.
class ExprPrinter {
public:
    std::vector<const BoundSubquery*>* subqueries{nullptr};

    std::string render(const BoundExpr& e) {
        if (const auto* cast = std::get_if<BoundCast>(&e.node)) {
            // The target type is the cast expression's own type.
            return "CAST(" + render(*cast->operand) + " AS " + to_string(e.type) + ")";
        }
        return std::visit([this](const auto& node) { return print(node); }, e.node);
    }

private:
    std::string list(const std::vector<BoundExpr>& exprs) {
        std::string out;
        for (std::size_t i = 0; i < exprs.size(); ++i) {
            if (i > 0) {
                out += ", ";
            }
            out += render(exprs[i]);
        }
        return out;
    }

    std::string subquery_label(const BoundSubquery& subquery) {
        if (subqueries == nullptr) {
            return "subquery";
        }
        subqueries->push_back(&subquery);
        return "subquery#" + std::to_string(subqueries->size());
    }

    std::string print(const BoundConstant& c) { return format_value(c.value); }
    std::string print(const BoundColumnRef& c) { return c.name.empty() ? "#" + std::to_string(c.index) : c.name; }
    std::string print(const BoundOuterRef& c) {
        return std::string(c.depth, '^') + (c.name.empty() ? "#" + std::to_string(c.index) : c.name);
    }
    std::string print(const BoundParameter& p) { return "$" + std::to_string(p.index); }
    std::string print(const BoundUnary& u) {
        if (u.op == UnaryOp::logical_not) {
            return "(NOT " + render(*u.operand) + ")";
        }
        return "(" + std::string(to_string(u.op)) + render(*u.operand) + ")";
    }
    std::string print(const BoundBinary& b) {
        return "(" + render(*b.lhs) + " " + std::string(to_string(b.op)) + " " + render(*b.rhs) + ")";
    }
    std::string print(const BoundLogical& l) {
        std::string out = "(";
        for (std::size_t i = 0; i < l.operands.size(); ++i) {
            if (i > 0) {
                out += " " + std::string(to_string(l.op)) + " ";
            }
            out += render(l.operands[i]);
        }
        return out + ")";
    }
    std::string print(const BoundIsNull& e) {
        return "(" + render(*e.operand) + (e.negated ? " IS NOT NULL)" : " IS NULL)");
    }
    std::string print(const BoundBetween& e) {
        return "(" + render(*e.operand) + (e.negated ? " NOT BETWEEN " : " BETWEEN ") + render(*e.low) + " AND " +
               render(*e.high) + ")";
    }
    std::string print(const BoundInList& e) {
        return "(" + render(*e.operand) + (e.negated ? " NOT IN (" : " IN (") + list(e.items) + "))";
    }
    std::string print(const BoundLike& e) {
        return "(" + render(*e.operand) + (e.negated ? " NOT LIKE " : " LIKE ") + render(*e.pattern) + ")";
    }
    std::string print(const BoundCase& e) {
        std::string out = "CASE";
        if (e.operand) {
            out += " " + render(**e.operand);
        }
        for (const BoundWhen& when : e.whens) {
            out += " WHEN " + render(*when.condition) + " THEN " + render(*when.result);
        }
        if (e.else_result) {
            out += " ELSE " + render(**e.else_result);
        }
        return out + " END";
    }
    std::string print(const BoundCast& c) { return render(*c.operand); }  // Unreached: render() handles casts.
    std::string print(const BoundFunction& f) { return std::string(to_string(f.function)) + "(" + list(f.args) + ")"; }
    std::string print(const BoundAggregate& a) {
        if (a.function == AggregateFunction::count_star) {
            return "count(*)";
        }
        return std::string(to_string(a.function)) + "(" + (a.distinct ? "DISTINCT " : "") + list(a.args) + ")";
    }
    std::string print(const BoundSubquery& s) {
        const std::string label = subquery_label(s);
        switch (s.kind) {
            case SubqueryKind::exists: return "EXISTS(" + label + ")";
            case SubqueryKind::in:
                return "(" + render(**s.operand) + (s.negated ? " NOT IN " : " IN ") + label + ")";
            case SubqueryKind::scalar: break;
        }
        return "(" + label + ")";
    }
};

}  // namespace

bool operator==(const BoundExpr& a, const BoundExpr& b) {
    return a.node == b.node && a.type == b.type && a.nullable == b.nullable;
}

bool operator==(const LogicalPlan& a, const LogicalPlan& b) { return a.node == b.node && a.columns == b.columns; }

bool operator==(const LogicalInsert& a, const LogicalInsert& b) {
    return same_table(a.table, b.table) && a.input == b.input && a.checks == b.checks;
}

bool operator==(const LogicalUpdate& a, const LogicalUpdate& b) {
    return same_table(a.table, b.table) && a.input == b.input && a.assignments == b.assignments &&
           a.checks == b.checks;
}

bool operator==(const LogicalDelete& a, const LogicalDelete& b) {
    return same_table(a.table, b.table) && a.input == b.input;
}

bool operator==(const LogicalCreateIndex& a, const LogicalCreateIndex& b) {
    return same_table(a.table, b.table) && a.index == b.index && a.if_not_exists == b.if_not_exists;
}

std::string_view to_string(ScalarFunction function) noexcept {
    switch (function) {
        case ScalarFunction::abs: return "abs";
        case ScalarFunction::round: return "round";
        case ScalarFunction::lower: return "lower";
        case ScalarFunction::upper: return "upper";
        case ScalarFunction::trim: return "trim";
        case ScalarFunction::length: return "length";
        case ScalarFunction::octet_length: return "octet_length";
        case ScalarFunction::substr: return "substr";
        case ScalarFunction::coalesce: return "coalesce";
        case ScalarFunction::nullif: return "nullif";
        case ScalarFunction::now: return "now";
    }
    return "?";
}

std::string_view to_string(AggregateFunction function) noexcept {
    switch (function) {
        case AggregateFunction::count_star:
        case AggregateFunction::count: return "count";
        case AggregateFunction::sum: return "sum";
        case AggregateFunction::avg: return "avg";
        case AggregateFunction::min: return "min";
        case AggregateFunction::max: return "max";
    }
    return "?";
}

namespace {

class PlanPrinter {
public:
    std::string out;

    void plan(const LogicalPlan& p, std::size_t depth) {
        std::vector<const BoundSubquery*> subqueries;
        ExprPrinter exprs;
        exprs.subqueries = &subqueries;
        line(depth, std::visit([&](const auto& node) { return header(node, p, exprs); }, p.node));
        for (std::size_t i = 0; i < subqueries.size(); ++i) {
            line(depth + 1, "subquery#" + std::to_string(i + 1) + ":");
            plan(*subqueries[i]->plan, depth + 2);
        }
        std::visit([&](const auto& node) { children(node, depth + 1); }, p.node);
    }

private:
    void line(std::size_t depth, const std::string& text) {
        out.append(depth * 2, ' ');
        out += text;
        out += '\n';
    }

    static std::string list(const std::vector<BoundExpr>& exprs, ExprPrinter& printer) {
        std::string text;
        for (std::size_t i = 0; i < exprs.size(); ++i) {
            if (i > 0) {
                text += ", ";
            }
            text += printer.render(exprs[i]);
        }
        return text;
    }

    static std::string header(const LogicalScan& s, const LogicalPlan&, ExprPrinter&) {
        const std::string& name = s.table ? s.table->name : s.alias;
        return "Scan " + name + (s.alias != name ? " AS " + s.alias : "");
    }
    static std::string header(const LogicalValues& v, const LogicalPlan&, ExprPrinter& printer) {
        std::string text = "Values";
        for (std::size_t i = 0; i < v.rows.size(); ++i) {
            text += (i == 0 ? " (" : ", (") + list(v.rows[i], printer) + ")";
        }
        return text;
    }
    static std::string header(const LogicalFilter& f, const LogicalPlan&, ExprPrinter& printer) {
        return "Filter " + printer.render(f.predicate);
    }
    static std::string header(const LogicalProject& p, const LogicalPlan& plan, ExprPrinter& printer) {
        std::string text = "Project [";
        for (std::size_t i = 0; i < p.exprs.size(); ++i) {
            if (i > 0) {
                text += ", ";
            }
            const std::string rendered = printer.render(p.exprs[i]);
            text += rendered;
            if (i < plan.columns.size() && plan.columns[i].name != rendered) {
                text += " AS " + plan.columns[i].name;
            }
        }
        return text + "]";
    }
    static std::string header(const LogicalJoin& j, const LogicalPlan&, ExprPrinter& printer) {
        std::string text = "Join " + std::string(to_string(j.kind));
        if (j.condition) {
            text += " ON " + printer.render(*j.condition);
        }
        return text;
    }
    static std::string header(const LogicalAggregate& a, const LogicalPlan&, ExprPrinter& printer) {
        return "Aggregate groups=[" + list(a.groups, printer) + "] aggregates=[" + list(a.aggregates, printer) + "]";
    }
    static std::string header(const LogicalDistinct&, const LogicalPlan&, ExprPrinter&) { return "Distinct"; }
    static std::string header(const LogicalSort& s, const LogicalPlan&, ExprPrinter& printer) {
        std::string text = "Sort [";
        for (std::size_t i = 0; i < s.keys.size(); ++i) {
            if (i > 0) {
                text += ", ";
            }
            text += printer.render(s.keys[i].expr);
            if (s.keys[i].order == SortOrder::descending) {
                text += " DESC";
            }
        }
        return text + "]";
    }
    static std::string header(const LogicalLimit& l, const LogicalPlan&, ExprPrinter& printer) {
        std::string text = "Limit";
        if (l.limit) {
            text += " limit=" + printer.render(*l.limit);
        }
        if (l.offset) {
            text += " offset=" + printer.render(*l.offset);
        }
        return text;
    }
    static std::string checks(const std::vector<BoundExpr>& exprs, ExprPrinter& printer) {
        return exprs.empty() ? "" : " checks=[" + list(exprs, printer) + "]";
    }
    static std::string header(const LogicalInsert& i, const LogicalPlan&, ExprPrinter& printer) {
        return "Insert into " + i.table->name + checks(i.checks, printer);
    }
    static std::string header(const LogicalUpdate& u, const LogicalPlan&, ExprPrinter& printer) {
        std::string text = "Update " + u.table->name + " set [";
        for (std::size_t i = 0; i < u.assignments.size(); ++i) {
            if (i > 0) {
                text += ", ";
            }
            text += u.table->columns[u.assignments[i].column].name + " = " + printer.render(u.assignments[i].value);
        }
        return text + "]" + checks(u.checks, printer);
    }
    static std::string header(const LogicalDelete& d, const LogicalPlan&, ExprPrinter&) {
        return "Delete from " + d.table->name;
    }
    static std::string names(const TableSchema& schema, const std::vector<std::uint32_t>& columns) {
        std::string text = "(";
        for (std::size_t i = 0; i < columns.size(); ++i) {
            text += (i > 0 ? ", " : "") + schema.columns[columns[i]].name;
        }
        return text + ")";
    }
    static std::string header(const LogicalCreateTable& c, const LogicalPlan&, ExprPrinter&) {
        const TableSchema& schema = c.schema;
        std::string text = "CreateTable " + schema.name + (c.if_not_exists ? " IF NOT EXISTS (" : " (");
        for (std::size_t i = 0; i < schema.columns.size(); ++i) {
            const ColumnSchema& column = schema.columns[i];
            text += (i > 0 ? ", " : "") + column.name + " " + to_string(column.type);
            if (!column.nullable) {
                text += " NOT NULL";
            }
            if (column.default_value) {
                text += " DEFAULT " + to_sql(*column.default_value);
            }
        }
        text += ")";
        if (schema.primary_key) {
            text += " primary_key=" + names(schema, schema.primary_key->columns);
        }
        for (const KeySchema& key : schema.unique_keys) {
            text += " unique=" + names(schema, key.columns);
        }
        for (const CheckSchema& check : schema.checks) {
            text += " check=" + to_sql(check.condition);
        }
        for (const ForeignKeySchema& fk : schema.foreign_keys) {
            text += " foreign_key=" + names(schema, fk.columns) + "->" +
                    (fk.referenced_table == kSelfReference ? std::string("self")
                                                           : "table#" + std::to_string(fk.referenced_table));
        }
        return text;
    }

    void children(const LogicalScan&, std::size_t) {}
    void children(const LogicalValues&, std::size_t) {}
    void children(const LogicalCreateTable&, std::size_t) {}
    void children(const LogicalCreateIndex&, std::size_t) {}
    static std::string header(const LogicalCreateIndex& c, const LogicalPlan&, ExprPrinter&) {
        return std::string(c.index.unique ? "CreateUniqueIndex " : "CreateIndex ") + c.index.name + " on " +
               c.table->name + " " + names(*c.table, c.index.columns) + (c.if_not_exists ? " IF NOT EXISTS" : "");
    }
    void children(const LogicalJoin& j, std::size_t depth) {
        plan(*j.left, depth);
        plan(*j.right, depth);
    }
    template <typename T>
    void children(const T& node, std::size_t depth) {
        plan(*node.input, depth);
    }
};

}  // namespace

std::string explain(const LogicalPlan& plan) {
    PlanPrinter printer;
    printer.plan(plan, 0);
    return std::move(printer.out);
}

std::string to_string(const BoundExpr& expr) {
    ExprPrinter printer;
    return printer.render(expr);
}

std::string to_string(const BoundExpr& expr, std::vector<const BoundSubquery*>& subqueries) {
    ExprPrinter printer;
    printer.subqueries = &subqueries;
    return printer.render(expr);
}

}  // namespace blackbox::storage::sql
