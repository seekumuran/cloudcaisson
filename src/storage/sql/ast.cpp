#include "blackbox/storage/sql/ast.hpp"

#include <charconv>
#include <string>
#include <type_traits>

namespace blackbox::storage::sql {

bool operator==(const Expr& a, const Expr& b) { return a.node == b.node; }

std::string_view to_string(TypeName name) noexcept {
    switch (name) {
        case TypeName::integer: return "INTEGER";
        case TypeName::smallint: return "SMALLINT";
        case TypeName::bigint: return "BIGINT";
        case TypeName::real: return "REAL";
        case TypeName::double_precision: return "DOUBLE PRECISION";
        case TypeName::decimal: return "DECIMAL";
        case TypeName::boolean: return "BOOLEAN";
        case TypeName::char_: return "CHAR";
        case TypeName::varchar: return "VARCHAR";
        case TypeName::text: return "TEXT";
        case TypeName::blob: return "BLOB";
        case TypeName::date: return "DATE";
        case TypeName::timestamp: return "TIMESTAMP";
    }
    return "UNKNOWN";
}

std::string_view to_string(UnaryOp op) noexcept {
    switch (op) {
        case UnaryOp::negate: return "-";
        case UnaryOp::plus: return "+";
        case UnaryOp::logical_not: return "NOT";
    }
    return "?";
}

std::string_view to_string(BinaryOp op) noexcept {
    switch (op) {
        case BinaryOp::eq: return "=";
        case BinaryOp::neq: return "<>";
        case BinaryOp::lt: return "<";
        case BinaryOp::lt_eq: return "<=";
        case BinaryOp::gt: return ">";
        case BinaryOp::gt_eq: return ">=";
        case BinaryOp::add: return "+";
        case BinaryOp::subtract: return "-";
        case BinaryOp::multiply: return "*";
        case BinaryOp::divide: return "/";
        case BinaryOp::modulo: return "%";
        case BinaryOp::concat: return "||";
    }
    return "?";
}

std::string_view to_string(LogicalOp op) noexcept {
    switch (op) {
        case LogicalOp::logical_and: return "AND";
        case LogicalOp::logical_or: return "OR";
    }
    return "?";
}

std::string_view to_string(JoinKind kind) noexcept {
    switch (kind) {
        case JoinKind::inner: return "INNER";
        case JoinKind::left: return "LEFT";
        case JoinKind::right: return "RIGHT";
        case JoinKind::full: return "FULL";
        case JoinKind::cross: return "CROSS";
    }
    return "?";
}

std::string quote_identifier(std::string_view name) {
    bool bare = !name.empty() && keyword_kind(name) == TokenKind::identifier;
    for (std::size_t i = 0; bare && i < name.size(); ++i) {
        const char c = name[i];
        const bool lower_or_underscore = (c >= 'a' && c <= 'z') || c == '_';
        const bool digit_or_dollar = (c >= '0' && c <= '9') || c == '$';
        bare = lower_or_underscore || (i > 0 && digit_or_dollar);
    }
    if (bare) {
        return std::string(name);
    }
    std::string out = "\"";
    for (const char c : name) {
        out += c;
        if (c == '"') {
            out += '"';
        }
    }
    out += '"';
    return out;
}

namespace {

// Operator precedence, loosest first; mirrors the parser's levels.
constexpr int kPrecOr = 1;
constexpr int kPrecAnd = 2;
constexpr int kPrecNot = 3;
constexpr int kPrecPredicate = 4;
constexpr int kPrecAdditive = 5;
constexpr int kPrecMultiplicative = 6;
constexpr int kPrecConcat = 7;
constexpr int kPrecUnary = 8;
constexpr int kPrecPrimary = 9;

int precedence(BinaryOp op) noexcept {
    switch (op) {
        case BinaryOp::eq:
        case BinaryOp::neq:
        case BinaryOp::lt:
        case BinaryOp::lt_eq:
        case BinaryOp::gt:
        case BinaryOp::gt_eq: return kPrecPredicate;
        case BinaryOp::add:
        case BinaryOp::subtract: return kPrecAdditive;
        case BinaryOp::multiply:
        case BinaryOp::divide:
        case BinaryOp::modulo: return kPrecMultiplicative;
        case BinaryOp::concat: return kPrecConcat;
    }
    return kPrecPrimary;
}

int precedence(const Expr& e) noexcept {
    if (const auto* unary = std::get_if<UnaryExpr>(&e.node)) {
        return unary->op == UnaryOp::logical_not ? kPrecNot : kPrecUnary;
    }
    if (const auto* binary = std::get_if<BinaryExpr>(&e.node)) {
        return precedence(binary->op);
    }
    if (const auto* logical = std::get_if<LogicalExpr>(&e.node)) {
        return logical->op == LogicalOp::logical_or ? kPrecOr : kPrecAnd;
    }
    if (std::holds_alternative<IsNullExpr>(e.node) || std::holds_alternative<BetweenExpr>(e.node) ||
        std::holds_alternative<InListExpr>(e.node) || std::holds_alternative<InSubqueryExpr>(e.node) ||
        std::holds_alternative<LikeExpr>(e.node)) {
        return kPrecPredicate;
    }
    return kPrecPrimary;
}

class Printer {
public:
    explicit Printer(const PrintOptions& print_options) : options(print_options) {}

