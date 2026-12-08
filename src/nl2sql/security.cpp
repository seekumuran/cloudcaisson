#include "blackbox/nl2sql/security.hpp"

#include "text.hpp"

#include <algorithm>
#include <functional>
#include <set>
#include <type_traits>

namespace blackbox::nl2sql {

namespace sql = storage::sql;

std::string_view to_string(MaskMethod method) noexcept {
    switch (method) {
        case MaskMethod::redact: return "redact";
        case MaskMethod::keep_last: return "keep_last";
        case MaskMethod::email: return "email";
        case MaskMethod::nullify: return "nullify";
        case MaskMethod::deny: return "deny";
    }
    return "unknown";
}

sql::Expr ParameterTable::add(sql::Value value) {
    values.push_back(std::move(value));
    return sql::Expr{sql::Parameter{static_cast<std::uint32_t>(values.size())}, {}};
}

namespace {

// ------------------------------------------------------------------------------- AST build

sql::Expr column(const std::string& table, const std::string& name) {
    return sql::Expr{sql::ColumnRef{table, name}, {}};
}
sql::Expr literal(sql::Literal value) { return sql::Expr{std::move(value), {}}; }
sql::Expr text(std::string s) { return literal(sql::Literal{std::move(s)}); }
sql::Expr integer(std::int64_t v) { return literal(sql::Literal{v}); }
sql::Expr null() { return literal(sql::Literal{sql::NullValue{}}); }
sql::Expr call(std::string name, std::vector<sql::Expr> args) {
    return sql::Expr{sql::FunctionCall{std::move(name), std::move(args), false, false}, {}};
}
sql::Expr binary(sql::BinaryOp op, sql::Expr a, sql::Expr b) {
    return sql::Expr{sql::BinaryExpr{op, std::move(a), std::move(b)}, {}};
}
sql::Expr is_null(sql::Expr e) { return sql::Expr{sql::IsNullExpr{std::move(e), false}, {}}; }

sql::Expr conjunction(std::vector<sql::Expr> terms) {
    if (terms.size() == 1) {
        return std::move(terms.front());
    }
    return sql::Expr{sql::LogicalExpr{sql::LogicalOp::logical_and, std::move(terms)}, {}};
}

sql::DataType data_type(const sql::LogicalType& type) {
    sql::DataType out;
    switch (type.id) {
        case sql::TypeId::smallint: out.name = sql::TypeName::smallint; break;
        case sql::TypeId::bigint: out.name = sql::TypeName::bigint; break;
        case sql::TypeId::decimal:
            out.name = sql::TypeName::decimal;
            out.length = type.length;
            out.scale = type.scale;
            break;
        case sql::TypeId::real: out.name = sql::TypeName::real; break;
        case sql::TypeId::double_: out.name = sql::TypeName::double_precision; break;
        case sql::TypeId::boolean: out.name = sql::TypeName::boolean; break;
        case sql::TypeId::char_:
            out.name = sql::TypeName::char_;
            out.length = type.length;
            break;
        case sql::TypeId::varchar:
            out.name = sql::TypeName::varchar;
            if (type.length > 0) {
                out.length = type.length;
            }
            break;
        case sql::TypeId::text: out.name = sql::TypeName::text; break;
        case sql::TypeId::blob: out.name = sql::TypeName::blob; break;
        case sql::TypeId::date: out.name = sql::TypeName::date; break;
        case sql::TypeId::timestamp: out.name = sql::TypeName::timestamp; break;
        default: out.name = sql::TypeName::integer; break;
    }
    return out;
}

/// The value the viewer sees for a masked column.
sql::Expr mask(const MaskRule& rule, const std::string& table, const sql::ColumnSchema& col) {
    const auto typed_null = [&] {
        return sql::Expr{sql::CastExpr{null(), data_type(col.type)}, {}};
    };
    const bool is_text = sql::is_string(col.type.id);
    const auto when = [](sql::Expr condition, sql::Expr result) {
        return sql::WhenClause{std::move(condition), std::move(result)};
    };
    const auto c = [&] { return column(table, col.name); };
    switch (rule.method) {
        case MaskMethod::nullify: return typed_null();
        case MaskMethod::redact: {
            if (!is_text) {
                return typed_null();
            }
            sql::CaseExpr e;
            e.whens.push_back(when(is_null(c()), null()));
            e.else_result = text("****");
            return sql::Expr{std::move(e), {}};
        }
        case MaskMethod::keep_last: {
            // CASE WHEN c IS NULL THEN NULL WHEN length(c) > k THEN '****' || substr(c, length(c) - (k - 1))
            //      ELSE '****' END
            const auto k = static_cast<std::int64_t>(rule.keep);
            sql::CaseExpr e;
            e.whens.push_back(when(is_null(c()), null()));
            e.whens.push_back(when(
                binary(sql::BinaryOp::gt, call("length", {c()}), integer(k)),
                binary(sql::BinaryOp::concat, text("****"),
                       call("substr", {c(), binary(sql::BinaryOp::subtract, call("length", {c()}), integer(k - 1))}))));
            e.else_result = text("****");
            return sql::Expr{std::move(e), {}};
        }
        case MaskMethod::email: {
            sql::CaseExpr e;
            e.whens.push_back(when(is_null(c()), null()));
            e.else_result = binary(sql::BinaryOp::concat, call("substr", {c(), integer(1), integer(1)}), text("***"));
            return sql::Expr{std::move(e), {}};
        }
        case MaskMethod::deny: break;
    }
    return typed_null();
}

bool holds_any(const SecurityContext& viewer, const std::vector<std::string>& roles) {
    return std::any_of(roles.begin(), roles.end(), [&](const std::string& r) {
        return std::find(viewer.roles.begin(), viewer.roles.end(), r) != viewer.roles.end();
    });
}

// ------------------------------------------------------------------------------- AST walks

/// Calls f on every expression node (pre-order) and g on every SELECT, at any depth.
struct Walker {
    std::function<void(sql::Expr&)> on_expr;
    std::function<void(sql::SelectStmt&)> on_select;
    std::function<void(sql::TableRef&)> on_table;

