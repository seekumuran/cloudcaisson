#include "blackbox/storage/sql/physical_plan.hpp"

#include <array>
#include <cmath>
#include <cstdio>
#include <string>

namespace blackbox::storage::sql {
namespace {

class PhysicalPrinter {
public:
    explicit PhysicalPrinter(bool show_costs) : show_costs_(show_costs) {}

    std::string out;

    void plan(const PhysicalPlan& p, std::size_t depth) {
        std::vector<const BoundSubquery*> subqueries;
        std::string text = std::visit([&](const auto& node) { return header(node, subqueries); }, p.node);
        if (show_costs_) {
            std::array<char, 64> buffer{};
            std::snprintf(buffer.data(), buffer.size(), " (rows=%.0f cost=%.2f)", std::ceil(p.rows), p.cost);
            text += buffer.data();
        }
        line(depth, text);
        for (std::size_t i = 0; i < subqueries.size(); ++i) {
            line(depth + 1, "subquery#" + std::to_string(i + 1) + ":");
            if (subqueries[i]->physical) {
                plan(*subqueries[i]->physical, depth + 2);
            } else {
                line(depth + 2, "(not optimized)");
            }
        }
        std::visit([&](const auto& node) { children(node, depth + 1); }, p.node);
    }

private:
    using Subqueries = std::vector<const BoundSubquery*>;

    void line(std::size_t depth, const std::string& text) {
        out.append(depth * 2, ' ');
        out += text;
        out += '\n';
    }

    static std::string expr(const BoundExpr& e, Subqueries& subqueries) { return to_string(e, subqueries); }

    static std::string list(const std::vector<BoundExpr>& exprs, Subqueries& subqueries) {
        std::string text;
        for (std::size_t i = 0; i < exprs.size(); ++i) {
            text += (i > 0 ? ", " : "") + expr(exprs[i], subqueries);
        }
        return text;
    }

    static std::string keys(const std::vector<SortKey>& sort_keys, Subqueries& subqueries) {
        std::string text = "[";
        for (std::size_t i = 0; i < sort_keys.size(); ++i) {
            text += (i > 0 ? ", " : "") + expr(sort_keys[i].expr, subqueries);
            if (sort_keys[i].order == SortOrder::descending) {
                text += " DESC";
            }
        }
        return text + "]";
    }

    static std::string table_name(const std::shared_ptr<const TableSchema>& table, const std::string& alias) {
        return table->name + (alias != table->name ? " AS " + alias : "");
    }

    static std::string column_list(const TableSchema& table, const std::vector<std::uint32_t>& columns) {
        std::string text = "[";
        for (std::size_t i = 0; i < columns.size(); ++i) {
            text += (i > 0 ? ", " : "") + table.columns[columns[i]].name;
        }
        return text + "]";
    }

    static std::string scan_tail(const TableSchema& table, const std::vector<std::uint32_t>& columns,
                                 const std::optional<BoundExpr>& filter, bool for_update, Subqueries& subqueries) {
        std::string text = " columns=" + column_list(table, columns);
        if (filter) {
            text += " filter=" + expr(*filter, subqueries);
        }
        if (for_update) {
            text += " for_update";
        }
        return text;
    }

    static std::string header(const PhysicalSeqScan& s, Subqueries& subqueries) {
        return "SeqScan " + table_name(s.table, s.alias) +
               scan_tail(*s.table, s.columns, s.filter, s.for_update, subqueries);
    }

    static std::string header(const PhysicalIndexScan& s, Subqueries& subqueries) {
        std::string text = "IndexScan " + table_name(s.table, s.alias) + " index=" + s.index.name + " keys=(";
        const auto column_name = [&](std::size_t k) { return s.table->columns[s.index.columns[k]].name; };
        std::size_t k = 0;
        for (; k < s.equal_keys.size(); ++k) {
            text += (k > 0 ? ", " : "") + column_name(k) + " = " + expr(s.equal_keys[k], subqueries);
        }
        if (s.lower) {
            text += (k > 0 ? ", " : "") + column_name(k) + (s.lower->inclusive ? " >= " : " > ") +
                    expr(s.lower->value, subqueries);
        }
        if (s.upper) {
            text += (k > 0 || s.lower ? ", " : "") + column_name(k) + (s.upper->inclusive ? " <= " : " < ") +
                    expr(s.upper->value, subqueries);
        }
        return text + ")" + scan_tail(*s.table, s.columns, s.filter, s.for_update, subqueries);
    }

    static std::string header(const PhysicalValues& v, Subqueries& subqueries) {
        if (v.rows.empty()) {
            return "Values (no rows)";
        }
        std::string text = "Values";
        for (std::size_t i = 0; i < v.rows.size(); ++i) {
            text += (i == 0 ? " (" : ", (") + list(v.rows[i], subqueries) + ")";
        }
        return text;
    }

    static std::string header(const PhysicalFilter& f, Subqueries& subqueries) {
        return "Filter " + expr(f.predicate, subqueries);
    }

    static std::string header(const PhysicalProject& p, Subqueries& subqueries) {
        return "Project [" + list(p.exprs, subqueries) + "]";
    }