    PrintOptions options;
    std::string out;

    void name(std::string_view identifier) { out += quote_identifier(identifier); }

    void name_list(const std::vector<std::string>& names) {
        out += '(';
        for (std::size_t i = 0; i < names.size(); ++i) {
            if (i > 0) {
                out += ", ";
            }
            name(names[i]);
        }
        out += ')';
    }

    void expr_list(const std::vector<Expr>& exprs) {
        for (std::size_t i = 0; i < exprs.size(); ++i) {
            if (i > 0) {
                out += ", ";
            }
            expr(exprs[i]);
        }
    }

    void type(const DataType& t) {
        out += to_string(t.name);
        if (t.length) {
            out += '(' + std::to_string(*t.length);
            if (t.scale) {
                out += ", " + std::to_string(*t.scale);
            }
            out += ')';
        }
    }

    void literal(const Literal& lit) {
        std::visit(
            [this](const auto& v) {
                using V = std::decay_t<decltype(v)>;
                if constexpr (std::is_same_v<V, NullValue>) {
                    out += "NULL";
                } else if constexpr (std::is_same_v<V, bool>) {
                    out += v ? "TRUE" : "FALSE";
                } else if constexpr (std::is_same_v<V, std::int64_t>) {
                    out += std::to_string(v);
                } else if constexpr (std::is_same_v<V, double>) {
                    char buffer[64];
                    const auto result = std::to_chars(buffer, buffer + sizeof(buffer), v);
                    const std::string_view text(buffer, static_cast<std::size_t>(result.ptr - buffer));
                    out += text;
                    if (text.find_first_of(".eEn") == std::string_view::npos) {
                        out += ".0";  // Keep it a float literal when re-parsed.
                    }
                } else if constexpr (std::is_same_v<V, std::string>) {
                    out += '\'';
                    for (const char c : v) {
                        out += c;
                        if (c == '\'') {
                            out += '\'';
                        }
                    }
                    out += '\'';
                } else {
                    static_assert(std::is_same_v<V, std::vector<std::uint8_t>>);
                    constexpr std::string_view digits = "0123456789ABCDEF";
                    out += "X'";
                    for (const std::uint8_t byte : v) {
                        out += digits[byte >> 4];
                        out += digits[byte & 0x0F];
                    }
                    out += '\'';
                }
            },
            lit.value);
    }

    static bool is_numeric_literal(const Expr& e) {
        if (const auto* lit = std::get_if<Literal>(&e.node)) {
            return std::holds_alternative<std::int64_t>(lit->value) || std::holds_alternative<double>(lit->value);
        }
        return false;
    }

