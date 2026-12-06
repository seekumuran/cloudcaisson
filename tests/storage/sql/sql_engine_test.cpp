// End-to-end SQL: parse -> bind -> optimize -> vectorized execution over MVCC transactions.

#include "blackbox/storage/log_storage.hpp"
#include "blackbox/storage/sql/database.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <iostream>
#include <random>
#include <string>
#include <thread>
#include <vector>

namespace blackbox::storage::sql {
namespace {

std::unique_ptr<Database> open_db(DatabaseOptions options = {}) {
    SqlResult<std::unique_ptr<Database>> db = Database::open(options);
    EXPECT_TRUE(db.ok()) << (db.ok() ? "" : db.error().message);
    return db.ok() ? std::move(db).value() : nullptr;
}

QueryResult run(Session& session, std::string_view sql, const std::vector<Value>& params = {}) {
    SqlResult<QueryResult> result = session.execute(sql, params);
    EXPECT_TRUE(result.ok()) << sql << "\n  -> " << (result.ok() ? "" : result.error().message);
    return result.ok() ? std::move(result).value() : QueryResult{};
}

SqlError fail(Session& session, std::string_view sql, const std::vector<Value>& params = {}) {
    SqlResult<QueryResult> result = session.execute(sql, params);
    EXPECT_FALSE(result.ok()) << "expected an error from: " << sql;
    return result.ok() ? SqlError{} : result.error();
}

/// Rows as text: values in SQL literal form joined by '|', one row per line.
std::string text(const QueryResult& result) {
    std::string out;
    for (const auto& row : result.rows) {
        for (std::size_t i = 0; i < row.size(); ++i) {
            out += (i > 0 ? "|" : "") + format_value(row[i]);
        }
        out += '\n';
    }
    return out;
}

std::string query(Session& session, std::string_view sql, const std::vector<Value>& params = {}) {
    return text(run(session, sql, params));
}

void create_schema(Session& s) {
    run(s, "CREATE TABLE users (id INT PRIMARY KEY, name VARCHAR(20) NOT NULL, age SMALLINT, city TEXT, "
           "balance DECIMAL(10, 2) DEFAULT 0 CHECK (balance >= 0))");
    run(s, "INSERT INTO users (id, name, age, city, balance) VALUES (1, 'ann', 31, 'oslo', 100.50), "
           "(2, 'bob', 25, 'rome', 20), (3, 'cyd', NULL, 'oslo', 0), (4, 'dee', 42, NULL, 75.25), "
           "(5, 'eve', 25, 'rome', 300)");
    run(s, "CREATE TABLE orders (id INT PRIMARY KEY, user_id INT REFERENCES users, total DECIMAL(10, 2) NOT NULL, "
           "status TEXT)");
    run(s, "INSERT INTO orders VALUES (10, 1, 9.99, 'paid'), (11, 1, 20.00, 'open'), (12, 2, 5.50, 'paid'), "
           "(13, 5, 100.00, 'paid'), (14, NULL, 1.00, 'void')");
}

// ---------------------------------------------------------------------------------------------
// Query semantics, at several batch sizes (1 and 2 exercise every operator's batching paths).
// ---------------------------------------------------------------------------------------------

class SqlEngine : public ::testing::TestWithParam<std::size_t> {
protected:
    void SetUp() override {
        DatabaseOptions options;
        options.batch_size = GetParam();
        db = open_db(options);
        session = db->connect();
        create_schema(*session);
    }

    std::string q(std::string_view sql) { return query(*session, sql); }