    void select(sql::SelectStmt& s) {
        if (on_select) {
            on_select(s);
        }
        for (sql::SelectItem& item : s.items) {
            if (auto* e = std::get_if<sql::SelectExpr>(&item)) {
                expr(e->expr);
            }
        }
        if (s.from) {
            table(*s.from);
        }
        if (s.where) {
            expr(*s.where);
        }
        for (sql::Expr& e : s.group_by) {
            expr(e);
        }
        if (s.having) {
            expr(*s.having);
        }
        for (sql::OrderItem& o : s.order_by) {
            expr(o.expr);
        }
        if (s.limit) {
            expr(*s.limit);
        }
        if (s.offset) {
            expr(*s.offset);
        }
    }

    void table(sql::TableRef& ref) {
        if (on_table) {
            on_table(ref);
        }
        if (auto* derived = std::get_if<sql::DerivedTable>(&ref.node)) {
            select(*derived->query);
        } else if (auto* joined = std::get_if<sql::JoinedTable>(&ref.node)) {
            table(*joined->left);
            table(*joined->right);
            if (auto* on = std::get_if<sql::JoinOn>(&joined->condition)) {
                expr(on->condition);
            }
        }
    }

    void expr(sql::Expr& e) {
        if (on_expr) {
            on_expr(e);
        }
        std::visit(
            [&](auto& n) {
                using N = std::decay_t<decltype(n)>;
                if constexpr (std::is_same_v<N, sql::UnaryExpr>) {
                    expr(*n.operand);
                } else if constexpr (std::is_same_v<N, sql::BinaryExpr>) {
                    expr(*n.lhs);
                    expr(*n.rhs);
                } else if constexpr (std::is_same_v<N, sql::LogicalExpr>) {
                    for (sql::Expr& o : n.operands) {
                        expr(o);
                    }
                } else if constexpr (std::is_same_v<N, sql::IsNullExpr>) {
                    expr(*n.operand);
                } else if constexpr (std::is_same_v<N, sql::BetweenExpr>) {
                    expr(*n.operand);
                    expr(*n.low);
                    expr(*n.high);
                } else if constexpr (std::is_same_v<N, sql::InListExpr>) {
                    expr(*n.operand);
                    for (sql::Expr& item : n.items) {
                        expr(item);
                    }
                } else if constexpr (std::is_same_v<N, sql::InSubqueryExpr>) {
                    expr(*n.operand);
                    select(*n.query);
                } else if constexpr (std::is_same_v<N, sql::LikeExpr>) {
                    expr(*n.operand);
                    expr(*n.pattern);
                } else if constexpr (std::is_same_v<N, sql::ExistsExpr> || std::is_same_v<N, sql::SubqueryExpr>) {
                    select(*n.query);
                } else if constexpr (std::is_same_v<N, sql::FunctionCall>) {
                    for (sql::Expr& a : n.args) {
                        expr(a);
                    }
                } else if constexpr (std::is_same_v<N, sql::CaseExpr>) {
                    if (n.operand) {
                        expr(**n.operand);
                    }
                    for (sql::WhenClause& w : n.whens) {
                        expr(*w.condition);
                        expr(*w.result);
                    }
                    if (n.else_result) {
                        expr(**n.else_result);
                    }
                } else if constexpr (std::is_same_v<N, sql::CastExpr>) {
                    expr(*n.operand);
                }
            },
            e.node);
    }
};

struct SecureFailure {
    Diagnostic diagnostic;
};

[[noreturn]] void fail(Errc code, std::string message) { throw SecureFailure{Diagnostic{code, std::move(message), {}}}; }

class Securer {
public:
    Securer(const SecurityContext& viewer, const DataSecurityPolicy& policy, const sql::Catalog& catalog,
            ParameterTable& parameters)
        : viewer_(viewer), policy_(policy), catalog_(catalog), parameters_(parameters) {}

