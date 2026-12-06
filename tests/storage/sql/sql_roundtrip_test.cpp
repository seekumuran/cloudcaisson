// Round-trip and robustness tests: parse(to_sql(ast)) == ast, and no input crashes the
// lexer or parser.

#include "blackbox/storage/sql/lexer.hpp"
#include "blackbox/storage/sql/parser.hpp"

#include <gtest/gtest.h>

#include <cstdint>
#include <random>
#include <string>
#include <vector>

namespace blackbox::storage::sql {
namespace {

void expect_round_trip(std::string_view sql) {
    SqlResult<Statement> first = parse_statement(sql);
    ASSERT_TRUE(first.ok()) << format_error(first.error(), sql);
    const std::string printed = to_sql(first.value());
    SqlResult<Statement> second = parse_statement(printed);
    ASSERT_TRUE(second.ok()) << "re-parse of: " << printed << "\n" << format_error(second.error(), printed);
    EXPECT_EQ(first.value(), second.value()) << "original: " << sql << "\nprinted:  " << printed;
    // Printing is a fixed point after one round.
    EXPECT_EQ(to_sql(second.value()), printed);

    // The fully parenthesised form re-parses to the same tree too.
    const std::string verbose = to_sql(first.value(), PrintOptions{true});
    SqlResult<Statement> third = parse_statement(verbose);
    ASSERT_TRUE(third.ok()) << "re-parse of: " << verbose << "\n" << format_error(third.error(), verbose);
    EXPECT_EQ(first.value(), third.value()) << "original: " << sql << "\nverbose:  " << verbose;
}

TEST(SqlRoundTrip, Corpus) {
    const std::vector<std::string_view> corpus{
        "CREATE TABLE t (a INT)",
        "CREATE TABLE IF NOT EXISTS \"Weird \"\"Name\"\"\" (\"select\" TEXT NOT NULL, b VARCHAR(10) UNIQUE)",
        "CREATE TABLE t (a DECIMAL(10, 2) DEFAULT -1.5 CHECK (a > -100), b DECIMAL(7), c NUMERIC, "
        "d CHARACTER(4) DEFAULT 'x''y', e BLOB DEFAULT X'DEADbeef', f TIMESTAMP DEFAULT now(), "
        "g INT DEFAULT (1 + 2), h BIGINT REFERENCES u, i SMALLINT REFERENCES u (id) PRIMARY KEY, "
        "j REAL, k DOUBLE, l BOOL DEFAULT FALSE, m DATE, "
        "CONSTRAINT pk PRIMARY KEY (a, b), UNIQUE (c), CHECK (a < b OR c IS NULL), "
        "FOREIGN KEY (h, i) REFERENCES u (x, y))",
        "INSERT INTO t VALUES (1, 2.5, 'three', X'04', NULL, TRUE, -9223372036854775808)",
        "INSERT INTO t (a, b) VALUES (?, ?), (?, ?)",
        "CREATE INDEX i ON t (a)",
        "CREATE UNIQUE INDEX IF NOT EXISTS \"Idx\" ON \"T\" (a, \"B\", key)",
        "INSERT INTO t (a) SELECT b FROM u WHERE c",
        "UPDATE t SET a = a + 1, b = 'x' || b WHERE id IN (1, 2, 3)",
        "UPDATE t SET a = (SELECT max(b) FROM u WHERE u.k = t.k)",
        "DELETE FROM t",
        "DELETE FROM t WHERE NOT EXISTS (SELECT 1 FROM u WHERE u.id = t.uid) AND t.ts < ?",
        "SELECT *",
        "SELECT 1 + 2 * 3 - 4 / 5 % 6",
        "SELECT - - - x, -(-5), - -5, +(-a), -(1.5e300)",
        "SELECT 1e-7, 0.1, 123456789.125, 2.0, 1e21, .5",
        "SELECT a FROM t WHERE a BETWEEN -1 AND 1 AND b NOT BETWEEN c AND d OR e LIKE 'x%' "
        "OR f NOT LIKE g || 'z' OR h IS NULL OR i IS NOT NULL",
        "SELECT CASE WHEN a THEN 1 WHEN b THEN 2 ELSE 3 END, CASE x WHEN 1 THEN 'one' END",
        "SELECT CAST(a AS BIGINT), CAST('1.5' AS DECIMAL(3, 1)), CAST(x AS CHARACTER VARYING(9))",
        "SELECT count(*), count(DISTINCT a), sum(b), coalesce(c, d, 0), now() FROM t GROUP BY e",
        "SELECT DISTINCT t.*, u.a AS \"Alias\", u.b c FROM t JOIN u ON t.id = u.tid "
        "LEFT JOIN v USING (k, l) RIGHT OUTER JOIN w ON TRUE FULL JOIN x ON x.a = w.a "
        "CROSS JOIN y, z AS zz",
        "SELECT * FROM a JOIN (b JOIN c ON b.x = c.x) ON a.x = b.x",
        "SELECT * FROM (SELECT a, count(*) AS n FROM t GROUP BY a HAVING count(*) > 1) AS g WHERE g.n < 10",
        "SELECT a FROM t WHERE a IN (SELECT b FROM u) AND c NOT IN (SELECT d FROM v ORDER BY d LIMIT 1)",
        "SELECT a, b FROM t ORDER BY a DESC, b LIMIT ? OFFSET ?",
        "SELECT a FROM t OFFSET 5",
        "SELECT key, \"KEY\", \"key\", \"a b\", if, text FROM \"T\"",
        "SELECT '', 'multi\nline', ''''",
        "SELECT ((((a))))",
        "SELECT NOT NOT NOT a, NOT (a = b)",
    };
    for (const std::string_view sql : corpus) {
        SCOPED_TRACE(std::string(sql));
        expect_round_trip(sql);
    }
}

TEST(SqlRoundTrip, CanonicalForm) {
    const auto canonical = [](std::string_view sql) { return to_sql(parse_statement(sql).value()); };
    EXPECT_EQ(canonical("select A, b as \"B\" from T t where x=1 and not y"),
              "SELECT a, b AS \"B\" FROM t AS t WHERE x = 1 AND NOT y");
    EXPECT_EQ(canonical("create table t(x int not null primary key, y float default 1)"),
              "CREATE TABLE t (x INTEGER NOT NULL PRIMARY KEY, y DOUBLE PRECISION DEFAULT 1)");
    EXPECT_EQ(canonical("insert into t values(1,'a')"), "INSERT INTO t VALUES (1, 'a')");
    EXPECT_EQ(canonical("create table t (a int default (1 + 2), b int default -(3))"),
              "CREATE TABLE t (a INTEGER DEFAULT (1 + 2), b INTEGER DEFAULT -(3))");
    EXPECT_EQ(to_sql(parse_statement("select a+b*c from t where not x=1").value(), PrintOptions{true}),
              "SELECT (a + (b * c)) FROM t WHERE (NOT (x = 1))");
    EXPECT_EQ(canonical("select * from a, b"), "SELECT * FROM a CROSS JOIN b");
    EXPECT_EQ(canonical("select * from a left outer join b on a.x=b.x"),
              "SELECT * FROM a LEFT JOIN b ON a.x = b.x");
    EXPECT_EQ(quote_identifier("plain_1$"), "plain_1$");
    EXPECT_EQ(quote_identifier("Upper"), "\"Upper\"");
    EXPECT_EQ(quote_identifier("1st"), "\"1st\"");
    EXPECT_EQ(quote_identifier("from"), "\"from\"");
    EXPECT_EQ(quote_identifier("a\"b"), "\"a\"\"b\"");
    EXPECT_EQ(quote_identifier(""), "\"\"");
}

TEST(SqlRoundTrip, AstIsAValueType) {
    const Statement original = parse_statement("SELECT a + 1 FROM t WHERE b IN (SELECT c FROM u)").value();
    Statement copy = original;
    EXPECT_EQ(copy, original);
    auto& select = std::get<SelectStmt>(copy);
    std::get<SelectExpr>(select.items[0]).expr.as<BinaryExpr>().rhs->as<Literal>().value = std::int64_t{2};
    EXPECT_NE(copy, original);  // Deep copy: the original is untouched.
    EXPECT_EQ(to_sql(original), "SELECT a + 1 FROM t WHERE b IN (SELECT c FROM u)");

    Statement moved = std::move(copy);
    EXPECT_NE(moved, original);
    copy = original;  // Assigning to a moved-from value works.
    EXPECT_EQ(copy, original);
}

// ---------------------------------------------------------------------------------------------
// Robustness: random inputs never crash; whatever parses, round-trips.
// ---------------------------------------------------------------------------------------------

class SqlGenerator {
public:
    explicit SqlGenerator(std::uint32_t seed) : rng_(seed) {}