    std::unique_ptr<Database> db;
    std::unique_ptr<Session> session;
};

TEST_P(SqlEngine, ScansFiltersAndProjections) {
    EXPECT_EQ(q("SELECT name, age FROM users WHERE city = 'oslo' ORDER BY id"), "'ann'|31\n'cyd'|NULL\n");
    EXPECT_EQ(q("SELECT id FROM users WHERE age > 24 AND age < 32 ORDER BY id"), "1\n2\n5\n");
    EXPECT_EQ(q("SELECT id * 10 + 1, name || '!' FROM users WHERE id <= 2 ORDER BY id"), "11|'ann!'\n21|'bob!'\n");
    EXPECT_EQ(q("SELECT * FROM users WHERE id = 4"), "4|'dee'|42|NULL|75.25\n");
    EXPECT_EQ(q("SELECT 1 + 1, 'x'"), "2|'x'\n");
    EXPECT_EQ(q("SELECT name FROM users WHERE 1 = 0"), "");
}

TEST_P(SqlEngine, JoinsIncludingOuterJoins) {
    EXPECT_EQ(q("SELECT u.name, o.total FROM users u JOIN orders o ON o.user_id = u.id ORDER BY o.id"),
              "'ann'|9.99\n'ann'|20.00\n'bob'|5.50\n'eve'|100.00\n");
    EXPECT_EQ(q("SELECT u.name, count(o.id) FROM users u LEFT JOIN orders o ON o.user_id = u.id "
                "GROUP BY u.name ORDER BY u.name"),
              "'ann'|2\n'bob'|1\n'cyd'|0\n'dee'|0\n'eve'|1\n");
    EXPECT_EQ(q("SELECT u.id, o.id FROM users u FULL JOIN orders o ON o.user_id = u.id "
                "WHERE u.id IS NULL OR o.id IS NULL ORDER BY u.id, o.id"),
              "3|NULL\n4|NULL\nNULL|14\n");
    EXPECT_EQ(q("SELECT o.id, u.name FROM users u RIGHT JOIN orders o ON o.user_id = u.id ORDER BY o.id"),
              "10|'ann'\n11|'ann'\n12|'bob'\n13|'eve'\n14|NULL\n");
    // Non-equi join: nested loops.
    EXPECT_EQ(q("SELECT a.id, b.id FROM users a JOIN users b ON a.age < b.age WHERE b.id = 1 ORDER BY a.id"),
              "2|1\n5|1\n");
    // Cross join of a filtered pair.
    EXPECT_EQ(q("SELECT count(*) FROM users a, orders b"), "25\n");
    // USING.
    EXPECT_EQ(q("SELECT count(*) FROM orders JOIN (SELECT id AS user_id, name FROM users) u USING (user_id)"), "4\n");
}

TEST_P(SqlEngine, AggregationAndGrouping) {
    EXPECT_EQ(q("SELECT city, count(*), sum(balance) FROM users GROUP BY city ORDER BY city"),
              "'oslo'|2|100.50\n'rome'|2|320.00\nNULL|1|75.25\n");
    EXPECT_EQ(q("SELECT user_id, sum(total) FROM orders GROUP BY user_id HAVING sum(total) > 10 ORDER BY 1"),
              "1|29.99\n5|100.00\n");
    EXPECT_EQ(q("SELECT count(*), count(age), count(DISTINCT age), avg(age), min(city), max(balance) FROM users"),
              "5|4|3|30.75|'oslo'|300.00\n");
    EXPECT_EQ(q("SELECT count(*), sum(total), max(status) FROM orders WHERE total > 1000"), "0|NULL|NULL\n");
    EXPECT_EQ(q("SELECT status, count(*) FROM orders GROUP BY status HAVING count(*) > 1"), "'paid'|3\n");
    EXPECT_EQ(q("SELECT age / 10, count(*) FROM users GROUP BY 1 ORDER BY 1 DESC"), "NULL|1\n4|1\n3|1\n2|2\n");
}

TEST_P(SqlEngine, SortingDistinctAndLimits) {
    EXPECT_EQ(q("SELECT DISTINCT city FROM users ORDER BY city LIMIT 2 OFFSET 1"), "'rome'\nNULL\n");
    EXPECT_EQ(q("SELECT name FROM users ORDER BY age DESC, name LIMIT 3"), "'cyd'\n'dee'\n'ann'\n");
    EXPECT_EQ(q("SELECT name FROM users ORDER BY age, name DESC"), "'eve'\n'bob'\n'ann'\n'dee'\n'cyd'\n");
    EXPECT_EQ(q("SELECT id FROM users ORDER BY id LIMIT 0"), "");
    EXPECT_EQ(q("SELECT id FROM users ORDER BY id OFFSET 4"), "5\n");
    EXPECT_EQ(query(*session, "SELECT id FROM users ORDER BY id LIMIT ? OFFSET ?", {Value{std::int64_t{2}}, Value{std::int64_t{1}}}),
              "2\n3\n");
    EXPECT_EQ(fail(*session, "SELECT id FROM users LIMIT ?", {Value{std::int64_t{-1}}}).code, SqlErrc::invalid_value);
}

TEST_P(SqlEngine, Subqueries) {
    EXPECT_EQ(q("SELECT name FROM users u WHERE EXISTS (SELECT 1 FROM orders o WHERE o.user_id = u.id "
                "AND o.status = 'paid') ORDER BY name"),
              "'ann'\n'bob'\n'eve'\n");
    // NOT IN over a set containing NULL is never TRUE.
    EXPECT_EQ(q("SELECT name FROM users WHERE id NOT IN (SELECT user_id FROM orders)"), "");
    EXPECT_EQ(q("SELECT name FROM users WHERE id NOT IN (SELECT user_id FROM orders WHERE user_id IS NOT NULL) "
                "ORDER BY name"),
              "'cyd'\n'dee'\n");
    EXPECT_EQ(q("SELECT name, (SELECT max(total) FROM orders o WHERE o.user_id = u.id) FROM users u ORDER BY id"),
              "'ann'|20.00\n'bob'|5.50\n'cyd'|NULL\n'dee'|NULL\n'eve'|100.00\n");
    EXPECT_EQ(q("SELECT count(*) FROM users WHERE balance > (SELECT avg(total) FROM orders)"), "3\n");
    EXPECT_EQ(q("SELECT id FROM users WHERE id IN (SELECT user_id FROM orders WHERE total > 9) ORDER BY id"), "1\n5\n");
    EXPECT_EQ(fail(*session, "SELECT (SELECT id FROM orders)").code, SqlErrc::cardinality_violation);
    EXPECT_EQ(q("SELECT (SELECT id FROM orders WHERE id = 99)"), "NULL\n");
}

TEST_P(SqlEngine, ExpressionsAndNulls) {
    // CASE evaluates a branch only for the rows that reach it.
    EXPECT_EQ(q("SELECT id, CASE WHEN age IS NULL OR age = 25 THEN 0 ELSE 100 / (age - 25) END FROM users ORDER BY id"),
              "1|16\n2|0\n3|0\n4|5\n5|0\n");
    EXPECT_EQ(fail(*session, "SELECT 100 / (age - 25) FROM users").code, SqlErrc::division_by_zero);
    EXPECT_EQ(q("SELECT upper(name) || '-' || lower('X'), length(name), substr(name, 2, 1), coalesce(city, 'none'), "
                "round(balance), abs(-3), nullif(age, 42) FROM users WHERE id = 4"),
              "'DEE-x'|3|'e'|'none'|75|3|NULL\n");
    EXPECT_EQ(q("SELECT name FROM users WHERE name LIKE '_o%' OR name LIKE 'e_e' ORDER BY name"), "'bob'\n'eve'\n");
    EXPECT_EQ(q("SELECT balance * 2, balance / 4, balance + 0.5, -balance FROM users WHERE id = 1"),
              "201.0000|25.125|101.0|-100.50\n");
    EXPECT_EQ(q("SELECT NULL = NULL, NULL IS NULL, 1 IN (2, NULL), 1 IN (1, NULL), NOT (NULL AND FALSE)"),
              "NULL|TRUE|NULL|TRUE|TRUE\n");
    EXPECT_EQ(q("SELECT CAST('2024-02-29' AS DATE), CAST(age AS TEXT), CAST('12.345' AS DECIMAL(5, 2)) FROM users "
                "WHERE id = 2"),
              "DATE '2024-02-29'|'25'|12.35\n");
    EXPECT_EQ(fail(*session, "SELECT CAST(name AS INT) FROM users").code, SqlErrc::invalid_value);
    EXPECT_EQ(fail(*session, "SELECT 9223372036854775807 + id FROM users").code, SqlErrc::invalid_value);
    EXPECT_EQ(fail(*session, "SELECT CAST(age AS SMALLINT) * CAST(1000 AS SMALLINT) FROM users").code, SqlErrc::invalid_value);
}

TEST_P(SqlEngine, ParametersAreConverted) {
    EXPECT_EQ(query(*session, "SELECT name FROM users WHERE id = ? OR name = ?",
                    {Value{std::int64_t{2}}, Value{std::string("eve")}}),
              "'bob'\n'eve'\n");
    run(*session, "INSERT INTO users (id, name, balance) VALUES (?, ?, ?)",
        {Value{std::int64_t{6}}, Value{std::string("fay")}, Value{1.25}});
    EXPECT_EQ(q("SELECT balance FROM users WHERE id = 6"), "1.25\n");
    EXPECT_EQ(fail(*session, "SELECT name FROM users WHERE id = ?").code, SqlErrc::invalid_arguments);
    EXPECT_EQ(fail(*session, "SELECT name FROM users WHERE id = ?", {Value{std::string("x")}}).code,
              SqlErrc::type_mismatch);
}

TEST_P(SqlEngine, DmlReportsCountsAndSeesItsOwnSnapshot) {
    QueryResult update = run(*session, "UPDATE users SET balance = balance + 10 WHERE city = 'rome'");
    EXPECT_EQ(update.tag, "UPDATE");
    EXPECT_EQ(update.rows_affected, 2U);
    EXPECT_EQ(q("SELECT id, balance FROM users WHERE city = 'rome' ORDER BY id"), "2|30.00\n5|310.00\n");
    // UPDATE reads all its target rows before writing: each row changes exactly once.
    run(*session, "CREATE INDEX users_balance ON users (balance)");
    EXPECT_EQ(run(*session, "UPDATE users SET balance = balance + 1000 WHERE balance > 0").rows_affected, 4U);
    EXPECT_EQ(q("SELECT sum(balance) FROM users"), "4515.75\n");
    // INSERT ... SELECT from the same table reads the table once.
    run(*session, "CREATE TABLE log (v INT)");
    run(*session, "INSERT INTO log VALUES (1), (2)");
    EXPECT_EQ(run(*session, "INSERT INTO log SELECT v + 10 FROM log").rows_affected, 2U);
    EXPECT_EQ(q("SELECT v FROM log ORDER BY v"), "1\n2\n11\n12\n");
    EXPECT_EQ(run(*session, "DELETE FROM log WHERE v > 10").rows_affected, 2U);
    EXPECT_EQ(run(*session, "DELETE FROM orders").rows_affected, 5U);
    EXPECT_EQ(q("SELECT count(*) FROM orders"), "0\n");
}

INSTANTIATE_TEST_SUITE_P(BatchSizes, SqlEngine, ::testing::Values(std::size_t{1}, std::size_t{2}, std::size_t{1024}));

// ---------------------------------------------------------------------------------------------
// Index scans
// ---------------------------------------------------------------------------------------------

class SqlEngineIndexes : public ::testing::Test {
protected:
    void SetUp() override {
        DatabaseOptions options;
        options.batch_size = 64;
        db = open_db(options);
        s = db->connect();
        run(*s, "CREATE TABLE big (k INT PRIMARY KEY, g INT, label TEXT)");
        std::string values;
        for (int k = 0; k < 3000; ++k) {
            values += (k > 0 ? ", (" : "(") + std::to_string(k) + ", " +
                      (k % 300 == 299 ? std::string("NULL") : std::to_string(k % 1000)) + ", 'r" + std::to_string(k) +
                      "')";
        }
        run(*s, "INSERT INTO big VALUES " + values);
        run(*s, "CREATE INDEX big_g ON big (g)");
        ASSERT_TRUE(db->analyze("big").ok());
    }

