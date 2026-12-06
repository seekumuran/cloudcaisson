#include "blackbox/nl2sql/compiler.hpp"

#include "blackbox/saga/idempotency.hpp"
#include "blackbox/storage/sql/binder.hpp"
#include "blackbox/storage/sql/parser.hpp"
#include "semantic.hpp"

namespace blackbox::nl2sql {

namespace sql = storage::sql;

Compiler::Compiler(const sql::Catalog& catalog, Annotations annotations, DataSecurityPolicy policy,
                   CompilerOptions options)
    : catalog_(catalog), annotations_(std::move(annotations)), policy_(std::move(policy)), options_(options) {}

Compiler::~Compiler() = default;

Result<std::shared_ptr<const SemanticModel>> Compiler::model() const {
    const std::lock_guard lock(mutex_);
    if (model_ && model_->version() == catalog_.version()) {
        return model_;
    }
    Result<std::shared_ptr<const SemanticModel>> built = SemanticModel::build(catalog_, annotations_);
    if (auto* fresh = std::get_if<std::shared_ptr<const SemanticModel>>(&built)) {
        model_ = *fresh;
    }
    return built;
}

namespace {

sql::Expr column(const IrQuery& ir, const IrColumn& c) {
    return sql::Expr{sql::ColumnRef{ir.sources[c.source].alias, c.name}, {}};
}

sql::Expr call(std::string name, std::vector<sql::Expr> args) {
    return sql::Expr{sql::FunctionCall{std::move(name), std::move(args), false, false}, {}};
}

sql::Expr measure_expr(const IrQuery& ir, const IrMeasure& m) {
    sql::FunctionCall f;
    switch (m.aggregate) {
        case Aggregate::count:
            f.name = "count";
            if (m.column) {
                f.args.push_back(column(ir, *m.column));
            } else {
                f.star = true;
            }
            break;
        case Aggregate::count_distinct:
            f.name = "count";
            f.distinct = true;
            f.args.push_back(column(ir, *m.column));
            break;
        case Aggregate::sum: f.name = "sum"; f.args.push_back(column(ir, *m.column)); break;
        case Aggregate::avg: f.name = "avg"; f.args.push_back(column(ir, *m.column)); break;
        case Aggregate::min: f.name = "min"; f.args.push_back(column(ir, *m.column)); break;
        case Aggregate::max: f.name = "max"; f.args.push_back(column(ir, *m.column)); break;
    }
    return sql::Expr{std::move(f), {}};
}

sql::Expr predicate(const IrQuery& ir, const IrPredicate& p, ParameterTable& params) {
    sql::Expr subject = p.case_insensitive ? call("lower", {column(ir, p.column)}) : column(ir, p.column);
    const auto value = [&](std::size_t i) { return params.add(p.values.at(i)); };
    const auto binary = [&](sql::BinaryOp op) {
        return sql::Expr{sql::BinaryExpr{op, std::move(subject), value(0)}, {}};
    };
    const auto like = [&](std::string pattern) {
        return sql::Expr{sql::LikeExpr{std::move(subject), params.add(sql::Value{std::move(pattern)}), false}, {}};
    };
    switch (p.op) {
        case CompareOp::eq: return binary(sql::BinaryOp::eq);
        case CompareOp::ne: return binary(sql::BinaryOp::neq);
        case CompareOp::lt: return binary(sql::BinaryOp::lt);
        case CompareOp::le: return binary(sql::BinaryOp::lt_eq);
        case CompareOp::gt: return binary(sql::BinaryOp::gt);
        case CompareOp::ge: return binary(sql::BinaryOp::gt_eq);
        case CompareOp::between: {
            sql::Expr low = value(0);
            sql::Expr high = value(1);
            return sql::Expr{sql::BetweenExpr{std::move(subject), std::move(low), std::move(high), false}, {}};
        }
        case CompareOp::in:
        case CompareOp::not_in: {
            sql::InListExpr in;
            in.operand = std::move(subject);
            for (std::size_t i = 0; i < p.values.size(); ++i) {
                in.items.push_back(value(i));
            }
            in.negated = p.op == CompareOp::not_in;
            return sql::Expr{std::move(in), {}};
        }
        case CompareOp::contains: return like("%" + std::get<std::string>(p.values.at(0)) + "%");
        case CompareOp::starts_with: return like(std::get<std::string>(p.values.at(0)) + "%");
        case CompareOp::ends_with: return like("%" + std::get<std::string>(p.values.at(0)));
        case CompareOp::is_null: return sql::Expr{sql::IsNullExpr{std::move(subject), false}, {}};
        case CompareOp::is_not_null: return sql::Expr{sql::IsNullExpr{std::move(subject), true}, {}};
    }
    return sql::Expr{sql::IsNullExpr{std::move(subject), false}, {}};
}

}  // namespace

sql::SelectStmt Compiler::emit(const IrQuery& ir, ParameterTable& parameters) const {
    sql::SelectStmt s;
    s.distinct = ir.distinct;
    if (ir.all_columns) {
        s.items.emplace_back(sql::Wildcard{ir.sources.front().alias});
    }
    for (const IrOutput& o : ir.outputs) {
        s.items.emplace_back(sql::SelectExpr{column(ir, o.column), o.label});
    }
    for (const IrMeasure& m : ir.measures) {
        s.items.emplace_back(sql::SelectExpr{measure_expr(ir, m), m.label});
    }

    sql::TableRef from{sql::NamedTable{ir.sources.front().table, ir.sources.front().alias}};
    for (const IrJoin& j : ir.joins) {
        std::vector<sql::Expr> on;
        const auto to_schema = catalog_.find_table(ir.sources[j.to].table);
        const auto from_schema = catalog_.find_table(ir.sources[j.from].table);
        for (std::size_t k = 0; k < j.from_columns.size(); ++k) {
            sql::Expr lhs{sql::ColumnRef{ir.sources[j.to].alias, to_schema->columns[j.to_columns[k]].name}, {}};
            sql::Expr rhs{sql::ColumnRef{ir.sources[j.from].alias, from_schema->columns[j.from_columns[k]].name}, {}};
            on.push_back(sql::Expr{sql::BinaryExpr{sql::BinaryOp::eq, std::move(lhs), std::move(rhs)}, {}});
        }
        sql::Expr condition = on.size() == 1
                                  ? std::move(on.front())
                                  : sql::Expr{sql::LogicalExpr{sql::LogicalOp::logical_and, std::move(on)}, {}};
        sql::JoinedTable joined;
        joined.kind = j.left ? sql::JoinKind::left : sql::JoinKind::inner;
        joined.left = std::move(from);
        joined.right = sql::TableRef{sql::NamedTable{ir.sources[j.to].table, ir.sources[j.to].alias}};
        joined.condition = sql::JoinOn{std::move(condition)};
        from = sql::TableRef{std::move(joined)};
    }
    s.from = std::move(from);

    std::vector<sql::Expr> where;
    for (const IrPredicate& p : ir.predicates) {
        where.push_back(predicate(ir, p, parameters));
    }
    if (where.size() == 1) {
        s.where = std::move(where.front());
    } else if (where.size() > 1) {
        s.where = sql::Expr{sql::LogicalExpr{sql::LogicalOp::logical_and, std::move(where)}, {}};
    }
    if (!ir.measures.empty()) {
        for (const IrOutput& o : ir.outputs) {
            s.group_by.push_back(column(ir, o.column));
        }
    }
    for (const IrOrder& o : ir.order) {
        sql::OrderItem item;
        item.expr = o.column ? column(ir, *o.column) : measure_expr(ir, ir.measures.at(*o.measure));
        item.order = o.descending ? sql::SortOrder::descending : sql::SortOrder::ascending;
        s.order_by.push_back(std::move(item));
    }
    s.limit = sql::Expr{sql::Literal{static_cast<std::int64_t>(ir.limit)}, {}};
    return s;
}

Result<CompiledQuery> Compiler::finalize(sql::SelectStmt select, ParameterTable parameters,
                                         const SecurityContext& viewer, std::optional<IrQuery> ir) const {
    const std::uint64_t version = catalog_.version();
    if (auto invalid = validate(policy_, catalog_)) {
        return *invalid;
    }
    if (auto refused = secure_select(select, viewer, policy_, catalog_, parameters)) {
        return *refused;
    }
    std::optional<std::vector<sql::Value>> values = number_parameters(select, parameters);
    if (!values) {
        return Diagnostic{Errc::unsupported, "internal: a placeholder has no value", {}};
    }

    CompiledQuery out;
    out.sql = sql::to_sql(select);
    // The text a caller will run must be exactly the tree that was secured: re-parse it and
    // require the same SELECT, placeholders and all. This also makes emitting anything but a
    // single SELECT impossible.
    sql::SqlResult<sql::Statement> reparsed = sql::parse_statement(out.sql);
    if (!reparsed || !std::holds_alternative<sql::SelectStmt>(reparsed.value()) ||
        std::get<sql::SelectStmt>(reparsed.value()) != select) {
        return Diagnostic{Errc::unsupported, "internal: the generated SQL does not round-trip", {}};
    }
    sql::SqlResult<sql::BoundStatement> bound = sql::Binder(catalog_).bind(reparsed.value());
    if (!bound) {
        return Diagnostic{Errc::catalog_validation_failed,
                          "the query does not fit the live catalog: " + bound.error().message, {}};
    }
    if (bound.value().parameter_types.size() != values->size()) {
        return Diagnostic{Errc::unsupported, "internal: placeholder count mismatch", {}};
    }
    if (catalog_.version() != version) {
        return Diagnostic{Errc::stale_catalog, "the catalog changed while compiling; compile again", {}};
    }
    out.parameters = std::move(*values);
    out.columns = bound.value().plan.columns;
    out.ir = std::move(ir);
    out.catalog_version = version;

    saga::Sha256 hash;
    hash.update("bb-nl2sql/1\n" + std::to_string(version) + "\n" + out.sql + "\n");
    for (const sql::Value& v : out.parameters) {
        hash.update(sql::format_value(v) + "\n");
    }
    out.fingerprint = saga::to_hex(hash.finish());
    return out;
}

Result<CompiledQuery> Compiler::compile_intent(const Intent& intent, const SecurityContext& viewer,
                                               sql::Timestamp now) const {
    Result<IrQuery> ir = lower(intent, now);
    if (auto* error = std::get_if<Diagnostic>(&ir)) {
        return *error;
    }
    ParameterTable parameters;
    sql::SelectStmt select = emit(std::get<IrQuery>(ir), parameters);
    return finalize(std::move(select), std::move(parameters), viewer, std::move(std::get<IrQuery>(ir)));
}

Result<CompiledQuery> Compiler::compile_question(std::string_view question, const SecurityContext& viewer,
                                                 sql::Timestamp now) const {
    Result<Intent> intent = parse_question(question);
    if (auto* error = std::get_if<Diagnostic>(&intent)) {
        return *error;
    }
    return compile_intent(std::get<Intent>(intent), viewer, now);
}

Result<CompiledQuery> Compiler::compile_sql(std::string_view text, const SecurityContext& viewer) const {
    sql::SqlResult<sql::Statement> parsed = sql::parse_statement(text);
    if (!parsed) {
        return Diagnostic{Errc::not_understood, "not a valid statement: " + parsed.error().message, {}};
    }
    static constexpr std::string_view kKinds[] = {"CREATE TABLE", "INSERT", "UPDATE", "DELETE",
                                                  "SELECT",       "CREATE INDEX", "transaction control"};
    if (!std::holds_alternative<sql::SelectStmt>(parsed.value())) {
        return Diagnostic{Errc::mutation_blocked,
                          std::string(kKinds[parsed.value().index()]) + " statements are refused: only SELECT is compiled",
                          {}};
    }
    sql::SelectStmt select = std::get<sql::SelectStmt>(std::move(parsed).value());
    bool placeholders = false;
    std::optional<std::vector<sql::Value>> none = number_parameters(select, ParameterTable{});
    placeholders = !none.has_value();
    if (placeholders) {
        return Diagnostic{Errc::unsupported, "hand-written SQL may not contain '?' placeholders", {}};
    }
    return finalize(std::move(select), ParameterTable{}, viewer, std::nullopt);
}

Result<sql::QueryResult> execute(sql::Session& session, const sql::Catalog& catalog, const CompiledQuery& query) {
    if (catalog.version() != query.catalog_version) {
        return Diagnostic{Errc::stale_catalog,
                          "the catalog changed since this query was compiled (v" +
                              std::to_string(query.catalog_version) + " -> v" + std::to_string(catalog.version()) +
                              "); compile it again",
                          {}};
    }
    sql::SqlResult<sql::QueryResult> result = session.execute(query.sql, query.parameters);
    if (!result) {
        return Diagnostic{Errc::execution_failed, result.error().message, {}};
    }
    return std::move(result).value();
}

}  // namespace blackbox::nl2sql