    /// Prints `e`, parenthesised if it binds more loosely than `min_precedence` (the weakest
    /// operator the surrounding grammar position accepts without parentheses), or, in
    /// fully-parenthesised mode, whenever it is not a primary.
    void expr(const Expr& e, int min_precedence = 0) {
        const int own = precedence(e);
        const bool parens = options.fully_parenthesize ? own < kPrecPrimary : own < min_precedence;
        if (parens) {
            out += '(';
        }
        std::visit([this](const auto& node) { print(node); }, e.node);
        if (parens) {
            out += ')';
        }
    }

    void print(const Literal& lit) { literal(lit); }

    void print(const ColumnRef& ref) {
        if (ref.table) {
            name(*ref.table);
            out += '.';
        }
        name(ref.column);
    }

    void print(const Parameter&) { out += '?'; }

    void print(const UnaryExpr& u) {
        if (u.op == UnaryOp::logical_not) {
            out += "NOT ";
            expr(*u.operand, kPrecNot);
            return;
        }
        out += to_string(u.op);
        if (is_numeric_literal(*u.operand)) {
            // `-5` would re-lex as one negative literal (and `--5` as a comment).
            out += '(';
            expr(*u.operand);
            out += ')';
            return;
        }
        if (const auto* inner = std::get_if<UnaryExpr>(&u.operand->node); inner && inner->op != UnaryOp::logical_not) {
            out += ' ';  // `- -x`, never the comment `--x`.
        }
        expr(*u.operand, kPrecUnary);
    }

    void print(const BinaryExpr& b) {
        const int own = precedence(b.op);
        expr(*b.lhs, own);  // Left-associative: an equal-precedence left operand needs no parentheses.
        out += ' ';
        out += to_string(b.op);
        out += ' ';
        expr(*b.rhs, own + 1);
    }

    void print(const LogicalExpr& e) {
        const int operand_min = (e.op == LogicalOp::logical_or ? kPrecOr : kPrecAnd) + 1;
        for (std::size_t i = 0; i < e.operands.size(); ++i) {
            if (i > 0) {
                out += ' ';
                out += to_string(e.op);
                out += ' ';
            }
            expr(e.operands[i], operand_min);
        }
    }

    void print(const IsNullExpr& e) {
        expr(*e.operand, kPrecPredicate);
        out += e.negated ? " IS NOT NULL" : " IS NULL";
    }

    void print(const BetweenExpr& e) {
        expr(*e.operand, kPrecPredicate);
        out += e.negated ? " NOT BETWEEN " : " BETWEEN ";
        expr(*e.low, kPrecAdditive);
        out += " AND ";
        expr(*e.high, kPrecAdditive);
    }

    void print(const InListExpr& e) {
        expr(*e.operand, kPrecPredicate);
        out += e.negated ? " NOT IN (" : " IN (";
        expr_list(e.items);
        out += ')';
    }

    void print(const InSubqueryExpr& e) {
        expr(*e.operand, kPrecPredicate);
        out += e.negated ? " NOT IN (" : " IN (";
        select(*e.query);
        out += ')';
    }

    void print(const LikeExpr& e) {
        expr(*e.operand, kPrecPredicate);
        out += e.negated ? " NOT LIKE " : " LIKE ";
        expr(*e.pattern, kPrecAdditive);
    }

    void print(const ExistsExpr& e) {
        out += "EXISTS (";
        select(*e.query);
        out += ')';
    }

    void print(const SubqueryExpr& e) {
        out += '(';
        select(*e.query);
        out += ')';
    }

    void print(const FunctionCall& call) {
        name(call.name);
        out += '(';
        if (call.star) {
            out += '*';
        } else {
            if (call.distinct) {
                out += "DISTINCT ";
            }
            expr_list(call.args);
        }
        out += ')';
    }

    void print(const CaseExpr& e) {
        out += "CASE";
        if (e.operand) {
            out += ' ';
            expr(**e.operand);
        }
        for (const WhenClause& when : e.whens) {
            out += " WHEN ";
            expr(*when.condition);
            out += " THEN ";
            expr(*when.result);
        }
        if (e.else_result) {
            out += " ELSE ";
            expr(**e.else_result);
        }
        out += " END";
    }

