#include "blackbox/storage/sql/binder.hpp"
#include "blackbox/storage/sql/parser.hpp"

#include <gtest/gtest.h>

#include <ostream>
#include <random>
#include <string>

namespace blackbox::storage::sql {

// Readable gtest failure output for types (found by ADL; declared first for -Wmissing-declarations).
void PrintTo(const LogicalType& type, std::ostream* out);
void PrintTo(const LogicalType& type, std::ostream* out) { *out << to_string(type); }

namespace {

class SqlBinder : public ::testing::Test {
protected:
    void SetUp() override {
        ddl("CREATE TABLE users (id BIGINT PRIMARY KEY, name VARCHAR(40) NOT NULL, age SMALLINT CHECK (age >= 0), "
            "email TEXT UNIQUE, balance DECIMAL(10, 2) DEFAULT 0, created TIMESTAMP DEFAULT now())");
        ddl("CREATE TABLE orders (id BIGINT PRIMARY KEY, user_id BIGINT NOT NULL REFERENCES users, "
            "total DECIMAL(12, 2) NOT NULL, placed DATE, note TEXT)");
    }

    void ddl(std::string_view sql) {
        const BoundStatement bound = bind_ok(sql);
        const auto& create = bound.plan.as<LogicalCreateTable>();
        SqlResult<TableId> id = catalog.create_table(create.schema, create.if_not_exists);
        ASSERT_TRUE(id.ok()) << id.error().message;
    }

    BoundStatement bind_ok(std::string_view sql) {
        SqlResult<BoundStatement> result = plan_query(catalog, sql);
        EXPECT_TRUE(result.ok()) << (result.ok() ? "" : format_error(result.error(), sql));
        return result.ok() ? std::move(result).value() : BoundStatement{};
    }

    std::string plan(std::string_view sql) { return explain(bind_ok(sql).plan); }

    SqlError bind_error(std::string_view sql) {
        SqlResult<BoundStatement> result = plan_query(catalog, sql);
        EXPECT_FALSE(result.ok()) << "expected a bind error for: " << sql << "\n"
                                  << (result.ok() ? explain(result.value().plan) : "");
        return result.ok() ? SqlError{} : result.error();
    }

    SqlErrc code(std::string_view sql) { return bind_error(sql).code; }