    void run(sql::SelectStmt& select) {
        check_denied(select);
        rewrite_select(select);
    }

private:
    [[nodiscard]] const MaskRule* rule_for(const std::string& table, const std::string& column) const {
        for (const MaskRule& rule : policy_.masks) {
            if (rule.table == table && rule.column == column) {
                return &rule;
            }
        }
        return nullptr;
    }

    /// Any reference to a denied column of a table the statement reads is refused up front.
    void check_denied(sql::SelectStmt& select) {
        std::set<std::string> tables;
        Walker find_tables;
        find_tables.on_table = [&](sql::TableRef& ref) {
            if (const auto* named = std::get_if<sql::NamedTable>(&ref.node)) {
                tables.insert(named->name);
            }
        };
        find_tables.select(select);
        std::set<std::string> denied;
        for (const MaskRule& rule : policy_.masks) {
            if (rule.method == MaskMethod::deny && tables.count(rule.table) != 0 && !holds_any(viewer_, rule.unmasked_roles)) {
                denied.insert(rule.column);
            }
        }
        if (denied.empty()) {
            return;
        }
        Walker refs;
        refs.on_expr = [&](sql::Expr& e) {
            if (const auto* ref = std::get_if<sql::ColumnRef>(&e.node); ref != nullptr && denied.count(ref->column) != 0) {
                fail(Errc::column_denied, "the column '" + ref->column + "' may not be queried");
            }
        };
        refs.select(select);
    }

    void rewrite_select(sql::SelectStmt& s) {
        for (sql::SelectItem& item : s.items) {
            if (auto* e = std::get_if<sql::SelectExpr>(&item)) {
                rewrite_expr(e->expr);
            }
        }
        if (s.from) {
            rewrite_table(*s.from);
        }
        const auto each = [&](std::optional<sql::Expr>& e) {
            if (e) {
                rewrite_expr(*e);
            }
        };
        each(s.where);
        for (sql::Expr& e : s.group_by) {
            rewrite_expr(e);
        }
        each(s.having);
        for (sql::OrderItem& o : s.order_by) {
            rewrite_expr(o.expr);
        }
        each(s.limit);
        each(s.offset);
    }

    /// Subqueries inside expressions are rewritten like any other SELECT.
    void rewrite_expr(sql::Expr& e) {
        Walker w;
        w.on_expr = [&](sql::Expr& node) {
            if (auto* in = std::get_if<sql::InSubqueryExpr>(&node.node)) {
                rewrite_select(*in->query);
            } else if (auto* exists = std::get_if<sql::ExistsExpr>(&node.node)) {
                rewrite_select(*exists->query);
            } else if (auto* sub = std::get_if<sql::SubqueryExpr>(&node.node)) {
                rewrite_select(*sub->query);
            }
        };
        // Visit only expression structure here: the walker would also descend into the
        // subqueries rewritten above, so walk with select-descent disabled.
        visit_shallow(e, w.on_expr);
    }