    void print(const CastExpr& e) {
        out += "CAST(";
        expr(*e.operand);
        out += " AS ";
        type(e.type);
        out += ')';
    }

    void table(const TableRef& ref) {
        std::visit([this](const auto& node) { print(node); }, ref.node);
    }

    void print(const NamedTable& t) {
        name(t.name);
        if (t.alias) {
            out += " AS ";
            name(*t.alias);
        }
    }

    void print(const DerivedTable& t) {
        out += '(';
        select(*t.query);
        out += ") AS ";
        name(t.alias);
    }

    void print(const JoinedTable& j) {
        table(*j.left);
        if (j.kind == JoinKind::cross) {
            out += " CROSS JOIN ";
        } else {
            out += ' ';
            out += to_string(j.kind);
            out += " JOIN ";
        }
        // The grammar builds left-deep trees; a join on the right needs explicit grouping.
        const bool group = std::holds_alternative<JoinedTable>(j.right->node);
        if (group) {
            out += '(';
        }
        table(*j.right);
        if (group) {
            out += ')';
        }
        if (const auto* on = std::get_if<JoinOn>(&j.condition)) {
            out += " ON ";
            expr(on->condition);
        } else if (const auto* using_ = std::get_if<JoinUsing>(&j.condition)) {
            out += " USING ";
            name_list(using_->columns);
        }
    }

    void select(const SelectStmt& s) {
        out += "SELECT ";
        if (s.distinct) {
            out += "DISTINCT ";
        }
        for (std::size_t i = 0; i < s.items.size(); ++i) {
            if (i > 0) {
                out += ", ";
            }
            if (const auto* wildcard = std::get_if<Wildcard>(&s.items[i])) {
                if (wildcard->table) {
                    name(*wildcard->table);
                    out += '.';
                }
                out += '*';
            } else {
                const auto& item = std::get<SelectExpr>(s.items[i]);
                expr(item.expr);
                if (item.alias) {
                    out += " AS ";
                    name(*item.alias);
                }
            }
        }
        if (s.from) {
            out += " FROM ";
            table(*s.from);
        }
        if (s.where) {
            out += " WHERE ";
            expr(*s.where);
        }
        if (!s.group_by.empty()) {
            out += " GROUP BY ";
            expr_list(s.group_by);
        }
        if (s.having) {
            out += " HAVING ";
            expr(*s.having);
        }
        if (!s.order_by.empty()) {
            out += " ORDER BY ";
            for (std::size_t i = 0; i < s.order_by.size(); ++i) {
                if (i > 0) {
                    out += ", ";
                }
                expr(s.order_by[i].expr);
                if (s.order_by[i].order == SortOrder::descending) {
                    out += " DESC";
                }
            }
        }
        if (s.limit) {
            out += " LIMIT ";
            expr(*s.limit);
        }
        if (s.offset) {
            out += " OFFSET ";
            expr(*s.offset);
        }
    }

    void print(const TransactionStmt& s) {
        switch (s.kind) {
            case TransactionStmt::Kind::begin:
                out += s.serializable ? "BEGIN ISOLATION LEVEL SERIALIZABLE" : "BEGIN";
                break;
            case TransactionStmt::Kind::commit: out += "COMMIT"; break;
            case TransactionStmt::Kind::rollback: out += "ROLLBACK"; break;
        }
    }

    void print(const CreateIndexStmt& s) {
        out += s.unique ? "CREATE UNIQUE INDEX " : "CREATE INDEX ";
        if (s.if_not_exists) {
            out += "IF NOT EXISTS ";
        }
        name(s.name);
        out += " ON ";
        name(s.table);
        out += ' ';
        name_list(s.columns);
    }

    void print(const CreateTableStmt& s) {
        out += "CREATE TABLE ";
        if (s.if_not_exists) {
            out += "IF NOT EXISTS ";
        }
        name(s.name);
        out += " (";
        bool first = true;
        const auto separator = [&] {
            if (!first) {
                out += ", ";
            }
            first = false;
        };
        for (const ColumnDef& column : s.columns) {
            separator();
            name(column.name);
            out += ' ';
            type(column.type);
            for (const ColumnConstraint& constraint : column.constraints) {
                out += ' ';
                std::visit([this](const auto& c) { column_constraint(c); }, constraint);
            }
        }
        for (const TableConstraint& constraint : s.constraints) {
            separator();
            if (constraint.name) {
                out += "CONSTRAINT ";
                name(*constraint.name);
                out += ' ';
            }
            std::visit([this](const auto& c) { table_constraint(c); }, constraint.node);
        }
        out += ')';
    }