    std::string plan(std::string_view sql) {
        SqlResult<std::string> text = s->explain(sql);
        EXPECT_TRUE(text.ok());
        return text.ok() ? text.value() : "";
    }

    std::unique_ptr<Database> db;
    std::unique_ptr<Session> s;
};

TEST_F(SqlEngineIndexes, PrimaryAndSecondaryIndexScansReturnTheRightRows) {
    EXPECT_NE(plan("SELECT k FROM big WHERE g = 7").find("IndexScan big index=big_g"), std::string::npos);
    EXPECT_EQ(query(*s, "SELECT count(*), min(k), max(k) FROM big WHERE g = 7"), "3|7|2007\n");
    EXPECT_NE(plan("SELECT k FROM big WHERE k BETWEEN 100 AND 104").find("index=big_pkey"), std::string::npos);
    EXPECT_EQ(query(*s, "SELECT count(*), sum(k) FROM big WHERE k BETWEEN 100 AND 104"), "5|510\n");
    // A wide range is cheaper to scan sequentially, and still correct.
    EXPECT_NE(plan("SELECT k FROM big WHERE k BETWEEN 100 AND 1999").find("SeqScan"), std::string::npos);
    EXPECT_EQ(query(*s, "SELECT count(*), sum(k) FROM big WHERE k BETWEEN 100 AND 1999"), "1900|1994050\n");
    EXPECT_EQ(query(*s, "SELECT k FROM big WHERE k > 10 AND k < 15 ORDER BY k"), "11\n12\n13\n14\n");
    EXPECT_EQ(query(*s, "SELECT k FROM big WHERE k >= 2997"), "2997\n2998\n2999\n");
    EXPECT_EQ(query(*s, "SELECT label FROM big WHERE k = 1234"), "'r1234'\n");
    EXPECT_EQ(query(*s, "SELECT label FROM big WHERE k = 99999"), "");
    // Range scans on a secondary index skip NULL keys.
    EXPECT_NE(plan("SELECT k FROM big WHERE g < 2").find("index=big_g"), std::string::npos);
    EXPECT_EQ(query(*s, "SELECT count(*) FROM big WHERE g < 2"), "6\n");
    EXPECT_EQ(query(*s, "SELECT count(*) FROM big WHERE g IS NULL"), "10\n");
    // A residual filter on top of the index range.
    EXPECT_EQ(query(*s, "SELECT k FROM big WHERE g = 7 AND label LIKE '%07' ORDER BY k"), "1007\n2007\n");
}

TEST_F(SqlEngineIndexes, CorrelatedIndexLookupsAndParameters) {
    EXPECT_NE(plan("SELECT count(*) FROM big b WHERE EXISTS (SELECT 1 FROM big c WHERE c.k = b.g + 1000)")
                  .find("keys=(k = (^b.g + 1000))"),
              std::string::npos);
    EXPECT_EQ(query(*s, "SELECT count(*) FROM big b WHERE EXISTS (SELECT 1 FROM big c WHERE c.k = b.g + 1000)"),
              "2990\n");
    // g = 99 lost one of its three rows to the NULLs (k = 2099).
    for (const auto& [g, expected] : std::vector<std::pair<std::int64_t, std::string>>{
             {0, "3\n"}, {42, "3\n"}, {99, "2\n"}, {1000, "0\n"}}) {
        EXPECT_EQ(query(*s, "SELECT count(*) FROM big WHERE g = ?", {Value{g}}), expected) << g;
    }
    EXPECT_EQ(query(*s, "SELECT count(*) FROM big WHERE g = ?", {Value{NullValue{}}}), "0\n");
}

TEST_F(SqlEngineIndexes, KeysWiderThanTheColumn) {
    run(*s, "CREATE TABLE sm (x SMALLINT PRIMARY KEY)");
    std::string values;
    for (int x = 1; x <= 1000; ++x) {
        values += (x > 1 ? ", (" : "(") + std::to_string(x) + ")";
    }
    run(*s, "INSERT INTO sm VALUES " + values);
    ASSERT_TRUE(db->analyze("sm").ok());
    EXPECT_NE(plan("SELECT x FROM sm WHERE x BETWEEN 999 AND 70000").find("IndexScan"), std::string::npos);
    EXPECT_EQ(query(*s, "SELECT x FROM sm WHERE x BETWEEN 999 AND 70000"), "999\n1000\n");
    EXPECT_EQ(query(*s, "SELECT count(*) FROM sm WHERE x > 70000"), "0\n");
    EXPECT_EQ(query(*s, "SELECT count(*) FROM sm WHERE x = 70000"), "0\n");
    EXPECT_EQ(query(*s, "SELECT count(*) FROM sm WHERE x > -70000"), "1000\n");
}

TEST_F(SqlEngineIndexes, IndexesStayConsistentThroughUpdatesAndDeletes) {
    run(*s, "UPDATE big SET g = g + 1000 WHERE k < 100");  // moves 100 entries
    EXPECT_EQ(query(*s, "SELECT count(*) FROM big WHERE g = 7"), "2\n");
    EXPECT_EQ(query(*s, "SELECT count(*) FROM big WHERE g = 1007"), "1\n");
    run(*s, "UPDATE big SET k = k + 10000 WHERE k = 5");  // moves the clustered key
    EXPECT_EQ(query(*s, "SELECT k, g FROM big WHERE g = 1005"), "10005|1005\n");
    EXPECT_EQ(query(*s, "SELECT count(*) FROM big WHERE k = 5"), "0\n");
    run(*s, "DELETE FROM big WHERE g >= 1000");
    EXPECT_EQ(query(*s, "SELECT count(*) FROM big WHERE g >= 1000"), "0\n");
    EXPECT_EQ(query(*s, "SELECT count(*) FROM big"), "2900\n");
}

// ---------------------------------------------------------------------------------------------
// Constraints
// ---------------------------------------------------------------------------------------------

class SqlEngineConstraints : public ::testing::Test {
protected:
    void SetUp() override {
        db = open_db();
        s = db->connect();
        create_schema(*s);
    }
    std::unique_ptr<Database> db;
    std::unique_ptr<Session> s;
};

TEST_F(SqlEngineConstraints, KeysNotNullAndChecks) {
    EXPECT_EQ(fail(*s, "INSERT INTO users (id, name) VALUES (1, 'dup')").code, SqlErrc::unique_violation);
    EXPECT_EQ(fail(*s, "INSERT INTO users (id, name) VALUES (9, NULL)").code, SqlErrc::not_null_violation);
    EXPECT_EQ(fail(*s, "INSERT INTO users (id, name, balance) VALUES (9, 'x', -1)").code, SqlErrc::check_violation);
    EXPECT_EQ(fail(*s, "UPDATE users SET balance = balance - 50 WHERE id = 2").code, SqlErrc::check_violation);
    EXPECT_EQ(fail(*s, "UPDATE users SET id = 2 WHERE id = 1").code, SqlErrc::unique_violation);
    EXPECT_EQ(fail(*s, "INSERT INTO users (id, name) VALUES (9, 'this name is far too long')").code,
              SqlErrc::invalid_value);
    // UNIQUE allows any number of NULLs.
    run(*s, "CREATE TABLE tags (id INT PRIMARY KEY, code TEXT UNIQUE)");
    run(*s, "INSERT INTO tags VALUES (1, 'a'), (2, NULL), (3, NULL)");
    EXPECT_EQ(fail(*s, "INSERT INTO tags VALUES (4, 'a')").message,
              "duplicate key value violates unique constraint \"tags_key1\": key (code)=('a') already exists");
    run(*s, "UPDATE tags SET code = 'b' WHERE id = 1");
    run(*s, "INSERT INTO tags VALUES (4, 'a')");
    // A failing row rolls back the whole statement.
    EXPECT_EQ(fail(*s, "INSERT INTO tags VALUES (5, 'c'), (6, 'd'), (7, 'c')").code, SqlErrc::unique_violation);
    EXPECT_EQ(query(*s, "SELECT count(*) FROM tags"), "4\n");
}

TEST_F(SqlEngineConstraints, ForeignKeys) {
    EXPECT_EQ(fail(*s, "INSERT INTO orders VALUES (20, 99, 1, 'x')").code, SqlErrc::foreign_key_violation);
    run(*s, "INSERT INTO orders VALUES (20, NULL, 1, 'x')");  // NULL references nothing
    EXPECT_EQ(fail(*s, "DELETE FROM users WHERE id = 1").code, SqlErrc::foreign_key_violation);
    EXPECT_EQ(fail(*s, "UPDATE users SET id = 100 WHERE id = 5").code, SqlErrc::foreign_key_violation);
    EXPECT_EQ(fail(*s, "UPDATE orders SET user_id = 77 WHERE id = 10").code, SqlErrc::foreign_key_violation);
    run(*s, "UPDATE users SET name = 'ANN' WHERE id = 1");  // key unchanged: fine
    run(*s, "DELETE FROM users WHERE id = 4");               // unreferenced
    run(*s, "DELETE FROM orders WHERE user_id = 5");
    run(*s, "UPDATE users SET id = 100 WHERE id = 5");
    // Self-reference, including a row that references itself.
    run(*s, "CREATE TABLE node (id INT PRIMARY KEY, parent INT REFERENCES node)");
    run(*s, "INSERT INTO node VALUES (1, 1), (2, 1), (3, 2)");
    EXPECT_EQ(fail(*s, "INSERT INTO node VALUES (4, 9)").code, SqlErrc::foreign_key_violation);
    EXPECT_EQ(fail(*s, "DELETE FROM node WHERE id = 2").code, SqlErrc::foreign_key_violation);
    run(*s, "DELETE FROM node WHERE id = 3");
    run(*s, "DELETE FROM node WHERE id = 2");
    run(*s, "DELETE FROM node WHERE id = 1");
    // Referencing a UNIQUE key of a table without a usable index on the child side.
    run(*s, "CREATE TABLE parent (code TEXT UNIQUE)");
    run(*s, "CREATE TABLE child (p TEXT REFERENCES parent (code))");
    run(*s, "INSERT INTO parent VALUES ('x')");
    run(*s, "INSERT INTO child VALUES ('x')");
    EXPECT_EQ(fail(*s, "INSERT INTO child VALUES ('y')").code, SqlErrc::foreign_key_violation);
    EXPECT_EQ(fail(*s, "DELETE FROM parent").code, SqlErrc::foreign_key_violation);
}

TEST_F(SqlEngineConstraints, CreateIndexValidatesExistingRows) {
    run(*s, "INSERT INTO orders VALUES (21, 1, 3.00, 'paid')");
    EXPECT_EQ(fail(*s, "CREATE UNIQUE INDEX orders_status ON orders (status)").code, SqlErrc::unique_violation);
    EXPECT_EQ(db->catalog().find_index_table("orders_status"), nullptr);  // rolled back
    run(*s, "CREATE UNIQUE INDEX orders_ids ON orders (id, status)");
    EXPECT_EQ(query(*s, "SELECT count(*) FROM orders WHERE id = 21 AND status = 'paid'"), "1\n");
}

// ---------------------------------------------------------------------------------------------
// Transactions and isolation
// ---------------------------------------------------------------------------------------------

class SqlEngineTransactions : public ::testing::Test {
protected:
    void SetUp() override {
        db = open_db();
        a = db->connect();
        b = db->connect();
        run(*a, "CREATE TABLE acct (id INT PRIMARY KEY, balance BIGINT NOT NULL CHECK (balance >= 0), "
                "oncall BOOLEAN NOT NULL)");
        run(*a, "INSERT INTO acct VALUES (1, 100, TRUE), (2, 100, TRUE)");
    }
    std::unique_ptr<Database> db;
    std::unique_ptr<Session> a;
    std::unique_ptr<Session> b;
};

TEST_F(SqlEngineTransactions, CommitAndRollback) {
    run(*a, "BEGIN");
    EXPECT_TRUE(a->in_transaction());
    run(*a, "UPDATE acct SET balance = balance - 30 WHERE id = 1");
    run(*a, "UPDATE acct SET balance = balance + 30 WHERE id = 2");
    EXPECT_EQ(query(*a, "SELECT balance FROM acct ORDER BY id"), "70\n130\n");  // own writes
    EXPECT_EQ(query(*b, "SELECT balance FROM acct ORDER BY id"), "100\n100\n");  // not yet visible
    EXPECT_EQ(run(*a, "COMMIT").tag, "COMMIT");
    EXPECT_EQ(query(*b, "SELECT balance FROM acct ORDER BY id"), "70\n130\n");

    run(*a, "BEGIN");
    run(*a, "DELETE FROM acct");
    run(*a, "INSERT INTO acct VALUES (3, 1, FALSE)");
    EXPECT_EQ(run(*a, "ROLLBACK").tag, "ROLLBACK");
    EXPECT_EQ(query(*a, "SELECT id FROM acct ORDER BY id"), "1\n2\n");

    EXPECT_EQ(fail(*a, "COMMIT").code, SqlErrc::transaction_state);
    run(*a, "BEGIN");
    EXPECT_EQ(fail(*a, "BEGIN").code, SqlErrc::transaction_state);
    EXPECT_EQ(fail(*a, "CREATE TABLE z (x INT)").code, SqlErrc::transaction_state);
    run(*a, "ROLLBACK");
}

TEST_F(SqlEngineTransactions, ErrorsAbortTheTransaction) {
    run(*a, "BEGIN");
    run(*a, "UPDATE acct SET balance = 0 WHERE id = 1");
    EXPECT_EQ(fail(*a, "UPDATE acct SET balance = -1 WHERE id = 2").code, SqlErrc::check_violation);
    EXPECT_TRUE(a->transaction_failed());
    EXPECT_EQ(fail(*a, "SELECT 1").code, SqlErrc::transaction_state);
    EXPECT_EQ(run(*a, "COMMIT").tag, "ROLLBACK");  // a failed transaction cannot commit
    EXPECT_EQ(query(*b, "SELECT balance FROM acct WHERE id = 1"), "100\n");
}

TEST_F(SqlEngineTransactions, SnapshotIsolation) {
    run(*b, "BEGIN");
    EXPECT_EQ(query(*b, "SELECT sum(balance) FROM acct"), "200\n");
    run(*a, "UPDATE acct SET balance = 0 WHERE id = 1");  // autocommitted
    EXPECT_EQ(query(*b, "SELECT sum(balance) FROM acct"), "200\n");  // repeatable read
    run(*b, "COMMIT");
    EXPECT_EQ(query(*b, "SELECT sum(balance) FROM acct"), "100\n");
}

TEST_F(SqlEngineTransactions, LostUpdatesAreRejected) {
    run(*a, "BEGIN");
    run(*b, "BEGIN");
    run(*a, "UPDATE acct SET balance = balance + 1 WHERE id = 1");
    run(*b, "UPDATE acct SET balance = balance + 10 WHERE id = 2");  // different row: fine
    // Same row as a: the second writer loses (first committer wins), early or at commit.
    SqlResult<QueryResult> conflicting = b->execute("UPDATE acct SET balance = balance + 5 WHERE id = 1");
    run(*a, "COMMIT");
    if (conflicting.ok()) {
        EXPECT_EQ(fail(*b, "COMMIT").code, SqlErrc::transaction_conflict);
    } else {
        EXPECT_EQ(conflicting.error().code, SqlErrc::transaction_conflict);
        EXPECT_EQ(run(*b, "COMMIT").tag, "ROLLBACK");
    }
    EXPECT_EQ(query(*a, "SELECT balance FROM acct ORDER BY id"), "101\n100\n");
}

TEST_F(SqlEngineTransactions, SerializablePreventsWriteSkew) {
    // Each transaction takes one doctor off call after checking that another is still on call.
    for (const bool serializable : {false, true}) {
        run(*a, "UPDATE acct SET oncall = TRUE");
        const std::string begin = serializable ? "BEGIN ISOLATION LEVEL SERIALIZABLE" : "BEGIN";
        run(*a, begin);
        run(*b, begin);
        EXPECT_EQ(query(*a, "SELECT count(*) FROM acct WHERE oncall"), "2\n");
        EXPECT_EQ(query(*b, "SELECT count(*) FROM acct WHERE oncall"), "2\n");
        run(*a, "UPDATE acct SET oncall = FALSE WHERE id = 1");
        run(*b, "UPDATE acct SET oncall = FALSE WHERE id = 2");
        run(*a, "COMMIT");
        SqlResult<QueryResult> second = b->execute("COMMIT");
        if (serializable) {
            ASSERT_FALSE(second.ok());
            EXPECT_EQ(second.error().code, SqlErrc::transaction_conflict);
            EXPECT_EQ(query(*a, "SELECT count(*) FROM acct WHERE oncall"), "1\n");
        } else {
            EXPECT_TRUE(second.ok());  // snapshot isolation permits write skew
            EXPECT_EQ(query(*a, "SELECT count(*) FROM acct WHERE oncall"), "0\n");
        }
    }
}

TEST_F(SqlEngineTransactions, ConcurrentDdlInvalidatesWriters) {
    run(*b, "BEGIN");
    run(*b, "INSERT INTO acct VALUES (3, 5, FALSE)");
    run(*a, "CREATE INDEX acct_balance ON acct (balance)");  // b's row would miss this index
    EXPECT_EQ(fail(*b, "COMMIT").code, SqlErrc::transaction_conflict);
    EXPECT_EQ(query(*a, "SELECT count(*) FROM acct WHERE balance = 5"), "0\n");
    run(*b, "INSERT INTO acct VALUES (3, 5, FALSE)");
    EXPECT_EQ(query(*a, "SELECT count(*) FROM acct WHERE balance = 5"), "1\n");
}

TEST_F(SqlEngineTransactions, ConcurrentTransfersPreserveTheTotal) {
    for (const bool serializable : {false, true}) {
        run(*a, "DELETE FROM acct");
        std::string values;
        for (int i = 0; i < 8; ++i) {
            values += (i > 0 ? ", (" : "(") + std::to_string(i) + ", 1000, TRUE)";
        }
        run(*a, "INSERT INTO acct VALUES " + values);
        std::atomic<int> committed{0};
        std::atomic<int> conflicts{0};
        std::atomic<bool> stop{false};
        std::atomic<int> bad_snapshots{0};
        std::thread auditor([&] {
            auto session = db->connect();
            while (!stop.load()) {
                SqlResult<QueryResult> total = session->execute("SELECT sum(balance), count(*) FROM acct");
                if (!total.ok() || text(total.value()) != "8000|8\n") {
                    bad_snapshots.fetch_add(1);
                }
            }
        });
        std::vector<std::thread> workers;
        for (int t = 0; t < 4; ++t) {
            workers.emplace_back([&, t] {
                auto session = db->connect();
                std::mt19937 rng(static_cast<std::uint32_t>(t + 1));
                for (int i = 0; i < 40; ++i) {
                    const auto from = static_cast<std::int64_t>(rng() % 8);
                    const auto to = static_cast<std::int64_t>((static_cast<std::uint64_t>(from) + 1 + rng() % 7) % 8);
                    const auto amount = static_cast<std::int64_t>(rng() % 300);
                    for (;;) {
                        (void)session->execute(serializable ? "BEGIN ISOLATION LEVEL SERIALIZABLE" : "BEGIN");
                        const auto debit = session->execute("UPDATE acct SET balance = balance - ? WHERE id = ?",
                                                            {Value{amount}, Value{from}});
                        const auto credit = debit.ok() ? session->execute(
                                                             "UPDATE acct SET balance = balance + ? WHERE id = ?",
                                                             {Value{amount}, Value{to}})
                                                       : debit;
                        const auto done = session->execute("COMMIT");
                        if (debit.ok() && credit.ok() && done.ok() && done.value().tag == "COMMIT") {
                            committed.fetch_add(1);
                            break;
                        }
                        const SqlErrc why = !debit.ok() ? debit.error().code
                                            : !credit.ok() ? credit.error().code
                                            : done.ok() ? SqlErrc::transaction_conflict
                                                        : done.error().code;
                        if (why == SqlErrc::check_violation) {
                            break;  // insufficient funds: give up this transfer
                        }
                        ASSERT_EQ(why, SqlErrc::transaction_conflict);
                        conflicts.fetch_add(1);
                    }
                }
            });
        }
        for (std::thread& worker : workers) {
            worker.join();
        }
        stop = true;
        auditor.join();
        EXPECT_EQ(query(*a, "SELECT sum(balance), count(*), min(balance) >= 0 FROM acct"), "8000|8|TRUE\n");
        EXPECT_EQ(bad_snapshots.load(), 0);
        EXPECT_GT(committed.load(), 0);
        std::cout << (serializable ? "serializable" : "snapshot") << ": " << committed.load() << " committed, "
                  << conflicts.load() << " conflicts retried\n";
    }
}

// ---------------------------------------------------------------------------------------------
// Durability
// ---------------------------------------------------------------------------------------------

TEST(SqlEngineDurability, CommittedDataAndSchemaSurviveRestart) {
    MemoryLogStorage log;
    DatabaseOptions options;
    options.log = &log;
    {
        auto db = open_db(options);
        auto s = db->connect();
        create_schema(*s);
        run(*s, "CREATE INDEX orders_status ON orders (status)");
        run(*s, "CREATE TABLE notes (body TEXT)");  // no primary key: row ids
        run(*s, "INSERT INTO notes VALUES ('one'), ('two')");
        run(*s, "BEGIN");
        run(*s, "INSERT INTO notes VALUES ('uncommitted')");
        run(*s, "DELETE FROM orders");
        // Destroyed without COMMIT: a crash as far as the log is concerned.
    }
    options.optimizer.cost.random_page = 0.5;  // no statistics after restart: favour the index
    auto db = open_db(options);
    auto s = db->connect();
    EXPECT_NE(db->catalog().find_index_table("orders_status"), nullptr);
    EXPECT_EQ(query(*s, "SELECT body FROM notes ORDER BY body"), "'one'\n'two'\n");
    EXPECT_EQ(query(*s, "SELECT count(*) FROM orders WHERE status = 'paid'"), "3\n");
    EXPECT_NE(s->explain("SELECT id FROM orders WHERE status = 'paid'").value().find("index=orders_status"),
              std::string::npos);
    EXPECT_EQ(query(*s, "SELECT id FROM orders WHERE status = 'paid' ORDER BY id"), "10\n12\n13\n");
    EXPECT_EQ(fail(*s, "INSERT INTO users (id, name) VALUES (1, 'dup')").code, SqlErrc::unique_violation);
    EXPECT_EQ(fail(*s, "DELETE FROM users WHERE id = 1").code, SqlErrc::foreign_key_violation);
    run(*s, "INSERT INTO notes VALUES ('three')");  // row ids continue after the stored ones
    EXPECT_EQ(query(*s, "SELECT count(*) FROM notes"), "3\n");
    EXPECT_EQ(query(*s, "SELECT name FROM users WHERE id = 3"), "'cyd'\n");
}

TEST(SqlEngineDurability, CorruptLogTailIsIgnored) {
    MemoryLogStorage log;
    DatabaseOptions options;
    options.log = &log;
    std::uint64_t committed_size = 0;
    {
        auto db = open_db(options);
        auto s = db->connect();
        run(*s, "CREATE TABLE t (x INT PRIMARY KEY)");
        run(*s, "INSERT INTO t VALUES (1)");
        ASSERT_FALSE(log.size(committed_size));
        run(*s, "INSERT INTO t VALUES (2)");
    }
    std::uint64_t size = 0;
    ASSERT_FALSE(log.size(size));
    log.set_byte(size - 1, std::byte{0x5A});  // tear the last commit record
    auto db = open_db(options);
    auto s = db->connect();
    EXPECT_EQ(query(*s, "SELECT x FROM t"), "1\n");
}

}  // namespace
}  // namespace blackbox::storage::sql