    /// Pre-order over an expression without entering subquery SELECTs (they are handled by
    /// rewrite_select, which recurses on its own).
    static void visit_shallow(sql::Expr& e, const std::function<void(sql::Expr&)>& f) {
        f(e);
        std::visit(
            [&](auto& n) {
                using N = std::decay_t<decltype(n)>;
                if constexpr (std::is_same_v<N, sql::UnaryExpr> || std::is_same_v<N, sql::IsNullExpr> ||
                              std::is_same_v<N, sql::CastExpr>) {
                    visit_shallow(*n.operand, f);
                } else if constexpr (std::is_same_v<N, sql::BinaryExpr>) {
                    visit_shallow(*n.lhs, f);
                    visit_shallow(*n.rhs, f);
                } else if constexpr (std::is_same_v<N, sql::LogicalExpr>) {
                    for (sql::Expr& o : n.operands) {
                        visit_shallow(o, f);
                    }
                } else if constexpr (std::is_same_v<N, sql::BetweenExpr>) {
                    visit_shallow(*n.operand, f);
                    visit_shallow(*n.low, f);
                    visit_shallow(*n.high, f);
                } else if constexpr (std::is_same_v<N, sql::InListExpr>) {
                    visit_shallow(*n.operand, f);
                    for (sql::Expr& item : n.items) {
                        visit_shallow(item, f);
                    }
                } else if constexpr (std::is_same_v<N, sql::InSubqueryExpr>) {
                    visit_shallow(*n.operand, f);
                } else if constexpr (std::is_same_v<N, sql::LikeExpr>) {
                    visit_shallow(*n.operand, f);
                    visit_shallow(*n.pattern, f);
                } else if constexpr (std::is_same_v<N, sql::FunctionCall>) {
                    for (sql::Expr& a : n.args) {
                        visit_shallow(a, f);
                    }
                } else if constexpr (std::is_same_v<N, sql::CaseExpr>) {
                    if (n.operand) {
                        visit_shallow(**n.operand, f);
                    }
                    for (sql::WhenClause& w : n.whens) {
                        visit_shallow(*w.condition, f);
                        visit_shallow(*w.result, f);
                    }
                    if (n.else_result) {
                        visit_shallow(**n.else_result, f);
                    }
                }
            },
            e.node);
    }

    void rewrite_table(sql::TableRef& ref) {
        if (auto* derived = std::get_if<sql::DerivedTable>(&ref.node)) {
            rewrite_select(*derived->query);
            return;
        }
        if (auto* joined = std::get_if<sql::JoinedTable>(&ref.node)) {
            rewrite_table(*joined->left);
            rewrite_table(*joined->right);
            if (auto* on = std::get_if<sql::JoinOn>(&joined->condition)) {
                rewrite_expr(on->condition);
            }
            return;
        }
        const auto& named = std::get<sql::NamedTable>(ref.node);
        const auto schema = catalog_.find_table(named.name);
        if (!schema) {
            return;  // Unknown tables fail when the statement is bound against the catalog.
        }
        ref.node = secured(*schema, named.alias.value_or(named.name));
    }

    /// (SELECT <visible, masked columns> FROM table WHERE <row filters>) AS alias
    sql::DerivedTable secured(const sql::TableSchema& table, const std::string& alias) {
        std::vector<sql::Expr> filters;
        bool covered = std::find(policy_.unrestricted_tables.begin(), policy_.unrestricted_tables.end(), table.name) !=
                       policy_.unrestricted_tables.end();
        for (const RowFilter& f : policy_.row_filters) {
            if (f.table != table.name) {
                continue;
            }
            covered = true;
            if (holds_any(viewer_, f.bypass_roles)) {
                continue;
            }
            const std::string& value = f.source == RowFilterSource::tenant    ? viewer_.tenant
                                       : f.source == RowFilterSource::subject ? viewer_.subject
                                                                              : f.value;
            filters.push_back(binary(sql::BinaryOp::eq, column(table.name, f.column), parameters_.add(sql::Value{value})));
        }
        if (!covered) {
            fail(Errc::table_not_permitted,
                 "the table '" + table.name + "' has no row-level security policy and is not marked unrestricted");
        }
        sql::SelectStmt inner;
        for (const sql::ColumnSchema& col : table.columns) {
            const MaskRule* rule = rule_for(table.name, col.name);
            if (rule != nullptr && !holds_any(viewer_, rule->unmasked_roles)) {
                if (rule->method == MaskMethod::deny) {
                    continue;
                }
                inner.items.emplace_back(sql::SelectExpr{mask(*rule, table.name, col), col.name});
            } else {
                inner.items.emplace_back(sql::SelectExpr{column(table.name, col.name), col.name});
            }
        }
        if (inner.items.empty()) {
            fail(Errc::column_denied, "every column of '" + table.name + "' is denied");
        }
        inner.from = sql::TableRef{sql::NamedTable{table.name, std::nullopt}};
        if (!filters.empty()) {
            inner.where = conjunction(std::move(filters));
        }
        return sql::DerivedTable{std::move(inner), alias};
    }