    void column_constraint(const NotNullConstraint&) { out += "NOT NULL"; }
    void column_constraint(const PrimaryKeyConstraint&) { out += "PRIMARY KEY"; }
    void column_constraint(const UniqueConstraint&) { out += "UNIQUE"; }
    void column_constraint(const DefaultConstraint& c) {
        out += "DEFAULT ";  // The grammar takes a unary expression here.
        expr(c.value, kPrecUnary);
    }
    void column_constraint(const CheckConstraint& c) {
        out += "CHECK (";
        expr(c.condition);
        out += ')';
    }
    void column_constraint(const ReferencesConstraint& c) {
        out += "REFERENCES ";
        name(c.table);
        if (c.column) {
            out += " (";
            name(*c.column);
            out += ')';
        }
    }

    void table_constraint(const TablePrimaryKey& c) {
        out += "PRIMARY KEY ";
        name_list(c.columns);
    }
    void table_constraint(const TableUnique& c) {
        out += "UNIQUE ";
        name_list(c.columns);
    }
    void table_constraint(const TableCheck& c) {
        out += "CHECK (";
        expr(c.condition);
        out += ')';
    }
    void table_constraint(const TableForeignKey& c) {
        out += "FOREIGN KEY ";
        name_list(c.columns);
        out += " REFERENCES ";
        name(c.referenced_table);
        if (!c.referenced_columns.empty()) {
            out += ' ';
            name_list(c.referenced_columns);
        }
    }

    void print(const InsertStmt& s) {
        out += "INSERT INTO ";
        name(s.table);
        if (!s.columns.empty()) {
            out += ' ';
            name_list(s.columns);
        }
        if (const auto* values = std::get_if<ValuesSource>(&s.source)) {
            out += " VALUES ";
            for (std::size_t i = 0; i < values->rows.size(); ++i) {
                if (i > 0) {
                    out += ", ";
                }
                out += '(';
                expr_list(values->rows[i]);
                out += ')';
            }
        } else {
            out += ' ';
            select(std::get<SelectStmt>(s.source));
        }
    }

    void print(const UpdateStmt& s) {
        out += "UPDATE ";
        name(s.table);
        out += " SET ";
        for (std::size_t i = 0; i < s.assignments.size(); ++i) {
            if (i > 0) {
                out += ", ";
            }
            name(s.assignments[i].column);
            out += " = ";
            expr(s.assignments[i].value);
        }
        if (s.where) {
            out += " WHERE ";
            expr(*s.where);
        }
    }

    void print(const DeleteStmt& s) {
        out += "DELETE FROM ";
        name(s.table);
        if (s.where) {
            out += " WHERE ";
            expr(*s.where);
        }
    }

    void print(const SelectStmt& s) { select(s); }
};

}  // namespace

std::string to_sql(const Statement& statement, const PrintOptions& options) {
    Printer printer(options);
    std::visit([&printer](const auto& s) { printer.print(s); }, statement);
    return std::move(printer.out);
}

std::string to_sql(const SelectStmt& select, const PrintOptions& options) {
    Printer printer(options);
    printer.select(select);
    return std::move(printer.out);
}

std::string to_sql(const Expr& expr, const PrintOptions& options) {
    Printer printer(options);
    printer.expr(expr);
    return std::move(printer.out);
}

std::string to_sql(const TableRef& table, const PrintOptions& options) {
    Printer printer(options);
    printer.table(table);
    return std::move(printer.out);
}

std::string to_sql(const DataType& type) {
    Printer printer{PrintOptions{}};
    printer.type(type);
    return std::move(printer.out);
}

}  // namespace blackbox::storage::sql