    std::string statement() {
        switch (pick(5)) {
            case 0: return select(0);
            case 1: {
                std::string sql = "INSERT INTO " + name() + " VALUES ";
                const std::size_t width = 1 + pick(3);
                const std::size_t rows = 1 + pick(3);
                for (std::size_t r = 0; r < rows; ++r) {
                    sql += r > 0 ? ", (" : "(";
                    for (std::size_t c = 0; c < width; ++c) {
                        sql += (c > 0 ? ", " : "") + expr(0);
                    }
                    sql += ")";
                }
                return sql;
            }
            case 2: return "UPDATE " + name() + " SET " + name() + " = " + expr(0) + " WHERE " + expr(0);
            case 3: return "DELETE FROM " + name() + (coin() ? " WHERE " + expr(0) : "");
            default: {
                std::string sql = "CREATE TABLE " + name() + " (" + name() + " " + type();
                if (coin()) {
                    sql += " NOT NULL";
                }
                if (coin()) {
                    sql += " DEFAULT " + atom();
                }
                sql += ", " + name() + " " + type() + (coin() ? " CHECK (" + expr(0) + ")" : "");
                if (coin()) {
                    sql += ", PRIMARY KEY (" + name() + ")";
                }
                return sql + ")";
            }
        }
    }

    std::uint32_t pick(std::uint32_t n) { return std::uniform_int_distribution<std::uint32_t>(0, n - 1)(rng_); }
    bool coin() { return pick(2) == 0; }

private:
    std::string name() {
        static constexpr const char* kNames[] = {"a", "b", "t", "u", "key", "\"Mixed\"", "\"sp ace\"", "x1"};
        return kNames[pick(8)];
    }