namespace blackbox::storage::sql {
namespace {

// ---------------------------------------------------------------------------------------------
// Differential testing: every optimizer configuration must return exactly the rows of the
// unoptimized plan (all rules off), whatever access paths and join operators it picks.
// ---------------------------------------------------------------------------------------------

std::string sorted_rows(const QueryResult& result) {
    std::vector<std::string> lines;
    std::string all = text(result);
    std::size_t start = 0;
    while (start < all.size()) {
        const std::size_t end = all.find('\n', start);
        lines.push_back(all.substr(start, end - start));
        start = end + 1;
    }
    std::sort(lines.begin(), lines.end());
    std::string out;
    for (const std::string& line : lines) {
        out += line + "\n";
    }
    return out;
}

TEST(SqlEngineDifferential, OptimizerChoicesDoNotChangeResults) {
    const std::vector<std::string> queries{
        "SELECT u.name, o.total FROM users u JOIN orders o ON o.user_id = u.id WHERE o.total > 5",
        "SELECT u.id, o.id FROM users u LEFT JOIN orders o ON o.user_id = u.id AND o.status = 'paid' WHERE u.age > 20",
        "SELECT u.id, o.id FROM users u FULL JOIN orders o ON o.user_id = u.id",
        "SELECT u.city, count(*), sum(o.total) FROM users u, orders o WHERE o.user_id = u.id GROUP BY u.city",
        "SELECT name FROM users u WHERE EXISTS (SELECT 1 FROM orders o WHERE o.user_id = u.id AND o.total < u.balance)",
        "SELECT id FROM users WHERE id IN (SELECT user_id FROM orders WHERE status = 'paid') AND age BETWEEN 20 AND 40",
        "SELECT * FROM (SELECT user_id, max(total) AS top FROM orders GROUP BY user_id) t WHERE t.top > 5",
        "SELECT a.id, b.id FROM users a JOIN users b ON a.age = b.age AND a.id < b.id",
        "SELECT a.id, c.id FROM users a JOIN orders b ON b.user_id = a.id JOIN users c ON c.city = a.city",
        "SELECT id, name FROM users WHERE id = 3 OR (id > 3 AND city IS NULL)",
        "SELECT DISTINCT status FROM orders WHERE user_id > 1",
        "SELECT name, (SELECT count(*) FROM orders o WHERE o.user_id = u.id AND o.id > 10) FROM users u",
        "SELECT id FROM orders WHERE status = 'paid' AND total >= 9.99",
    };
    std::vector<std::string> baseline;
    for (int mask = -1; mask < 64; ++mask) {
        DatabaseOptions options;
        options.batch_size = 3;
        if (mask >= 0) {
            options.optimizer.predicate_pushdown = (mask & 1) != 0;
            options.optimizer.projection_pruning = (mask & 2) != 0;
            options.optimizer.join_reordering = (mask & 4) != 0;
            options.optimizer.index_selection = (mask & 8) != 0;
            options.optimizer.hash_joins = (mask & 16) != 0;
            options.optimizer.cost.random_page = (mask & 32) != 0 ? 0.01 : 4.0;  // force index plans
        } else {
            options.optimizer.predicate_pushdown = false;
            options.optimizer.projection_pruning = false;
            options.optimizer.join_reordering = false;
            options.optimizer.index_selection = false;
            options.optimizer.hash_joins = false;
        }
        auto db = open_db(options);
        auto s = db->connect();
        create_schema(*s);
        run(*s, "CREATE INDEX orders_status_total ON orders (status, total)");
        run(*s, "CREATE INDEX users_age ON users (age)");
        run(*s, "CREATE INDEX users_city ON users (city)");
        for (std::size_t q = 0; q < queries.size(); ++q) {
            SCOPED_TRACE(queries[q] + " / options " + std::to_string(mask));
            const std::string rows = sorted_rows(run(*s, queries[q]));
            if (mask < 0) {
                baseline.push_back(rows);
                EXPECT_FALSE(rows.empty());
            } else {
                EXPECT_EQ(rows, baseline[q]);
            }
        }
    }
}

}  // namespace
}  // namespace blackbox::storage::sql