    Catalog catalog;
};

// ---------------------------------------------------------------------------------------------
// SELECT
// ---------------------------------------------------------------------------------------------

TEST_F(SqlBinder, SimpleSelectIsTyped) {
    const BoundStatement bound = bind_ok("SELECT name, age + 1 AS next, balance * 2 FROM users WHERE age > 18");
    EXPECT_EQ(explain(bound.plan),
              "Project [users.name AS name, (CAST(users.age AS INTEGER) + 1) AS next, "
              "(CAST(users.balance AS DECIMAL(12,2)) * 2.00) AS ?column?]\n"
              "  Filter (CAST(users.age AS INTEGER) > 18)\n"
              "    Scan users\n");
    ASSERT_EQ(bound.plan.columns.size(), 3U);
    EXPECT_EQ(bound.plan.columns[0].name, "name");
    EXPECT_EQ(bound.plan.columns[0].type, LogicalType::varchar(40));
    EXPECT_FALSE(bound.plan.columns[0].nullable);
    EXPECT_EQ(bound.plan.columns[1].type, LogicalType::of(TypeId::integer));
    EXPECT_TRUE(bound.plan.columns[1].nullable);
    EXPECT_EQ(bound.plan.columns[2].type, LogicalType::decimal(18, 4));
}

TEST_F(SqlBinder, WildcardsAndSelectWithoutFrom) {
    const BoundStatement star = bind_ok("SELECT * FROM users u");
    ASSERT_EQ(star.plan.columns.size(), 6U);
    EXPECT_EQ(star.plan.columns[5].name, "created");
    EXPECT_EQ(star.plan.columns[5].type, LogicalType::of(TypeId::timestamp));

    EXPECT_EQ(bind_ok("SELECT o.*, u.name FROM users u, orders o").plan.columns.size(), 6U);
    EXPECT_EQ(plan("SELECT 1 + 2.5, 'x' || 'y', NOT TRUE"),
              "Project [(1.0 + 2.5) AS ?column?, ('x' || 'y') AS ?column?, (NOT TRUE) AS ?column?]\n"
              "  Values ()\n");
}

TEST_F(SqlBinder, JoinsAggregationOrderingAndLimit) {
    EXPECT_EQ(plan("SELECT u.name, count(*) AS n FROM users u JOIN orders o ON o.user_id = u.id "
                   "GROUP BY u.name HAVING sum(o.total) > 100 ORDER BY n DESC LIMIT 10"),
              "Limit limit=10\n"
              "  Sort [n DESC]\n"
              "    Project [u.name AS name, count(*) AS n]\n"
              "      Filter (sum(o.total) > 100.00)\n"
              "        Aggregate groups=[u.name] aggregates=[count(*), sum(o.total)]\n"
              "          Join INNER ON (o.user_id = u.id)\n"
              "            Scan users AS u\n"
              "            Scan orders AS o\n");
}

TEST_F(SqlBinder, OuterJoinsMakeColumnsNullable) {
    const BoundStatement bound = bind_ok("SELECT u.name, o.total FROM users u LEFT JOIN orders o ON o.user_id = u.id");
    EXPECT_FALSE(bound.plan.columns[0].nullable);
    EXPECT_TRUE(bound.plan.columns[1].nullable);  // total is NOT NULL, but the LEFT JOIN may produce no match
    const BoundStatement right = bind_ok("SELECT u.name FROM users u RIGHT JOIN orders o ON o.user_id = u.id");
    EXPECT_TRUE(right.plan.columns[0].nullable);
}

TEST_F(SqlBinder, JoinUsingMergesColumns) {
    ddl("CREATE TABLE a (k INT, x TEXT)");
    ddl("CREATE TABLE b (k BIGINT, y TEXT)");
    EXPECT_EQ(plan("SELECT k, a.k, b.k FROM a JOIN b USING (k)"),
              "Project [a.k AS k, a.k AS k, b.k AS k]\n"
              "  Join INNER ON (CAST(a.k AS BIGINT) = b.k)\n"
              "    Scan a\n"
              "    Scan b\n");
    EXPECT_EQ(bind_ok("SELECT * FROM a JOIN b USING (k)").plan.columns.size(), 3U);  // k, x, y
    EXPECT_EQ(plan("SELECT k FROM a RIGHT JOIN b USING (k)"),
              "Project [b.k AS k]\n"
              "  Join RIGHT ON (CAST(a.k AS BIGINT) = b.k)\n"
              "    Scan a\n"
              "    Scan b\n");
    const BoundStatement full = bind_ok("SELECT * FROM a FULL JOIN b USING (k)");
    EXPECT_EQ(explain(full.plan),
              "Project [coalesce(a.k, b.k) AS k, a.x AS x, b.y AS y]\n"
              "  Join FULL ON (CAST(a.k AS BIGINT) = b.k)\n"
              "    Scan a\n"
              "    Scan b\n");
    EXPECT_EQ(full.plan.columns[0].type, LogicalType::of(TypeId::bigint));
    EXPECT_EQ(code("SELECT * FROM a JOIN b USING (nope)"), SqlErrc::unknown_column);
    EXPECT_EQ(code("SELECT * FROM a JOIN b USING (k, k)"), SqlErrc::duplicate_column);
    EXPECT_EQ(code("SELECT * FROM a JOIN b USING (x)"), SqlErrc::unknown_column);  // x only in a
}

TEST_F(SqlBinder, GroupByPositionsAliasesAndExpressions) {
    EXPECT_EQ(plan("SELECT age / 10 AS decade, count(*) FROM users GROUP BY 1"),
              "Project [(CAST(users.age AS INTEGER) / 10) AS decade, count(*) AS count]\n"
              "  Aggregate groups=[(CAST(users.age AS INTEGER) / 10)] aggregates=[count(*)]\n"
              "    Scan users\n");
    EXPECT_EQ(plan("SELECT age / 10 AS decade, max(name) FROM users GROUP BY decade"),
              "Project [(CAST(users.age AS INTEGER) / 10) AS decade, max(users.name) AS max]\n"
              "  Aggregate groups=[(CAST(users.age AS INTEGER) / 10)] aggregates=[max(users.name)]\n"
              "    Scan users\n");
    // Expressions over grouped columns are fine; aggregates are deduplicated.
    EXPECT_EQ(plan("SELECT age + 1, sum(balance), sum(balance) * 2 FROM users GROUP BY age"),
              "Project [(CAST(users.age AS INTEGER) + 1) AS ?column?, sum(users.balance) AS sum, "
              "(sum(users.balance) * 2.00) AS ?column?]\n"
              "  Aggregate groups=[users.age] aggregates=[sum(users.balance)]\n"
              "    Scan users\n");
    // Aggregation without GROUP BY.
    EXPECT_EQ(plan("SELECT count(DISTINCT email), avg(age) FROM users"),
              "Project [count(DISTINCT users.email) AS count, avg(users.age) AS avg]\n"
              "  Aggregate groups=[] aggregates=[count(DISTINCT users.email), avg(users.age)]\n"
              "    Scan users\n");
}

TEST_F(SqlBinder, AggregateTypes) {
    const BoundStatement bound =
        bind_ok("SELECT count(*), sum(age), sum(balance), sum(1.5), avg(balance), min(name), max(created) FROM users");
    const auto& c = bound.plan.columns;
    EXPECT_EQ(c[0].type, LogicalType::of(TypeId::bigint));
    EXPECT_FALSE(c[0].nullable);
    EXPECT_EQ(c[1].type, LogicalType::of(TypeId::bigint));
    EXPECT_EQ(c[2].type, LogicalType::decimal(18, 2));
    EXPECT_EQ(c[3].type, LogicalType::of(TypeId::double_));
    EXPECT_EQ(c[4].type, LogicalType::of(TypeId::double_));
    EXPECT_EQ(c[5].type, LogicalType::varchar(40));
    EXPECT_EQ(c[6].type, LogicalType::of(TypeId::timestamp));
    EXPECT_TRUE(c[6].nullable);
}

TEST_F(SqlBinder, OrderByOutputsPositionsAndHiddenColumns) {
    EXPECT_EQ(plan("SELECT name AS who FROM users ORDER BY who, 1 DESC"),
              "Sort [who, who DESC]\n"
              "  Project [users.name AS who]\n"
              "    Scan users\n");
    // Sorting by something not selected projects it, sorts, then drops it.
    const BoundStatement hidden = bind_ok("SELECT name FROM users ORDER BY age DESC LIMIT 5 OFFSET 2");
    EXPECT_EQ(explain(hidden.plan),
              "Project [name]\n"
              "  Limit limit=5 offset=2\n"
              "    Sort [users.age DESC]\n"
              "      Project [users.name AS name, users.age]\n"
              "        Scan users\n");
    EXPECT_EQ(hidden.plan.columns.size(), 1U);
    EXPECT_EQ(plan("SELECT DISTINCT name FROM users ORDER BY name"),
              "Sort [name]\n"
              "  Distinct\n"
              "    Project [users.name AS name]\n"
              "      Scan users\n");
    EXPECT_EQ(code("SELECT DISTINCT name FROM users ORDER BY age"), SqlErrc::invalid_value);
    EXPECT_EQ(code("SELECT name FROM users ORDER BY 2"), SqlErrc::invalid_value);
    EXPECT_EQ(code("SELECT name, email AS name FROM users ORDER BY name"), SqlErrc::ambiguous_column);
    EXPECT_EQ(code("SELECT name FROM users ORDER BY count(*)"), SqlErrc::grouping_error);
}

TEST_F(SqlBinder, LimitValidation) {
    EXPECT_EQ(code("SELECT name FROM users LIMIT -1"), SqlErrc::invalid_value);
    EXPECT_EQ(code("SELECT name FROM users LIMIT 1.5"), SqlErrc::type_mismatch);
    EXPECT_EQ(code("SELECT name FROM users LIMIT 1 + 1"), SqlErrc::unsupported);
    EXPECT_EQ(code("SELECT name FROM users LIMIT age"), SqlErrc::unknown_column);
    const BoundStatement bound = bind_ok("SELECT name FROM users LIMIT ? OFFSET ?");
    EXPECT_EQ(bound.parameter_types,
              (std::vector<LogicalType>{LogicalType::of(TypeId::bigint), LogicalType::of(TypeId::bigint)}));
}

TEST_F(SqlBinder, Subqueries) {
    EXPECT_EQ(plan("SELECT name FROM users u WHERE EXISTS (SELECT 1 FROM orders o WHERE o.user_id = u.id)"),
              "Project [u.name AS name]\n"
              "  Filter EXISTS(subquery#1)\n"
              "    subquery#1:\n"
              "      Project [1 AS ?column?]\n"
              "        Filter (o.user_id = ^u.id)\n"
              "          Scan orders AS o\n"
              "    Scan users AS u\n");
    EXPECT_EQ(plan("SELECT name FROM users WHERE id IN (SELECT user_id FROM orders WHERE total > 10)"),
              "Project [users.name AS name]\n"
              "  Filter (users.id IN subquery#1)\n"
              "    subquery#1:\n"
              "      Project [orders.user_id AS user_id]\n"
              "        Filter (orders.total > 10.00)\n"
              "          Scan orders\n"
              "    Scan users\n");
    // Both sides are converted to the common type: the operand directly, the subquery's
    // column through an extra projection.
    EXPECT_EQ(plan("SELECT 1 FROM users WHERE age IN (SELECT total FROM orders)"),
              "Project [1 AS ?column?]\n"
              "  Filter (CAST(users.age AS DECIMAL(12,2)) IN subquery#1)\n"
              "    subquery#1:\n"
              "      Project [orders.total AS total]\n"
              "        Scan orders\n"
              "    Scan users\n");
    EXPECT_EQ(plan("SELECT 1 FROM orders WHERE total IN (SELECT age FROM users)"),
              "Project [1 AS ?column?]\n"
              "  Filter (orders.total IN subquery#1)\n"
              "    subquery#1:\n"
              "      Project [CAST(age AS DECIMAL(12,2)) AS age]\n"
              "        Project [users.age AS age]\n"
              "          Scan users\n"
              "    Scan orders\n");
    const BoundStatement scalar = bind_ok("SELECT (SELECT max(total) FROM orders) AS top");
    EXPECT_EQ(scalar.plan.columns[0].type, LogicalType::decimal(12, 2));
    EXPECT_TRUE(scalar.plan.columns[0].nullable);
    // Two levels of correlation.
    EXPECT_EQ(plan("SELECT 1 FROM users u WHERE EXISTS (SELECT 1 FROM orders o WHERE EXISTS "
                   "(SELECT 1 FROM orders p WHERE p.id = o.id AND p.user_id = u.id))"),
              "Project [1 AS ?column?]\n"
              "  Filter EXISTS(subquery#1)\n"
              "    subquery#1:\n"
              "      Project [1 AS ?column?]\n"
              "        Filter EXISTS(subquery#1)\n"
              "          subquery#1:\n"
              "            Project [1 AS ?column?]\n"
              "              Filter ((p.id = ^o.id) AND (p.user_id = ^^u.id))\n"
              "                Scan orders AS p\n"
              "          Scan orders AS o\n"
              "    Scan users AS u\n");
    EXPECT_EQ(code("SELECT name FROM users WHERE id IN (SELECT id, user_id FROM orders)"), SqlErrc::arity_mismatch);
    EXPECT_EQ(code("SELECT (SELECT id, total FROM orders)"), SqlErrc::arity_mismatch);
    EXPECT_EQ(code("SELECT name FROM users WHERE name IN (SELECT total FROM orders)"), SqlErrc::type_mismatch);
    EXPECT_EQ(code("SELECT u.name, (SELECT count(*) FROM orders o WHERE o.user_id = u.id) FROM users u "
                   "GROUP BY u.name"),
              SqlErrc::unsupported);
}

TEST_F(SqlBinder, DerivedTables) {
    const BoundStatement bound =
        bind_ok("SELECT t.n, t.who FROM (SELECT name AS who, count(*) AS n FROM users GROUP BY name) AS t "
                "WHERE t.n > 1");
    EXPECT_EQ(explain(bound.plan),
              "Project [t.n AS n, t.who AS who]\n"
              "  Filter (t.n > 1)\n"
              "    Project [users.name AS who, count(*) AS n]\n"
              "      Aggregate groups=[users.name] aggregates=[count(*)]\n"
              "        Scan users\n");
    EXPECT_EQ(bound.plan.columns[0].type, LogicalType::of(TypeId::bigint));
    // Derived tables cannot see the enclosing query (no LATERAL).
    EXPECT_EQ(code("SELECT * FROM users u, (SELECT u.id) AS x"), SqlErrc::unknown_table);
}

TEST_F(SqlBinder, ExpressionTyping) {
    EXPECT_EQ(plan("SELECT 1 FROM users WHERE created > '2024-01-01' AND name LIKE 'a%' AND email IS NOT NULL"),
              "Project [1 AS ?column?]\n"
              "  Filter ((users.created > TIMESTAMP '2024-01-01 00:00:00') AND (users.name LIKE 'a%') AND "
              "(users.email IS NOT NULL))\n"
              "    Scan users\n");
    EXPECT_EQ(plan("SELECT 1 FROM orders WHERE placed BETWEEN '2024-01-01' AND '2024-12-31'"),
              "Project [1 AS ?column?]\n"
              "  Filter (orders.placed BETWEEN DATE '2024-01-01' AND DATE '2024-12-31')\n"
              "    Scan orders\n");
    EXPECT_EQ(plan("SELECT CAST(age AS TEXT), CAST('12.345' AS DECIMAL(5, 2)), CAST(created AS DATE) FROM users"),
              "Project [CAST(users.age AS TEXT) AS age, 12.35 AS ?column?, CAST(users.created AS DATE) AS created]\n"
              "  Scan users\n");
    const BoundStatement mixed =
        bind_ok("SELECT CASE WHEN age < 18 THEN 'minor' WHEN age IS NULL THEN NULL ELSE name END, "
                "coalesce(age, id, 0), nullif(email, ''), lower(name), length(email), round(balance), "
                "abs(age), substr(name, 1, 3), now() FROM users");
    const auto& c = mixed.plan.columns;
    EXPECT_EQ(c[0].type, LogicalType::of(TypeId::text));
    EXPECT_TRUE(c[0].nullable);
    EXPECT_EQ(c[1].type, LogicalType::of(TypeId::bigint));
    EXPECT_FALSE(c[1].nullable);  // the last argument is never NULL
    EXPECT_EQ(c[2].type, LogicalType::of(TypeId::text));
    EXPECT_EQ(c[3].type, LogicalType::of(TypeId::text));
    EXPECT_EQ(c[4].type, LogicalType::of(TypeId::integer));
    EXPECT_EQ(c[5].type, LogicalType::decimal(8, 0));
    EXPECT_EQ(c[6].type, LogicalType::of(TypeId::smallint));
    EXPECT_EQ(c[7].type, LogicalType::of(TypeId::text));
    EXPECT_EQ(c[8].type, LogicalType::of(TypeId::timestamp));
    EXPECT_FALSE(c[8].nullable);

    EXPECT_EQ(plan("SELECT CASE age WHEN 1 THEN 'one' END FROM users"),
              "Project [CASE CAST(users.age AS INTEGER) WHEN 1 THEN 'one' END AS ?column?]\n"
              "  Scan users\n");
    EXPECT_EQ(bind_ok("SELECT -9223372036854775808, 2147483648, 2147483647").plan.columns[1].type,
              LogicalType::of(TypeId::bigint));
    EXPECT_EQ(bind_ok("SELECT 7 / 2, 7.0 / 2, balance / 2 FROM users").plan.columns[2].type,
              LogicalType::of(TypeId::double_));
}

TEST_F(SqlBinder, TypeErrors) {
    EXPECT_EQ(code("SELECT 1 FROM users WHERE name = 1"), SqlErrc::type_mismatch);
    EXPECT_EQ(code("SELECT 1 FROM users WHERE age"), SqlErrc::type_mismatch);
    EXPECT_EQ(code("SELECT 1 FROM users WHERE NOT name"), SqlErrc::type_mismatch);
    EXPECT_EQ(code("SELECT 1 FROM users WHERE id = 1 AND 5"), SqlErrc::type_mismatch);
    EXPECT_EQ(code("SELECT name + 1 FROM users"), SqlErrc::type_mismatch);
    EXPECT_EQ(code("SELECT -name FROM users"), SqlErrc::type_mismatch);
    EXPECT_EQ(code("SELECT age || 'x' FROM users"), SqlErrc::type_mismatch);
    EXPECT_EQ(code("SELECT 1.5 % 2"), SqlErrc::type_mismatch);
    EXPECT_EQ(code("SELECT age LIKE 'x' FROM users"), SqlErrc::type_mismatch);
    EXPECT_EQ(code("SELECT age IN (1, 'x') FROM users"), SqlErrc::type_mismatch);
    EXPECT_EQ(code("SELECT CASE WHEN TRUE THEN 1 ELSE 'x' END"), SqlErrc::type_mismatch);
    EXPECT_EQ(code("SELECT CAST(X'00' AS TEXT)"), SqlErrc::type_mismatch);
    EXPECT_EQ(code("SELECT CAST('abc' AS INT)"), SqlErrc::invalid_value);
    EXPECT_EQ(code("SELECT CAST(1 AS DECIMAL(20))"), SqlErrc::invalid_type);
    EXPECT_EQ(code("SELECT 1 FROM users WHERE created > '2024-02-30'"), SqlErrc::invalid_value);
    EXPECT_EQ(code("SELECT X'00' < X'01'"), SqlErrc::type_mismatch);

    const SqlError located = bind_error("SELECT 1\nFROM users\nWHERE id = 1 AND name = 1.5");
    EXPECT_EQ(located.pos.line, 3U);
    EXPECT_EQ(located.pos.column, 25U);  // the operand that does not fit (1.5)
}

TEST_F(SqlBinder, NameResolutionErrors) {
    EXPECT_EQ(code("SELECT * FROM nope"), SqlErrc::unknown_table);
    EXPECT_EQ(code("SELECT nope FROM users"), SqlErrc::unknown_column);
    EXPECT_EQ(code("SELECT users.nope FROM users"), SqlErrc::unknown_column);
    EXPECT_EQ(code("SELECT x.id FROM users"), SqlErrc::unknown_table);
    EXPECT_EQ(code("SELECT users.id FROM users u"), SqlErrc::unknown_table);  // the alias hides the name
    EXPECT_EQ(code("SELECT id FROM users, orders"), SqlErrc::ambiguous_column);
    EXPECT_EQ(code("SELECT * FROM users, users"), SqlErrc::duplicate_alias);
    EXPECT_EQ(code("SELECT * FROM users u JOIN orders u ON TRUE"), SqlErrc::duplicate_alias);
    EXPECT_EQ(code("SELECT x.* FROM users"), SqlErrc::unknown_table);
    EXPECT_EQ(code("SELECT *"), SqlErrc::unknown_table);
    EXPECT_EQ(code("SELECT nope(1)"), SqlErrc::unknown_function);
    EXPECT_EQ(code("SELECT lower('a', 'b')"), SqlErrc::invalid_arguments);
    EXPECT_EQ(code("SELECT lower(DISTINCT 'a')"), SqlErrc::invalid_arguments);
    EXPECT_EQ(code("SELECT sum(*) FROM users"), SqlErrc::invalid_arguments);
    EXPECT_TRUE(plan_query(catalog, "SELECT \"name\" FROM \"users\"").ok());
    EXPECT_EQ(code("SELECT \"Name\" FROM users"), SqlErrc::unknown_column);  // quoted names are exact
}

TEST_F(SqlBinder, AggregateErrors) {
    EXPECT_EQ(code("SELECT name, count(*) FROM users"), SqlErrc::grouping_error);
    EXPECT_EQ(code("SELECT * FROM users GROUP BY name"), SqlErrc::grouping_error);
    EXPECT_EQ(code("SELECT age FROM users GROUP BY name"), SqlErrc::grouping_error);
    EXPECT_EQ(code("SELECT name FROM users GROUP BY name HAVING age > 1"), SqlErrc::grouping_error);
    EXPECT_EQ(code("SELECT 1 FROM users WHERE count(*) > 1"), SqlErrc::aggregate_misuse);
    EXPECT_EQ(code("SELECT count(*) FROM users GROUP BY count(*)"), SqlErrc::aggregate_misuse);
    EXPECT_EQ(code("SELECT sum(count(*)) FROM users"), SqlErrc::aggregate_misuse);
    EXPECT_EQ(code("SELECT 1 FROM users u JOIN orders o ON count(*) > 0"), SqlErrc::aggregate_misuse);
    EXPECT_EQ(code("SELECT sum(name) FROM users"), SqlErrc::type_mismatch);
    EXPECT_EQ(code("SELECT 1 FROM users GROUP BY 3"), SqlErrc::invalid_value);
    const SqlError grouping = bind_error("SELECT name, count(*) FROM users");
    EXPECT_EQ(grouping.message,
              "column \"users.name\" must appear in the GROUP BY clause or be used in an aggregate function");
    EXPECT_EQ(grouping.pos.column, 8U);
}

TEST_F(SqlBinder, ParameterInference) {
    const BoundStatement bound = bind_ok(
        "SELECT name FROM users WHERE id = ? AND name LIKE ? AND age BETWEEN ? AND 30 AND created < ? "
        "AND balance + ? > 0 AND email IN (?, 'x')");
    EXPECT_EQ(bound.parameter_types,
              (std::vector<LogicalType>{LogicalType::of(TypeId::bigint), LogicalType::of(TypeId::text),
                                        LogicalType::of(TypeId::integer), LogicalType::of(TypeId::timestamp),
                                        LogicalType::decimal(10, 2), LogicalType::of(TypeId::text)}));
    const BoundStatement insert = bind_ok("INSERT INTO orders (id, user_id, total, placed) VALUES (?, ?, ?, ?)");
    EXPECT_EQ(insert.parameter_types,
              (std::vector<LogicalType>{LogicalType::of(TypeId::bigint), LogicalType::of(TypeId::bigint),
                                        LogicalType::decimal(12, 2), LogicalType::of(TypeId::date)}));
    EXPECT_EQ(bind_ok("SELECT CAST(? AS DATE)").parameter_types, std::vector<LogicalType>{LogicalType::of(TypeId::date)});
    EXPECT_EQ(bind_ok("SELECT upper(?)").parameter_types, std::vector<LogicalType>{LogicalType::of(TypeId::text)});

    EXPECT_EQ(code("SELECT ?"), SqlErrc::undetermined_parameter);
    EXPECT_EQ(code("SELECT ? = ?"), SqlErrc::undetermined_parameter);
    EXPECT_EQ(code("SELECT ? + ?"), SqlErrc::undetermined_parameter);
    EXPECT_EQ(code("SELECT -?"), SqlErrc::undetermined_parameter);
    EXPECT_EQ(bind_error("SELECT 1 WHERE ? IS NULL").message, "could not determine the type of parameter $1");
}

// ---------------------------------------------------------------------------------------------
// DML
// ---------------------------------------------------------------------------------------------

TEST_F(SqlBinder, InsertValuesFillsDefaults) {
    const BoundStatement bound = bind_ok("INSERT INTO users (name, id) VALUES ('ann', 1), ('bob', 2)");
    EXPECT_EQ(explain(bound.plan),
              "Insert into users checks=[(CAST(users.age AS INTEGER) >= 0)]\n"
              "  Values (1, 'ann', NULL, NULL, 0.00, now()), (2, 'bob', NULL, NULL, 0.00, now())\n");
    ASSERT_EQ(bound.plan.columns.size(), 1U);
    EXPECT_EQ(bound.plan.columns[0].name, "rows");
    const auto& insert = bound.plan.as<LogicalInsert>();
    const auto& rows = insert.input->as<LogicalValues>().rows;
    EXPECT_EQ(rows[0][0].type, LogicalType::of(TypeId::bigint));
    EXPECT_EQ(rows[0][1].type, LogicalType::varchar(40));
    EXPECT_EQ(rows[0][2].type, LogicalType::of(TypeId::smallint));
    EXPECT_EQ(rows[0][4].as<BoundConstant>().value, Value{(Decimal{0, 2})});

    EXPECT_EQ(plan("INSERT INTO orders VALUES (1, 1, 9.5, '2024-05-01', NULL)"),
              "Insert into orders\n"
              "  Values (1, 1, 9.50, DATE '2024-05-01', NULL)\n");
}

TEST_F(SqlBinder, InsertSelectConvertsColumns) {
    EXPECT_EQ(plan("INSERT INTO orders (id, user_id, total) SELECT id, id, age FROM users"),
              "Insert into orders\n"
              "  Project [id, id AS user_id, CAST(age AS DECIMAL(12,2)) AS total, NULL AS placed, NULL AS note]\n"
              "    Project [users.id AS id, users.id AS id, users.age AS age]\n"
              "      Scan users\n");
    EXPECT_EQ(code("INSERT INTO orders (id, user_id) SELECT id FROM users"), SqlErrc::arity_mismatch);
    EXPECT_EQ(code("INSERT INTO orders (id, user_id, total) SELECT id, id, name FROM users"),
              SqlErrc::type_mismatch);
}

TEST_F(SqlBinder, InsertErrors) {
    EXPECT_EQ(code("INSERT INTO nope VALUES (1)"), SqlErrc::unknown_table);
    EXPECT_EQ(code("INSERT INTO users (id, nope) VALUES (1, 2)"), SqlErrc::unknown_column);
    EXPECT_EQ(code("INSERT INTO users (id, id) VALUES (1, 2)"), SqlErrc::duplicate_column);
    EXPECT_EQ(code("INSERT INTO users VALUES (1, 'a')"), SqlErrc::arity_mismatch);
    EXPECT_EQ(code("INSERT INTO users (id) VALUES (1)"), SqlErrc::not_null_violation);  // name omitted
    EXPECT_EQ(code("INSERT INTO users (id, name) VALUES (1, NULL)"), SqlErrc::not_null_violation);
    EXPECT_EQ(code("INSERT INTO users (id, name, age) VALUES (1, 'a', 70000)"), SqlErrc::invalid_value);
    EXPECT_EQ(code("INSERT INTO users (id, name) VALUES (1, '" + std::string(41, 'x') + "')"),
              SqlErrc::invalid_value);
    EXPECT_EQ(code("INSERT INTO users (id, name) VALUES (1, 2)"), SqlErrc::type_mismatch);
    EXPECT_EQ(code("INSERT INTO users (id, name) VALUES (name, 'a')"), SqlErrc::unknown_column);
    EXPECT_EQ(code("INSERT INTO users (id, name) VALUES (count(*), 'a')"), SqlErrc::aggregate_misuse);
    EXPECT_EQ(code("INSERT INTO orders (id, user_id, total, placed) VALUES (1, 1, 1, '2024-13-01')"),
              SqlErrc::invalid_value);
    const SqlError located = bind_error("INSERT INTO users (id, name, age) VALUES (1, 'a', 1), (2, 'b', 99999)");
    EXPECT_EQ(located.pos.column, 64U);
    EXPECT_NE(located.message.find("column \"age\""), std::string::npos);
}

TEST_F(SqlBinder, UpdateAndDelete) {
    EXPECT_EQ(plan("UPDATE users SET balance = balance * 1.1, name = upper(name) WHERE id = 7"),
              "Update users set [balance = CAST((CAST(users.balance AS DOUBLE PRECISION) * 1.1) AS DECIMAL(10,2)), "
              "name = CAST(upper(users.name) AS VARCHAR(40))] checks=[(CAST(users.age AS INTEGER) >= 0)]\n"
              "  Filter (users.id = 7)\n"
              "    Scan users\n");
    EXPECT_EQ(plan("DELETE FROM orders WHERE placed < '2020-01-01' OR user_id IN (SELECT id FROM users WHERE age IS NULL)"),
              "Delete from orders\n"
              "  Filter ((orders.placed < DATE '2020-01-01') OR (orders.user_id IN subquery#1))\n"
              "    subquery#1:\n"
              "      Project [users.id AS id]\n"
              "        Filter (users.age IS NULL)\n"
              "          Scan users\n"
              "    Scan orders\n");
    EXPECT_EQ(plan("DELETE FROM orders"), "Delete from orders\n  Scan orders\n");
    EXPECT_EQ(code("UPDATE users SET nope = 1"), SqlErrc::unknown_column);
    EXPECT_EQ(code("UPDATE users SET age = 1, age = 2"), SqlErrc::duplicate_column);
    EXPECT_EQ(code("UPDATE users SET name = NULL"), SqlErrc::not_null_violation);
    EXPECT_EQ(code("UPDATE users SET age = 'x'"), SqlErrc::type_mismatch);
    EXPECT_EQ(code("UPDATE users SET age = 1 WHERE name"), SqlErrc::type_mismatch);
    EXPECT_EQ(code("UPDATE users SET age = sum(age)"), SqlErrc::aggregate_misuse);
    EXPECT_EQ(code("DELETE FROM nope"), SqlErrc::unknown_table);
}

// ---------------------------------------------------------------------------------------------
// DDL
// ---------------------------------------------------------------------------------------------

TEST_F(SqlBinder, CreateTablePlan) {
    const BoundStatement bound = bind_ok(
        "CREATE TABLE IF NOT EXISTS items (sku CHAR(8), store INT, qty INT NOT NULL DEFAULT 1 CHECK (qty > 0), "
        "price DECIMAL DEFAULT 0.5, owner BIGINT REFERENCES users (id), parent CHAR(8), parent_store INT, "
        "PRIMARY KEY (sku, store), UNIQUE (owner), "
        "CONSTRAINT fk_parent FOREIGN KEY (parent, parent_store) REFERENCES items (sku, store))");
    EXPECT_EQ(explain(bound.plan),
              "CreateTable items IF NOT EXISTS (sku CHAR(8) NOT NULL, store INTEGER NOT NULL, qty INTEGER NOT NULL "
              "DEFAULT 1, price DECIMAL(18,0) DEFAULT 0.5, owner BIGINT, parent CHAR(8), parent_store INTEGER) "
              "primary_key=(sku, store) unique=(owner) check=qty > 0 foreign_key=(owner)->table#1 "
              "foreign_key=(parent, parent_store)->self\n");
    EXPECT_TRUE(bound.plan.columns.empty());
}

TEST_F(SqlBinder, CreateTableErrors) {
    EXPECT_EQ(code("CREATE TABLE users (x INT)"), SqlErrc::duplicate_table);
    EXPECT_TRUE(plan_query(catalog, "CREATE TABLE IF NOT EXISTS users (x INT)").ok());
    EXPECT_EQ(code("CREATE TABLE t (a INT, a TEXT)"), SqlErrc::duplicate_column);
    EXPECT_EQ(code("CREATE TABLE t (a DECIMAL(19))"), SqlErrc::invalid_type);
    EXPECT_EQ(code("CREATE TABLE t (a INT PRIMARY KEY, b INT PRIMARY KEY)"), SqlErrc::invalid_constraint);
    EXPECT_EQ(code("CREATE TABLE t (a INT PRIMARY KEY, PRIMARY KEY (a))"), SqlErrc::invalid_constraint);
    EXPECT_EQ(code("CREATE TABLE t (a INT, PRIMARY KEY (b))"), SqlErrc::unknown_column);
    EXPECT_EQ(code("CREATE TABLE t (a INT, UNIQUE (a, a))"), SqlErrc::duplicate_column);
    EXPECT_EQ(code("CREATE TABLE t (a INT DEFAULT 'x')"), SqlErrc::type_mismatch);
    EXPECT_EQ(code("CREATE TABLE t (a SMALLINT DEFAULT 99999)"), SqlErrc::invalid_value);
    EXPECT_EQ(code("CREATE TABLE t (a INT, b INT DEFAULT a)"), SqlErrc::unknown_column);
    EXPECT_EQ(code("CREATE TABLE t (a INT DEFAULT ?)"), SqlErrc::unsupported);
    EXPECT_EQ(code("CREATE TABLE t (a INT DEFAULT (SELECT 1))"), SqlErrc::unsupported);
    EXPECT_EQ(code("CREATE TABLE t (a INT DEFAULT 1 DEFAULT 2)"), SqlErrc::invalid_constraint);
    EXPECT_EQ(code("CREATE TABLE t (a INT CHECK (a))"), SqlErrc::type_mismatch);
    EXPECT_EQ(code("CREATE TABLE t (a INT CHECK (b > 0))"), SqlErrc::unknown_column);
    EXPECT_EQ(code("CREATE TABLE t (a INT CHECK (count(*) > 0))"), SqlErrc::aggregate_misuse);
    EXPECT_EQ(code("CREATE TABLE t (a INT CHECK (a IN (SELECT id FROM users)))"), SqlErrc::unsupported);
    EXPECT_EQ(code("CREATE TABLE t (a INT, CONSTRAINT c CHECK (a > 0), CONSTRAINT c UNIQUE (a))"),
              SqlErrc::invalid_constraint);
    EXPECT_EQ(code("CREATE TABLE t (a INT REFERENCES nope)"), SqlErrc::unknown_table);
    EXPECT_EQ(code("CREATE TABLE t (a INT REFERENCES users (nope))"), SqlErrc::unknown_column);
    EXPECT_EQ(code("CREATE TABLE t (a TEXT REFERENCES users (name))"), SqlErrc::invalid_constraint);  // not a key
    EXPECT_EQ(code("CREATE TABLE t (a TEXT REFERENCES users)"), SqlErrc::type_mismatch);  // TEXT vs BIGINT id
    EXPECT_EQ(code("CREATE TABLE t (a INT, b INT, FOREIGN KEY (a, b) REFERENCES users)"), SqlErrc::arity_mismatch);
    EXPECT_EQ(code("CREATE TABLE t (a INT REFERENCES t)"), SqlErrc::invalid_constraint);  // t has no primary key
    EXPECT_TRUE(plan_query(catalog, "CREATE TABLE t (a INT PRIMARY KEY, b INT REFERENCES t)").ok());
    EXPECT_TRUE(plan_query(catalog, "CREATE TABLE t (e TEXT REFERENCES users (email))").ok());  // UNIQUE target
}

TEST_F(SqlBinder, CreateIndex) {
    EXPECT_EQ(plan("CREATE UNIQUE INDEX users_name_age ON users (name, age)"),
              "CreateUniqueIndex users_name_age on users (name, age)\n");
    const BoundStatement bound = bind_ok("CREATE INDEX IF NOT EXISTS orders_total ON orders (total)");
    const auto& create = bound.plan.as<LogicalCreateIndex>();
    EXPECT_EQ(create.index, (IndexSchema{"orders_total", {2}, false}));
    EXPECT_TRUE(create.if_not_exists);
    ASSERT_TRUE(catalog.create_index(create.table->name, create.index).ok());
    EXPECT_EQ(code("CREATE INDEX orders_total ON users (name)"), SqlErrc::duplicate_table);
    EXPECT_TRUE(plan_query(catalog, "CREATE INDEX IF NOT EXISTS orders_total ON users (name)").ok());
    EXPECT_EQ(code("CREATE INDEX i ON nope (a)"), SqlErrc::unknown_table);
    EXPECT_EQ(code("CREATE INDEX i ON users (nope)"), SqlErrc::unknown_column);
    EXPECT_EQ(code("CREATE INDEX i ON users (name, name)"), SqlErrc::duplicate_column);
}

TEST_F(SqlBinder, PlansAreValueTypes) {
    const BoundStatement a = bind_ok("SELECT u.name FROM users u WHERE u.id IN (SELECT user_id FROM orders)");
    const BoundStatement b = bind_ok("select U.NAME from USERS U where U.ID in (select USER_ID from ORDERS)");
    EXPECT_EQ(a.plan, b.plan);  // positions differ, structure does not
    LogicalPlan copy = a.plan;
    EXPECT_EQ(copy, a.plan);
    EXPECT_NE(bind_ok("SELECT u.name FROM users u WHERE u.id NOT IN (SELECT user_id FROM orders)").plan, a.plan);
}

TEST_F(SqlBinder, DeepExpressionsBindWithinTheParserLimits) {
    // The tallest tree the parser accepts by default binds, explains, copies and compares.
    std::string sql = "SELECT 1";
    const ParserOptions defaults;
    for (std::uint32_t i = 0; i + 10 < defaults.max_height; ++i) {
        sql += " + age";
    }
    sql += " FROM users";
    const BoundStatement bound = bind_ok(sql);
    const LogicalPlan copy = bound.plan;
    EXPECT_EQ(copy, bound.plan);
    EXPECT_FALSE(explain(copy).empty());

    std::string nested = "SELECT " + std::string(defaults.max_depth - 2, '(') + "age" +
                         std::string(defaults.max_depth - 2, ')') + " FROM users";
    EXPECT_TRUE(plan_query(catalog, nested).ok());

    std::string subqueries = "SELECT 1 FROM users u WHERE ";
    std::string close;
    for (int i = 0; i < 20; ++i) {
        subqueries += "EXISTS (SELECT 1 FROM orders o" + std::to_string(i) + " WHERE o" + std::to_string(i) +
                      ".user_id = u.id AND ";
        close += ")";
    }
    subqueries += "TRUE" + close;
    EXPECT_TRUE(plan_query(catalog, subqueries).ok());
}

TEST_F(SqlBinder, MutatedQueriesNeverCrash) {
    const std::vector<std::string> corpus{
        "SELECT u.name, count(*) AS n FROM users u JOIN orders o ON o.user_id = u.id GROUP BY u.name "
        "HAVING sum(o.total) > 100 ORDER BY n DESC LIMIT 10",
        "SELECT name FROM users u WHERE EXISTS (SELECT 1 FROM orders o WHERE o.user_id = u.id) AND age BETWEEN ? AND 9",
        "INSERT INTO users (id, name, age) VALUES (1, 'a', 2), (?, 'b', NULL)",
        "UPDATE users SET balance = balance * 2, email = lower(name) WHERE id IN (SELECT user_id FROM orders)",
        "DELETE FROM orders WHERE placed < '2024-01-01' OR total > (SELECT avg(balance) FROM users)",
        "SELECT CASE WHEN age > 1 THEN name ELSE email END, coalesce(age, 0) FROM users FULL JOIN orders USING (id)",
        "CREATE TABLE z (a INT PRIMARY KEY, b TEXT DEFAULT 'x' CHECK (b <> ''), c BIGINT REFERENCES users)",
    };
    for (const std::string& sql : corpus) {
        EXPECT_TRUE(plan_query(catalog, sql).ok()) << sql;
    }
    std::mt19937 rng(99U);
    const std::string alphabet = "abuseridnamgto(),.*+-<>=?'0123456789 \x80";
    const auto pick = [&](std::size_t n) { return std::uniform_int_distribution<std::size_t>(0, n - 1)(rng); };
    int bound = 0;
    for (int i = 0; i < 3000; ++i) {
        std::string sql = corpus[pick(corpus.size())];
        for (std::size_t e = 1 + pick(3); e > 0 && !sql.empty(); --e) {
            const std::size_t at = pick(sql.size());
            switch (pick(3)) {
                case 0: sql.erase(at, 1 + pick(4)); break;
                case 1: sql.insert(at, 1, alphabet[pick(alphabet.size())]); break;
                default: sql[at] = alphabet[pick(alphabet.size())]; break;
            }
        }
        SCOPED_TRACE(sql);
        SqlResult<BoundStatement> result = plan_query(catalog, sql);
        if (result.ok()) {
            ++bound;
            const LogicalPlan copy = result.value().plan;
            EXPECT_EQ(copy, result.value().plan);
            EXPECT_FALSE(explain(copy).empty());
            for (const LogicalType& type : result.value().parameter_types) {
                EXPECT_NE(type.id, TypeId::unknown);
            }
        } else {
            EXPECT_LE(result.error().pos.offset, sql.size());
            EXPECT_FALSE(result.error().message.empty());
        }
    }
    EXPECT_GT(bound, 20);  // Some mutations stay valid, so the success path is exercised too.
}

}  // namespace
}  // namespace blackbox::storage::sql