    std::string type() {
        static constexpr const char* kTypes[] = {"INT", "BIGINT", "TEXT", "VARCHAR(8)", "DECIMAL(9, 3)",
                                                 "DOUBLE PRECISION", "BOOLEAN", "BLOB"};
        return kTypes[pick(8)];
    }

    std::string atom() {
        switch (pick(9)) {
            case 0: return std::to_string(static_cast<std::int64_t>(rng_()) - 2147483648LL);
            case 1: return "1.5e" + std::to_string(pick(20));
            case 2: return "'s''" + std::to_string(pick(100)) + "'";
            case 3: return "X'0aF1'";
            case 4: return "NULL";
            case 5: return coin() ? "TRUE" : "FALSE";
            case 6: return "?";
            case 7: return name() + "." + name();
            default: return name();
        }
    }

    std::string expr(int depth) {
        if (depth > 4) {
            return atom();
        }
        static constexpr const char* kBinary[] = {" + ", " - ", " * ", " / ", " % ", " || ", " = ", " <> ",
                                                  " < ", " <= ", " > ", " >= ", " AND ", " OR "};
        // Compound operands are parenthesised so the text is valid whatever the precedence of
        // the surrounding operator; case 11 exercises precedence with unparenthesised chains.
        switch (pick(13)) {
            case 0:
            case 1:
            case 2: return "(" + expr(depth + 1) + kBinary[pick(14)] + expr(depth + 1) + ")";
            case 3: return (coin() ? "(NOT " : "(- ") + expr(depth + 1) + ")";  // "- -1", never "--1"
            case 4: return "(" + expr(depth + 1) + ")";
            case 5: return "(" + expr(depth + 1) + (coin() ? " IS NULL)" : " IS NOT NULL)");
            case 6:
                return "(" + expr(depth + 1) + (coin() ? " NOT" : "") + " BETWEEN " + atom() + " AND " + atom() + ")";
            case 7:
                return "(" + expr(depth + 1) + (coin() ? " NOT" : "") + " IN (" + atom() + ", " + atom() + "))";
            case 11: {
                std::string chain = atom();
                for (std::uint32_t n = 1 + pick(6); n > 0; --n) {
                    chain += kBinary[pick(14)] + atom();
                }
                return "(" + chain + ")";
            }
            case 8: return "f(" + expr(depth + 1) + ", " + atom() + ")";
            case 9: return "CASE WHEN " + expr(depth + 1) + " THEN " + atom() + " ELSE " + atom() + " END";
            case 10: return depth < 2 ? "(" + select(depth + 1) + ")" : atom();
            default: return atom();
        }
    }