    static std::string header(const PhysicalHashJoin& j, Subqueries& subqueries) {
        std::string text = "HashJoin " + std::string(to_string(j.kind)) + " keys=[";
        for (std::size_t i = 0; i < j.left_keys.size(); ++i) {
            text += (i > 0 ? ", " : "") + expr(j.left_keys[i], subqueries) + " = " + expr(j.right_keys[i], subqueries);
        }
        text += "]";
        if (j.residual) {
            text += " residual=" + expr(*j.residual, subqueries);
        }
        return text;
    }

    static std::string header(const PhysicalNestedLoopJoin& j, Subqueries& subqueries) {
        std::string text = "NestedLoopJoin " + std::string(to_string(j.kind));
        if (j.condition) {
            text += " ON " + expr(*j.condition, subqueries);
        }
        return text;
    }

    static std::string header(const PhysicalHashAggregate& a, Subqueries& subqueries) {
        return "HashAggregate groups=[" + list(a.groups, subqueries) + "] aggregates=[" + list(a.aggregates, subqueries) +
               "]";
    }

    static std::string header(const PhysicalHashDistinct&, Subqueries&) { return "HashDistinct"; }

    static std::string header(const PhysicalSort& s, Subqueries& subqueries) {
        return "Sort " + keys(s.keys, subqueries);
    }

    static std::string header(const PhysicalTopN& t, Subqueries& subqueries) {
        std::string text = "TopN " + keys(t.keys, subqueries) + " limit=" + expr(t.limit, subqueries);
        if (t.offset) {
            text += " offset=" + expr(*t.offset, subqueries);
        }
        return text;
    }

    static std::string header(const PhysicalLimit& l, Subqueries& subqueries) {
        std::string text = "Limit";
        if (l.limit) {
            text += " limit=" + expr(*l.limit, subqueries);
        }
        if (l.offset) {
            text += " offset=" + expr(*l.offset, subqueries);
        }
        return text;
    }

    static std::string checks(const std::vector<BoundExpr>& exprs, Subqueries& subqueries) {
        return exprs.empty() ? "" : " checks=[" + list(exprs, subqueries) + "]";
    }

    static std::string header(const PhysicalInsert& i, Subqueries& subqueries) {
        return "Insert into " + i.table->name + checks(i.checks, subqueries);
    }

    static std::string header(const PhysicalUpdate& u, Subqueries& subqueries) {
        std::string text = "Update " + u.table->name + " set [";
        for (std::size_t i = 0; i < u.assignments.size(); ++i) {
            text += (i > 0 ? ", " : "") + u.table->columns[u.assignments[i].column].name + " = " +
                    expr(u.assignments[i].value, subqueries);
        }
        return text + "]" + checks(u.checks, subqueries);
    }

    static std::string header(const PhysicalDelete& d, Subqueries&) { return "Delete from " + d.table->name; }

    static std::string header(const PhysicalCreateTable& c, Subqueries&) {
        return "CreateTable " + c.schema.name + (c.if_not_exists ? " IF NOT EXISTS" : "");
    }

    static std::string header(const PhysicalCreateIndex& c, Subqueries&) {
        return std::string(c.index.unique ? "CreateUniqueIndex " : "CreateIndex ") + c.index.name + " on " +
               c.table->name + " " + column_list(*c.table, c.index.columns) + (c.if_not_exists ? " IF NOT EXISTS" : "");
    }

    void children(const PhysicalSeqScan&, std::size_t) {}
    void children(const PhysicalIndexScan&, std::size_t) {}
    void children(const PhysicalValues&, std::size_t) {}
    void children(const PhysicalCreateTable&, std::size_t) {}
    void children(const PhysicalCreateIndex&, std::size_t) {}
    void children(const PhysicalHashJoin& j, std::size_t depth) {
        plan(*j.left, depth);
        plan(*j.right, depth);
    }
    void children(const PhysicalNestedLoopJoin& j, std::size_t depth) {
        plan(*j.left, depth);
        plan(*j.right, depth);
    }
    template <typename T>
    void children(const T& node, std::size_t depth) {
        plan(*node.input, depth);
    }

    bool show_costs_;
};

}  // namespace

std::vector<IndexRef> table_indexes(const TableSchema& table) {
    std::vector<IndexRef> result;
    if (table.primary_key) {
        result.push_back(IndexRef{table.primary_key->name.value_or(table.name + "_pkey"), table.primary_key->columns,
                                  true, true});
    }
    for (std::size_t k = 0; k < table.unique_keys.size(); ++k) {
        const KeySchema& key = table.unique_keys[k];
        result.push_back(
            IndexRef{key.name.value_or(table.name + "_key" + std::to_string(k + 1)), key.columns, true, false});
    }
    for (const IndexSchema& index : table.indexes) {
        result.push_back(IndexRef{index.name, index.columns, index.unique, false});
    }
    return result;
}

std::string explain(const PhysicalPlan& plan, bool show_costs) {
    PhysicalPrinter printer(show_costs);
    printer.plan(plan, 0);
    return std::move(printer.out);
}

}  // namespace blackbox::storage::sql