    const SecurityContext& viewer_;
    const DataSecurityPolicy& policy_;
    const sql::Catalog& catalog_;
    ParameterTable& parameters_;
};

}  // namespace

std::optional<Diagnostic> validate(const DataSecurityPolicy& policy, const sql::Catalog& catalog) {
    const auto bad = [](std::string message) { return Diagnostic{Errc::invalid_policy, std::move(message), {}}; };
    std::set<std::pair<std::string, std::string>> filters;
    for (const RowFilter& f : policy.row_filters) {
        const auto table = catalog.find_table(f.table);
        const auto column = table ? table->find_column(f.column) : std::nullopt;
        if (!column) {
            return bad("row filter names unknown column '" + f.table + "." + f.column + "'");
        }
        if (!sql::is_string(table->columns[*column].type.id)) {
            return bad("row filter column '" + f.table + "." + f.column + "' must hold text (tenant / subject ids)");
        }
        if (!filters.insert({f.table, f.column}).second) {
            return bad("two row filters on '" + f.table + "." + f.column + "'");
        }
        if ((f.source == RowFilterSource::constant) == f.value.empty()) {
            return bad("row filter on '" + f.table + "." + f.column + "' must have a value exactly when its source is constant");
        }
    }
    std::set<std::pair<std::string, std::string>> masks;
    for (const MaskRule& m : policy.masks) {
        const auto table = catalog.find_table(m.table);
        const auto column = table ? table->find_column(m.column) : std::nullopt;
        if (!column) {
            return bad("mask names unknown column '" + m.table + "." + m.column + "'");
        }
        const bool text = sql::is_string(table->columns[*column].type.id);
        if ((m.method == MaskMethod::keep_last || m.method == MaskMethod::email) && !text) {
            return bad("mask " + std::string(to_string(m.method)) + " on '" + m.table + "." + m.column +
                       "' needs a text column");
        }
        if (m.method == MaskMethod::keep_last && (m.keep < 1 || m.keep > 32)) {
            return bad("keep_last on '" + m.table + "." + m.column + "' must keep 1..32 characters");
        }
        if (filters.count({m.table, m.column}) != 0) {
            return bad("'" + m.table + "." + m.column + "' is both a row-filter column and masked");
        }
        if (!masks.insert({m.table, m.column}).second) {
            return bad("two masks on '" + m.table + "." + m.column + "'");
        }
    }
    for (const std::string& t : policy.unrestricted_tables) {
        if (!catalog.find_table(t)) {
            return bad("unrestricted table '" + t + "' does not exist");
        }
    }
    return std::nullopt;
}

std::optional<Diagnostic> secure_select(sql::SelectStmt& select, const SecurityContext& viewer,
                                        const DataSecurityPolicy& policy, const sql::Catalog& catalog,
                                        ParameterTable& parameters) {
    try {
        Securer(viewer, policy, catalog, parameters).run(select);
        return std::nullopt;
    } catch (SecureFailure& failure) {
        return std::move(failure.diagnostic);
    }
}

std::optional<std::vector<sql::Value>> number_parameters(sql::SelectStmt& select, const ParameterTable& parameters) {
    // The walker visits in printing order: select list, FROM (left, right, ON), WHERE, GROUP BY,
    // HAVING, ORDER BY, LIMIT, OFFSET; expressions left to right. The final round trip through
    // the parser checks this numbering independently.
    std::vector<sql::Value> ordered;
    bool missing = false;
    Walker w;
    w.on_expr = [&](sql::Expr& e) {
        if (auto* p = std::get_if<sql::Parameter>(&e.node)) {
            if (p->index == 0 || p->index > parameters.values.size()) {
                missing = true;
                return;
            }
            ordered.push_back(parameters.values[p->index - 1]);
            p->index = static_cast<std::uint32_t>(ordered.size());
        }
    };
    w.select(select);
    if (missing) {
        return std::nullopt;
    }
    return ordered;
}

}  // namespace blackbox::nl2sql
