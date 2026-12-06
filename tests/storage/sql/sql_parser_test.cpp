#include "blackbox/storage/sql/parser.hpp"

#include <gtest/gtest.h>

#include <cstdint>
#include <limits>
#include <string>

namespace blackbox::storage::sql {
namespace {

Statement parse_ok(std::string_view sql) {
    SqlResult<Statement> result = parse_statement(sql);
    EXPECT_TRUE(result.ok()) << (result.ok() ? "" : format_error(result.error(), sql));
    return result.ok() ? std::move(result).value() : Statement{};
}

template <typename T>
T parse_as(std::string_view sql) {
    Statement statement = parse_ok(sql);
    EXPECT_TRUE(std::holds_alternative<T>(statement)) << sql;
    return std::holds_alternative<T>(statement) ? std::get<T>(std::move(statement)) : T{};
}

Expr expr_ok(std::string_view sql) {
    SqlResult<Expr> result = parse_expression(sql);
    EXPECT_TRUE(result.ok()) << (result.ok() ? "" : format_error(result.error(), sql));
    return result.ok() ? std::move(result).value() : Expr{};
}

SqlError parse_error(std::string_view sql) {
    SqlResult<Statement> result = parse_statement(sql);
    EXPECT_FALSE(result.ok()) << "expected a parse error for: " << sql;
    return result.ok() ? SqlError{} : result.error();
}

DataType simple(TypeName name) { return DataType{name, std::nullopt, std::nullopt}; }

/// Renders an expression fully parenthesised, which makes precedence visible.
std::string full(const Expr& expr) { return to_sql(expr, PrintOptions{true}); }

std::string shape(std::string_view sql) { return full(expr_ok(sql)); }

// ---------------------------------------------------------------------------------------------
// Expressions
// ---------------------------------------------------------------------------------------------

TEST(SqlParserExpr, Literals) {
    EXPECT_EQ(expr_ok("42").as<Literal>().value, (Literal{std::int64_t{42}}.value));
    EXPECT_EQ(expr_ok("1.25").as<Literal>(), Literal{1.25});
    EXPECT_EQ(expr_ok("'it''s'").as<Literal>(), Literal{std::string("it's")});
    EXPECT_EQ(expr_ok("X'00fF10'").as<Literal>(), (Literal{std::vector<std::uint8_t>{0x00, 0xFF, 0x10}}));
    EXPECT_EQ(expr_ok("x''").as<Literal>(), Literal{std::vector<std::uint8_t>{}});
    EXPECT_EQ(expr_ok("NULL").as<Literal>(), Literal{NullValue{}});
    EXPECT_EQ(expr_ok("true").as<Literal>(), Literal{true});
    EXPECT_EQ(expr_ok("FALSE").as<Literal>(), Literal{false});
}

TEST(SqlParserExpr, IntegerRangeAndNegativeFolding) {
    EXPECT_EQ(expr_ok("9223372036854775807").as<Literal>(),
              Literal{std::numeric_limits<std::int64_t>::max()});
    EXPECT_EQ(expr_ok("-9223372036854775808").as<Literal>(),
              Literal{std::numeric_limits<std::int64_t>::min()});
    EXPECT_EQ(expr_ok("-7").as<Literal>(), Literal{std::int64_t{-7}});
    EXPECT_EQ(expr_ok("-2.5").as<Literal>(), Literal{-2.5});

    EXPECT_EQ(parse_expression("9223372036854775808").error().code, SqlErrc::invalid_number);
    EXPECT_EQ(parse_expression("-9223372036854775809").error().code, SqlErrc::invalid_number);
    EXPECT_EQ(parse_expression("99999999999999999999999").error().code, SqlErrc::invalid_number);
    EXPECT_EQ(parse_expression("1e999").error().code, SqlErrc::invalid_number);

    // Negation of a non-literal stays a UnaryExpr; `- (5)` is not folded.
    const Expr negated = expr_ok("-a");
    ASSERT_TRUE(negated.is<UnaryExpr>());
    EXPECT_EQ(negated.as<UnaryExpr>().op, UnaryOp::negate);
    EXPECT_TRUE(expr_ok("-(5)").is<UnaryExpr>());
    EXPECT_EQ(shape("- - 5"), "(-(-5))");
    EXPECT_EQ(shape("+5"), "(+(5))");
}

TEST(SqlParserExpr, ColumnsParametersAndNames) {
    EXPECT_EQ(expr_ok("Col").as<ColumnRef>(), (ColumnRef{std::nullopt, "col"}));
    EXPECT_EQ(expr_ok("T.\"MyCol\"").as<ColumnRef>(), (ColumnRef{std::string("t"), "MyCol"}));
    EXPECT_EQ(expr_ok("\"a\"\"b\"").as<ColumnRef>(), (ColumnRef{std::nullopt, "a\"b"}));
    EXPECT_EQ(expr_ok("key").as<ColumnRef>().column, "key");  // contextual word

    const Expr params = expr_ok("? + ? * ?");
    EXPECT_EQ(full(params), "(? + (? * ?))");
    const auto& add = params.as<BinaryExpr>();
    EXPECT_EQ(add.lhs->as<Parameter>().index, 1U);
    EXPECT_EQ(add.rhs->as<BinaryExpr>().lhs->as<Parameter>().index, 2U);
    EXPECT_EQ(add.rhs->as<BinaryExpr>().rhs->as<Parameter>().index, 3U);
}

TEST(SqlParserExpr, Precedence) {
    EXPECT_EQ(shape("1 + 2 * 3"), "(1 + (2 * 3))");
    EXPECT_EQ(shape("1 - 2 - 3"), "((1 - 2) - 3)");
    EXPECT_EQ(shape("a / b % c"), "((a / b) % c)");
    EXPECT_EQ(shape("a || b * c"), "((a || b) * c)");  // || binds tighter than *
    EXPECT_EQ(shape("-a * b"), "((-a) * b)");
    EXPECT_EQ(shape("a + b = c * d"), "((a + b) = (c * d))");
    EXPECT_EQ(shape("a = 1 OR b = 2 AND c = 3"), "((a = 1) OR ((b = 2) AND (c = 3)))");
    EXPECT_EQ(shape("NOT a = 1 AND b"), "((NOT (a = 1)) AND b)");
    EXPECT_EQ(shape("NOT NOT a"), "(NOT (NOT a))");
    EXPECT_EQ(shape("(a OR b) AND c"), "((a OR b) AND c)");
    EXPECT_EQ(shape("a < b <> c"), "((a < b) <> c)");
    EXPECT_EQ(shape("a != b"), "(a <> b)");
}

TEST(SqlParserExpr, LogicalChainsAreNary) {
    const Expr chain = expr_ok("a AND b AND c OR d OR e AND f");
    ASSERT_TRUE(chain.is<LogicalExpr>());
    const auto& top = chain.as<LogicalExpr>();
    EXPECT_EQ(top.op, LogicalOp::logical_or);
    ASSERT_EQ(top.operands.size(), 3U);
    EXPECT_EQ(top.operands[0].as<LogicalExpr>().operands.size(), 3U);
    EXPECT_TRUE(top.operands[1].is<ColumnRef>());
    EXPECT_EQ(top.operands[2].as<LogicalExpr>().op, LogicalOp::logical_and);
    EXPECT_EQ(full(chain), "((a AND b AND c) OR d OR (e AND f))");

    // Explicit grouping is kept, not flattened.
    const Expr grouped = expr_ok("(a AND b) AND c");
    EXPECT_EQ(grouped.as<LogicalExpr>().operands.size(), 2U);
    EXPECT_EQ(to_sql(grouped), "(a AND b) AND c");
}

TEST(SqlParserExpr, MinimalParenthesesKeepTheTreeShape) {
    const auto minimal = [](std::string_view sql) { return to_sql(expr_ok(sql)); };
    EXPECT_EQ(minimal("((1 + 2)) * 3"), "(1 + 2) * 3");
    EXPECT_EQ(minimal("1 + (2 * 3)"), "1 + 2 * 3");
    EXPECT_EQ(minimal("(1 - 2) - 3"), "1 - 2 - 3");
    EXPECT_EQ(minimal("1 - (2 - 3)"), "1 - (2 - 3)");
    EXPECT_EQ(minimal("(a = b) = c"), "a = b = c");
    EXPECT_EQ(minimal("a = (b = c)"), "a = (b = c)");
    EXPECT_EQ(minimal("NOT (a AND b)"), "NOT (a AND b)");
    EXPECT_EQ(minimal("NOT (a = b)"), "NOT a = b");
    EXPECT_EQ(minimal("(NOT a) = b"), "(NOT a) = b");
    EXPECT_EQ(minimal("a OR (b AND c)"), "a OR b AND c");
    EXPECT_EQ(minimal("(a OR b) AND c"), "(a OR b) AND c");
    EXPECT_EQ(minimal("-(a + b)"), "-(a + b)");
    EXPECT_EQ(minimal("-(-a)"), "- -a");
    EXPECT_EQ(minimal("-(5)"), "-(5)");
    EXPECT_EQ(minimal("(a IS NULL) = b"), "a IS NULL = b");
    EXPECT_EQ(minimal("a = (b IS NULL)"), "a = (b IS NULL)");
    EXPECT_EQ(minimal("a BETWEEN (b + 1) AND (c OR d)"), "a BETWEEN b + 1 AND (c OR d)");
    EXPECT_EQ(minimal("(a || b) * c"), "a || b * c");
}

TEST(SqlParserExpr, Predicates) {
    EXPECT_EQ(shape("a IS NULL"), "(a IS NULL)");
    EXPECT_EQ(shape("a + 1 IS NOT NULL"), "((a + 1) IS NOT NULL)");
    EXPECT_EQ(shape("a BETWEEN 1 AND 10 AND b"), "((a BETWEEN 1 AND 10) AND b)");
    EXPECT_EQ(shape("a NOT BETWEEN b - 1 AND b + 1"), "(a NOT BETWEEN (b - 1) AND (b + 1))");
    EXPECT_EQ(shape("a IN (1, 2, 3)"), "(a IN (1, 2, 3))");
    EXPECT_EQ(shape("a NOT IN ('x')"), "(a NOT IN ('x'))");
    EXPECT_EQ(shape("name LIKE 'a%' OR name NOT LIKE '_b'"), "((name LIKE 'a%') OR (name NOT LIKE '_b'))");

    const Expr in = expr_ok("x NOT IN (1, y)");
    ASSERT_TRUE(in.is<InListExpr>());
    EXPECT_TRUE(in.as<InListExpr>().negated);
    EXPECT_EQ(in.as<InListExpr>().items.size(), 2U);
}

TEST(SqlParserExpr, SubqueriesFunctionsCaseCast) {
    const Expr in_sub = expr_ok("id IN (SELECT user_id FROM orders)");
    ASSERT_TRUE(in_sub.is<InSubqueryExpr>());
    EXPECT_FALSE(in_sub.as<InSubqueryExpr>().negated);

    const Expr not_exists = expr_ok("NOT EXISTS (SELECT 1 FROM t)");
    ASSERT_TRUE(not_exists.is<UnaryExpr>());
    EXPECT_TRUE(not_exists.as<UnaryExpr>().operand->is<ExistsExpr>());

    EXPECT_TRUE(expr_ok("(SELECT max(x) FROM t) + 1").as<BinaryExpr>().lhs->is<SubqueryExpr>());

    const Expr count_star = expr_ok("COUNT(*)");
    EXPECT_EQ(count_star.as<FunctionCall>(), (FunctionCall{"count", {}, false, true}));
    const Expr count_distinct = expr_ok("count(DISTINCT a)");
    EXPECT_TRUE(count_distinct.as<FunctionCall>().distinct);
    EXPECT_EQ(count_distinct.as<FunctionCall>().args.size(), 1U);
    EXPECT_EQ(expr_ok("now()").as<FunctionCall>().args.size(), 0U);
    EXPECT_EQ(expr_ok("coalesce(a, b, 0)").as<FunctionCall>().args.size(), 3U);

    const Expr searched = expr_ok("CASE WHEN a > 0 THEN 'pos' WHEN a < 0 THEN 'neg' ELSE 'zero' END");
    const auto& c = searched.as<CaseExpr>();
    EXPECT_FALSE(c.operand.has_value());
    EXPECT_EQ(c.whens.size(), 2U);
    ASSERT_TRUE(c.else_result.has_value());
    EXPECT_EQ((*c.else_result)->as<Literal>(), Literal{std::string("zero")});
    EXPECT_TRUE(expr_ok("CASE x WHEN 1 THEN 2 END").as<CaseExpr>().operand.has_value());

    const Expr cast = expr_ok("CAST(a AS VARCHAR(20))");
    EXPECT_EQ(cast.as<CastExpr>().type, (DataType{TypeName::varchar, 20U, std::nullopt}));
}

TEST(SqlParserExpr, PositionsPointAtExpressionStart) {
    const Expr e = expr_ok("a +\n  b");
    EXPECT_EQ(e.pos, (SourcePos{1, 1, 0}));
    EXPECT_EQ(e.as<BinaryExpr>().rhs->pos, (SourcePos{2, 3, 6}));
}

TEST(SqlParserExpr, Errors) {
    EXPECT_EQ(parse_expression("a +").error().message, "expected expression, found end of input");
    EXPECT_EQ(parse_expression("a IN ()").error().code, SqlErrc::unexpected_token);
    EXPECT_EQ(parse_expression("a NOT b").error().code, SqlErrc::unexpected_token);
    EXPECT_EQ(parse_expression("a IS 1").error().code, SqlErrc::unexpected_token);
    EXPECT_EQ(parse_expression("CASE END").error().code, SqlErrc::unexpected_token);
    EXPECT_EQ(parse_expression("t.*").error().code, SqlErrc::unexpected_token);
    EXPECT_EQ(parse_expression("(a").error().code, SqlErrc::unexpected_token);
    EXPECT_EQ(parse_expression("CAST(a AS widget)").error().code, SqlErrc::invalid_type);
    const SqlError keyword = parse_expression("1 + FROM").error();
    EXPECT_EQ(keyword.message, "expected expression, found reserved keyword FROM");
    EXPECT_EQ(keyword.pos.column, 5U);
}

// ---------------------------------------------------------------------------------------------
// CREATE TABLE
// ---------------------------------------------------------------------------------------------

TEST(SqlParserCreate, ColumnsTypesAndConstraints) {
    const auto stmt = parse_as<CreateTableStmt>(R"(
        CREATE TABLE IF NOT EXISTS Users (
            id        BIGINT PRIMARY KEY,
            email     VARCHAR(255) NOT NULL UNIQUE,
            name      CHARACTER VARYING(40),
            code      CHAR(3) DEFAULT 'abc',
            balance   DECIMAL(12, 2) DEFAULT -0 CHECK (balance >= 0),
            ratio     DOUBLE PRECISION,
            score     float,
            active    BOOLEAN DEFAULT TRUE,
            avatar    BLOB,
            born      DATE,
            created   TIMESTAMP DEFAULT now(),
            team_id   INT REFERENCES teams (id),
            "Key"     text
        );)");
    EXPECT_EQ(stmt.name, "users");
    EXPECT_TRUE(stmt.if_not_exists);
    ASSERT_EQ(stmt.columns.size(), 13U);
    EXPECT_TRUE(stmt.constraints.empty());

    EXPECT_EQ(stmt.columns[0].type, simple(TypeName::bigint));
    EXPECT_EQ(stmt.columns[0].constraints, std::vector<ColumnConstraint>{PrimaryKeyConstraint{}});
    EXPECT_EQ(stmt.columns[1].type, (DataType{TypeName::varchar, 255U, std::nullopt}));
    EXPECT_EQ(stmt.columns[1].constraints, (std::vector<ColumnConstraint>{NotNullConstraint{}, UniqueConstraint{}}));
    EXPECT_EQ(stmt.columns[2].type, (DataType{TypeName::varchar, 40U, std::nullopt}));
    EXPECT_EQ(stmt.columns[3].type, (DataType{TypeName::char_, 3U, std::nullopt}));
    EXPECT_EQ(std::get<DefaultConstraint>(stmt.columns[3].constraints[0]).value.as<Literal>(),
              Literal{std::string("abc")});
    EXPECT_EQ(stmt.columns[4].type, (DataType{TypeName::decimal, 12U, 2U}));
    ASSERT_EQ(stmt.columns[4].constraints.size(), 2U);
    EXPECT_TRUE(std::holds_alternative<CheckConstraint>(stmt.columns[4].constraints[1]));
    EXPECT_EQ(stmt.columns[5].type, simple(TypeName::double_precision));
    EXPECT_EQ(stmt.columns[6].type, simple(TypeName::double_precision));
    EXPECT_EQ(stmt.columns[7].type, simple(TypeName::boolean));
    EXPECT_EQ(stmt.columns[8].type, simple(TypeName::blob));
    EXPECT_EQ(stmt.columns[9].type, simple(TypeName::date));
    EXPECT_TRUE(std::get<DefaultConstraint>(stmt.columns[10].constraints[0]).value.is<FunctionCall>());
    EXPECT_EQ(stmt.columns[11].constraints,
              std::vector<ColumnConstraint>{(ReferencesConstraint{"teams", std::string("id")})});
    EXPECT_EQ(stmt.columns[12].name, "Key");
    EXPECT_EQ(stmt.columns[12].type, simple(TypeName::text));
}

TEST(SqlParserCreate, TableConstraints) {
    const auto stmt = parse_as<CreateTableStmt>(
        "CREATE TABLE order_items (order_id INT, line INT, sku TEXT, qty INT, "
        "PRIMARY KEY (order_id, line), CONSTRAINT uq_sku UNIQUE (order_id, sku), "
        "CHECK (qty > 0), FOREIGN KEY (order_id) REFERENCES orders (id), "
        "CONSTRAINT fk_sku FOREIGN KEY (sku) REFERENCES products)");
    ASSERT_EQ(stmt.columns.size(), 4U);
    ASSERT_EQ(stmt.constraints.size(), 5U);
    EXPECT_EQ(stmt.constraints[0], (TableConstraint{std::nullopt, TablePrimaryKey{{"order_id", "line"}}}));
    EXPECT_EQ(stmt.constraints[1], (TableConstraint{std::string("uq_sku"), TableUnique{{"order_id", "sku"}}}));
    EXPECT_TRUE(std::holds_alternative<TableCheck>(stmt.constraints[2].node));
    EXPECT_EQ(stmt.constraints[3].node,
              (decltype(stmt.constraints[3].node){TableForeignKey{{"order_id"}, "orders", {"id"}}}));
    EXPECT_EQ(stmt.constraints[4].name, std::optional<std::string>("fk_sku"));
    EXPECT_TRUE(std::get<TableForeignKey>(stmt.constraints[4].node).referenced_columns.empty());
}

TEST(SqlParserCreate, ContextualWordsAsNames) {
    const auto stmt = parse_as<CreateTableStmt>("CREATE TABLE if (key INT, text TEXT, precision DOUBLE)");
    EXPECT_EQ(stmt.name, "if");
    EXPECT_FALSE(stmt.if_not_exists);
    EXPECT_EQ(stmt.columns[0].name, "key");
    EXPECT_EQ(stmt.columns[1].name, "text");
    EXPECT_EQ(stmt.columns[2].name, "precision");
}

TEST(SqlParserCreate, CreateIndex) {
    const auto stmt = parse_as<CreateIndexStmt>("create unique index if not exists Idx on T (A, \"B\")");
    EXPECT_EQ(stmt, (CreateIndexStmt{"idx", "t", {"a", "B"}, true, true}));
    EXPECT_EQ(parse_error("CREATE INDEX ON t (a)").code, SqlErrc::unexpected_token);
    EXPECT_EQ(parse_error("CREATE INDEX i t (a)").code, SqlErrc::unexpected_token);
    EXPECT_EQ(parse_error("CREATE INDEX i ON t ()").code, SqlErrc::unexpected_token);
    EXPECT_EQ(parse_error("CREATE UNIQUE TABLE t (a INT)").message, "expected INDEX after CREATE UNIQUE, found TABLE");
    EXPECT_EQ(parse_error("CREATE VIEW v").message, "expected TABLE or INDEX after CREATE, found identifier 'VIEW'");
}

TEST(SqlParserCreate, Errors) {
    EXPECT_EQ(parse_error("CREATE TABLE t ()").code, SqlErrc::unexpected_token);
    EXPECT_EQ(parse_error("CREATE TABLE t (a)").code, SqlErrc::unexpected_token);
    EXPECT_EQ(parse_error("CREATE TABLE t (a widget)").code, SqlErrc::invalid_type);
    EXPECT_EQ(parse_error("CREATE TABLE t (a VARCHAR(0))").code, SqlErrc::invalid_type);
    EXPECT_EQ(parse_error("CREATE TABLE t (a VARCHAR(99999999999))").code, SqlErrc::invalid_type);
    EXPECT_EQ(parse_error("CREATE TABLE t (a DECIMAL(2, 5))").code, SqlErrc::invalid_type);
    EXPECT_EQ(parse_error("CREATE TABLE t (PRIMARY KEY (a))").code, SqlErrc::unexpected_token);
    EXPECT_EQ(parse_error("CREATE TABLE t (UNIQUE (a), b INT)").code, SqlErrc::unexpected_token);
    EXPECT_EQ(parse_error("CREATE TABLE t (a INT, FOREIGN KEY (a) REFERENCES u (x, y))").code,
              SqlErrc::arity_mismatch);
    EXPECT_EQ(parse_error("CREATE TABLE t (a INT NOT)").code, SqlErrc::unexpected_token);
    EXPECT_EQ(parse_error("CREATE TABLE t (a INT PRIMARY)").code, SqlErrc::unexpected_token);
    EXPECT_EQ(parse_error("CREATE TABLE IF NOT t (a INT)").code, SqlErrc::unexpected_token);

    const SqlError reserved = parse_error("CREATE TABLE t (select INT)");
    EXPECT_EQ(reserved.message,
              "expected column name or table constraint, found reserved keyword SELECT; quote it as \"select\" "
              "to use it as a name");
    EXPECT_TRUE(parse_statement("CREATE TABLE t (\"select\" INT)").ok());
    EXPECT_EQ(parse_as<CreateTableStmt>("CREATE TABLE t (a DECIMAL(5, 0))").columns[0].type,
              (DataType{TypeName::decimal, 5U, 0U}));
}

// ---------------------------------------------------------------------------------------------
// INSERT / UPDATE / DELETE
// ---------------------------------------------------------------------------------------------

TEST(SqlParserDml, InsertValues) {
    const auto stmt = parse_as<InsertStmt>("INSERT INTO t (a, b) VALUES (1, 'x'), (?, NULL)");
    EXPECT_EQ(stmt.table, "t");
    EXPECT_EQ(stmt.columns, (std::vector<std::string>{"a", "b"}));
    const auto& values = std::get<ValuesSource>(stmt.source);
    ASSERT_EQ(values.rows.size(), 2U);
    EXPECT_EQ(values.rows[1][0].as<Parameter>().index, 1U);
    EXPECT_EQ(values.rows[1][1].as<Literal>(), Literal{NullValue{}});

    const auto no_columns = parse_as<InsertStmt>("insert into t values (1)");
    EXPECT_TRUE(no_columns.columns.empty());
}

TEST(SqlParserDml, InsertSelect) {
    const auto stmt = parse_as<InsertStmt>("INSERT INTO archive SELECT * FROM t WHERE old");
    const auto& select = std::get<SelectStmt>(stmt.source);
    EXPECT_EQ(select.items, std::vector<SelectItem>{Wildcard{}});
    EXPECT_TRUE(select.where.has_value());
}

TEST(SqlParserDml, InsertErrors) {
    EXPECT_EQ(parse_error("INSERT INTO t VALUES (1, 2), (3)").code, SqlErrc::arity_mismatch);
    EXPECT_EQ(parse_error("INSERT INTO t (a) VALUES (1, 2)").code, SqlErrc::arity_mismatch);
    EXPECT_EQ(parse_error("INSERT INTO t VALUES ()").code, SqlErrc::unexpected_token);
    EXPECT_EQ(parse_error("INSERT t VALUES (1)").code, SqlErrc::unexpected_token);
    EXPECT_EQ(parse_error("INSERT INTO t").code, SqlErrc::unexpected_token);
}

TEST(SqlParserDml, Update) {
    const auto stmt = parse_as<UpdateStmt>("UPDATE accounts SET balance = balance - ?, touched = TRUE WHERE id = ?");
    EXPECT_EQ(stmt.table, "accounts");
    ASSERT_EQ(stmt.assignments.size(), 2U);
    EXPECT_EQ(stmt.assignments[0].column, "balance");
    EXPECT_EQ(full(stmt.assignments[0].value), "(balance - ?)");
    ASSERT_TRUE(stmt.where.has_value());
    EXPECT_EQ(stmt.where->as<BinaryExpr>().rhs->as<Parameter>().index, 2U);
    EXPECT_FALSE(parse_as<UpdateStmt>("UPDATE t SET a = 1").where.has_value());
    EXPECT_EQ(parse_error("UPDATE t SET").code, SqlErrc::unexpected_token);
    EXPECT_EQ(parse_error("UPDATE t SET a 1").code, SqlErrc::unexpected_token);
}

TEST(SqlParserDml, Delete) {
    const auto stmt = parse_as<DeleteStmt>("DELETE FROM sessions WHERE expires < 100");
    EXPECT_EQ(stmt.table, "sessions");
    EXPECT_EQ(full(*stmt.where), "(expires < 100)");
    EXPECT_FALSE(parse_as<DeleteStmt>("DELETE FROM t").where.has_value());
    EXPECT_EQ(parse_error("DELETE t").code, SqlErrc::unexpected_token);
}

// ---------------------------------------------------------------------------------------------
// SELECT
// ---------------------------------------------------------------------------------------------

TEST(SqlParserSelect, AllClauses) {
    const auto stmt = parse_as<SelectStmt>(
        "SELECT DISTINCT u.id, u.name AS who, count(*) n "
        "FROM users u "
        "WHERE u.active AND u.age >= 18 "
        "GROUP BY u.id, u.name "
        "HAVING count(*) > 1 "
        "ORDER BY n DESC, who ASC, u.id "
        "LIMIT 10 OFFSET 20");
    EXPECT_TRUE(stmt.distinct);
    ASSERT_EQ(stmt.items.size(), 3U);
    const auto& first = std::get<SelectExpr>(stmt.items[0]);
    EXPECT_EQ(first.expr.as<ColumnRef>(), (ColumnRef{std::string("u"), "id"}));
    EXPECT_FALSE(first.alias.has_value());
    EXPECT_EQ(std::get<SelectExpr>(stmt.items[1]).alias, std::optional<std::string>("who"));
    EXPECT_EQ(std::get<SelectExpr>(stmt.items[2]).alias, std::optional<std::string>("n"));

    ASSERT_TRUE(stmt.from.has_value());
    EXPECT_EQ(stmt.from->node, (decltype(stmt.from->node){NamedTable{"users", std::string("u")}}));
    EXPECT_EQ(full(*stmt.where), "(u.active AND (u.age >= 18))");
    EXPECT_EQ(stmt.group_by.size(), 2U);
    EXPECT_EQ(full(*stmt.having), "(count(*) > 1)");
    ASSERT_EQ(stmt.order_by.size(), 3U);
    EXPECT_EQ(stmt.order_by[0].order, SortOrder::descending);
    EXPECT_EQ(stmt.order_by[1].order, SortOrder::ascending);
    EXPECT_EQ(stmt.order_by[2].order, SortOrder::ascending);
    EXPECT_EQ(stmt.limit->as<Literal>(), Literal{std::int64_t{10}});
    EXPECT_EQ(stmt.offset->as<Literal>(), Literal{std::int64_t{20}});
}

TEST(SqlParserSelect, WildcardsAndNoFrom) {
    const auto stmt = parse_as<SelectStmt>("SELECT *, t.*, \"T\".* FROM t");
    EXPECT_EQ(stmt.items, (std::vector<SelectItem>{Wildcard{}, Wildcard{std::string("t")},
                                                   Wildcard{std::string("T")}}));
    const auto bare = parse_as<SelectStmt>("SELECT 1 + 1");
    EXPECT_FALSE(bare.from.has_value());
    EXPECT_FALSE(parse_as<SelectStmt>("SELECT ALL a FROM t").distinct);
}

TEST(SqlParserSelect, Joins) {
    const auto stmt = parse_as<SelectStmt>(
        "SELECT * FROM a "
        "JOIN b ON a.id = b.a_id "
        "INNER JOIN c USING (k) "
        "LEFT JOIN d ON TRUE "
        "LEFT OUTER JOIN e ON TRUE "
        "RIGHT JOIN f ON TRUE "
        "FULL OUTER JOIN g ON TRUE "
        "CROSS JOIN h, i");
    // Left-deep: the outermost join is the last one written.
    const std::vector<std::pair<JoinKind, std::string>> expected{
        {JoinKind::cross, "i"}, {JoinKind::cross, "h"}, {JoinKind::full, "g"}, {JoinKind::right, "f"},
        {JoinKind::left, "e"},  {JoinKind::left, "d"},  {JoinKind::inner, "c"}, {JoinKind::inner, "b"}};
    const TableRef* ref = &*stmt.from;
    for (const auto& [kind, table] : expected) {
        ASSERT_TRUE(std::holds_alternative<JoinedTable>(ref->node));
        const auto& join = std::get<JoinedTable>(ref->node);
        EXPECT_EQ(join.kind, kind) << table;
        EXPECT_EQ(std::get<NamedTable>(join.right->node).name, table);
        if (kind == JoinKind::cross) {
            EXPECT_TRUE(std::holds_alternative<NoJoinCondition>(join.condition));
        }
        ref = join.left.get();
    }
    EXPECT_EQ(std::get<NamedTable>(ref->node).name, "a");

    const TableRef* c_join = &*stmt.from;
    for (int hop = 0; hop < 6; ++hop) {  // i, h, g, f, e, d
        c_join = std::get<JoinedTable>(c_join->node).left.get();
    }
    EXPECT_EQ(std::get<JoinedTable>(c_join->node).condition, JoinCondition{JoinUsing{{"k"}}});
}

TEST(SqlParserSelect, DerivedTablesAndParenthesisedJoins) {
    const auto stmt = parse_as<SelectStmt>(
        "SELECT x.total FROM (SELECT sum(v) AS total FROM t) AS x "
        "JOIN (b JOIN c ON b.id = c.id) ON x.total = b.v");
    const auto& outer = std::get<JoinedTable>(stmt.from->node);
    const auto& derived = std::get<DerivedTable>(outer.left->node);
    EXPECT_EQ(derived.alias, "x");
    EXPECT_EQ(derived.query->items.size(), 1U);
    EXPECT_TRUE(std::holds_alternative<JoinedTable>(outer.right->node));

    EXPECT_EQ(std::get<DerivedTable>(parse_as<SelectStmt>("SELECT * FROM (SELECT 1) y").from->node).alias, "y");
    EXPECT_EQ(parse_error("SELECT * FROM (SELECT 1)").code, SqlErrc::unexpected_token);  // alias required
}

TEST(SqlParserSelect, Errors) {
    EXPECT_EQ(parse_error("SELECT").code, SqlErrc::unexpected_token);
    EXPECT_EQ(parse_error("SELECT a,").code, SqlErrc::unexpected_token);
    EXPECT_EQ(parse_error("SELECT a FROM").code, SqlErrc::unexpected_token);
    EXPECT_EQ(parse_error("SELECT * FROM a JOIN b").message, "expected ON or USING after joined table, found end of input");
    EXPECT_EQ(parse_error("SELECT * FROM a CROSS JOIN b ON TRUE").code, SqlErrc::unexpected_token);
    EXPECT_EQ(parse_error("SELECT * FROM a LEFT b").code, SqlErrc::unexpected_token);
    EXPECT_EQ(parse_error("SELECT a FROM t GROUP a").code, SqlErrc::unexpected_token);
    EXPECT_EQ(parse_error("SELECT a FROM t ORDER a").code, SqlErrc::unexpected_token);
    EXPECT_EQ(parse_error("SELECT a AS FROM t").code, SqlErrc::unexpected_token);
    EXPECT_EQ(parse_error("SELECT a FROM t WHERE").code, SqlErrc::unexpected_token);

    const SqlError trailing = parse_error("SELECT a FROM t garbage more");
    EXPECT_EQ(trailing.message, "expected end of input after statement, found identifier 'more'");
    EXPECT_EQ(trailing.pos.column, 25U);
}

// ---------------------------------------------------------------------------------------------
// Scripts and limits
// ---------------------------------------------------------------------------------------------

TEST(SqlParserScript, MultipleStatements) {
    const auto script = parse_script(R"(
        ;;
        CREATE TABLE t (a INT);
        INSERT INTO t VALUES (?);   -- parameters restart per statement
        UPDATE t SET a = ?;
        SELECT a FROM t;
        DELETE FROM t
    )");
    ASSERT_TRUE(script.ok()) << script.error().message;
    const auto& statements = script.value();
    ASSERT_EQ(statements.size(), 5U);
    EXPECT_TRUE(std::holds_alternative<CreateTableStmt>(statements[0]));
    EXPECT_EQ(std::get<ValuesSource>(std::get<InsertStmt>(statements[1]).source).rows[0][0].as<Parameter>().index,
              1U);
    EXPECT_EQ(std::get<UpdateStmt>(statements[2]).assignments[0].value.as<Parameter>().index, 1U);
    EXPECT_TRUE(std::holds_alternative<SelectStmt>(statements[3]));
    EXPECT_TRUE(std::holds_alternative<DeleteStmt>(statements[4]));

    EXPECT_TRUE(parse_script("").value().empty());
    EXPECT_TRUE(parse_script(" ; ; ").value().empty());
    EXPECT_EQ(parse_script("SELECT 1 SELECT 2").error().code, SqlErrc::unexpected_token);
    EXPECT_EQ(parse_script("SELECT 1; SELECT 'oops").error().code, SqlErrc::unterminated_string);
}

TEST(SqlParserScript, SingleStatementRules) {
    EXPECT_TRUE(parse_statement("SELECT 1;").ok());
    EXPECT_EQ(parse_error("SELECT 1; SELECT 2").code, SqlErrc::unexpected_token);
    EXPECT_EQ(parse_error("").message,
              "expected statement (CREATE, INSERT, UPDATE, DELETE, SELECT, BEGIN, COMMIT or ROLLBACK), found end of input");
    EXPECT_EQ(parse_error("DROP TABLE t").code, SqlErrc::unexpected_token);
    EXPECT_EQ(parse_error("SELECT 'a").code, SqlErrc::unterminated_string);
}

TEST(SqlParserLimits, NestingDepthIsBounded) {
    const auto nested = [](std::size_t depth) {
        return "SELECT " + std::string(depth, '(') + "1" + std::string(depth, ')');
    };
    ParserOptions options;
    options.max_depth = 64;
    // SELECT itself and the top-level expression take two levels.
    EXPECT_TRUE(parse_statement(nested(62), options).ok());
    EXPECT_EQ(parse_statement(nested(63), options).error().code, SqlErrc::nesting_too_deep);

    // The default limit is safe to hit, under sanitizers, with every recursive construct.
    const ParserOptions defaults;
    const std::size_t deep = defaults.max_depth + 10;
    EXPECT_EQ(parse_statement(nested(deep)).error().code, SqlErrc::nesting_too_deep);
    EXPECT_EQ(parse_statement(nested(100000)).error().code, SqlErrc::nesting_too_deep);

    std::string unary = "SELECT ";
    std::string nots = "SELECT ";
    std::string subqueries = "SELECT ";
    std::string calls = "SELECT ";
    for (std::size_t i = 0; i < deep; ++i) {
        unary += "- ";
        nots += "NOT ";
        subqueries += "(SELECT ";
        calls += "f(";
    }
    unary += "x";
    nots += "x";
    subqueries += "1" + std::string(deep, ')');
    calls += "1" + std::string(deep, ')');
    for (const std::string& sql : {unary, nots, subqueries, calls}) {
        EXPECT_EQ(parse_statement(sql).error().code, SqlErrc::nesting_too_deep) << sql.substr(0, 40);
    }

    // Just inside the default limit parses.
    EXPECT_TRUE(parse_statement(nested(defaults.max_depth - 2)).ok());

}

TEST(SqlParserLimits, TreeHeightIsBounded) {
    const auto chain = [](std::string_view op, std::size_t terms) {
        std::string sql = "SELECT 1";
        for (std::size_t i = 1; i < terms; ++i) {
            sql += op;
            sql += "1";
        }
        return sql;
    };
    const ParserOptions defaults;
    for (const std::string_view op : {" + ", " * ", " || ", " = ", " <> "}) {
        EXPECT_EQ(parse_statement(chain(op, 20000)).error().code, SqlErrc::nesting_too_deep) << op;
    }
    // AND / OR chains are flat n-ary nodes, so any length is fine.
    for (const std::string_view op : {" AND ", " OR "}) {
        SqlResult<Statement> flat = parse_statement(chain(op, 20000));
        ASSERT_TRUE(flat.ok()) << op;
        const auto& item = std::get<SelectExpr>(std::get<SelectStmt>(flat.value()).items[0]);
        EXPECT_EQ(item.expr.as<LogicalExpr>().operands.size(), 20000U);
    }

    std::string tables = "SELECT * FROM t0";
    for (int i = 1; i < 20000; ++i) {
        tables += ", t" + std::to_string(i);
    }
    EXPECT_EQ(parse_statement(tables).error().code, SqlErrc::nesting_too_deep);

    // The tallest accepted tree survives every recursive operation on it.
    const std::string tall = chain(" - ", defaults.max_height - 10);
    SqlResult<Statement> parsed = parse_statement(tall);
    ASSERT_TRUE(parsed.ok()) << parsed.error().message;
    const Statement copy = parsed.value();
    EXPECT_EQ(copy, parsed.value());
    const std::string printed = to_sql(copy);
    EXPECT_EQ(parse_statement(printed).value(), copy);

    // Wide, flat lists do not add height.
    std::string wide = "SELECT a FROM t WHERE a IN (0";
    for (int i = 1; i < 50000; ++i) {
        wide += ", " + std::to_string(i);
    }
    wide += ")";
    EXPECT_TRUE(parse_statement(wide).ok());
}

}  // namespace
}  // namespace blackbox::storage::sql