    std::string select(int depth) {
        std::string sql = coin() ? "SELECT " : "SELECT DISTINCT ";
        sql += coin() ? "*" : expr(depth + 1) + " AS " + name() + ", " + expr(depth + 1);
        if (coin()) {
            sql += " FROM " + name() + " " + name();
            static constexpr const char* kJoins[] = {" JOIN ", " LEFT JOIN ", " RIGHT OUTER JOIN ", " FULL JOIN ",
                                                     " INNER JOIN "};
            for (std::uint32_t j = pick(3); j > 0; --j) {
                if (coin()) {
                    sql += ", " + name();
                } else {
                    sql += kJoins[pick(5)] + name() + (coin() ? " ON " + expr(depth + 1) : " USING (" + name() + ")");
                }
            }
        }
        if (coin()) {
            sql += " WHERE " + expr(depth + 1);
        }
        if (coin()) {
            sql += " GROUP BY " + expr(depth + 1) + (coin() ? " HAVING " + expr(depth + 1) : "");
        }
        if (coin()) {
            sql += " ORDER BY " + expr(depth + 1) + (coin() ? " DESC" : "");
        }
        if (coin()) {
            sql += " LIMIT " + atom();
        }
        return sql;
    }

    std::mt19937 rng_;
};

TEST(SqlRoundTrip, GeneratedStatementsRoundTrip) {
    SqlGenerator generator(0xB1ACB0C5U);
    int parsed = 0;
    for (int i = 0; i < 1500; ++i) {
        const std::string sql = generator.statement();
        SCOPED_TRACE(sql);
        SqlResult<Statement> result = parse_statement(sql);
        if (!result.ok()) {
            ADD_FAILURE() << "generated SQL must parse: " << format_error(result.error(), sql);
            continue;
        }
        ++parsed;
        expect_round_trip(sql);
    }
    EXPECT_EQ(parsed, 1500);
}

TEST(SqlRoundTrip, MutatedInputsNeverCrash) {
    SqlGenerator generator(42U);
    std::mt19937 rng(7U);
    const std::string alphabet = "abcXYZ019_ ()'\"`,.;*+-/%|=<>!?\n\t-/*\x80\xff";
    for (int i = 0; i < 2500; ++i) {
        std::string sql = generator.statement();
        const std::uint32_t edits = 1 + generator.pick(4);
        for (std::uint32_t e = 0; e < edits && !sql.empty(); ++e) {
            const std::size_t at = std::uniform_int_distribution<std::size_t>(0, sql.size() - 1)(rng);
            switch (generator.pick(3)) {
                case 0: sql.erase(at, 1 + generator.pick(5)); break;
                case 1: sql.insert(at, 1, alphabet[generator.pick(static_cast<std::uint32_t>(alphabet.size()))]); break;
                default: sql[at] = alphabet[generator.pick(static_cast<std::uint32_t>(alphabet.size()))]; break;
            }
        }
        SCOPED_TRACE(sql);
        SqlResult<Statement> result = parse_statement(sql);
        if (result.ok()) {
            expect_round_trip(sql);
        } else {
            // Errors always point inside (or at the end of) the input.
            EXPECT_LE(result.error().pos.offset, sql.size());
            EXPECT_FALSE(result.error().message.empty());
            EXPECT_FALSE(format_error(result.error(), sql).empty());
        }
    }
}

TEST(SqlRoundTrip, RandomBytesNeverCrash) {
    std::mt19937 rng(1234U);
    for (int i = 0; i < 3000; ++i) {
        std::string sql(std::uniform_int_distribution<std::size_t>(0, 64)(rng), '\0');
        for (char& c : sql) {
            c = static_cast<char>(std::uniform_int_distribution<int>(0, 255)(rng));
        }
        (void)tokenize(sql);
        (void)parse_script(sql);
    }
}

}  // namespace
}  // namespace blackbox::storage::sql
