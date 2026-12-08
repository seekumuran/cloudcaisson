// bb-nl2sql end to end: questions compile to SQL that runs on the real engine with the right
// answers, RLS and masking hold for every query shape, mutations never compile, and output is
// deterministic.

#include "nl2sql_test_support.hpp"

#include "blackbox/storage/sql/parser.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <random>

namespace {

using namespace blackbox::nl2sql;
using namespace blackbox::nl2sql::testing;

using Rows = std::vector<std::string>;

// ----------------------------------------------------------------------------- answers

TEST_F(Nl2SqlFixture, QuestionsGetTheRightAnswers) {
    EXPECT_EQ(ask("how many payments are there"), Rows{"4"});
    EXPECT_EQ(ask("total amount of payments by currency sorted by currency"), (Rows{"'EUR'|250.50", "'USD'|1175.25"}));
    EXPECT_EQ(ask("top 1 currencies by total amount"), Rows{"'USD'|1175.25"});
    EXPECT_EQ(ask("payments where status is approved sorted by id"),
              (Rows{"1|'acme'|1|100.00|'USD'|'approved'|DATE '2026-12-01'",
                    "3|'acme'|2|1000.00|'USD'|'approved'|DATE '2026-10-15'"}));
    EXPECT_EQ(ask("count payments where status is approved or pending"), Rows{"3"});
    EXPECT_EQ(ask("count payments with amount over 200"), Rows{"2"});
    EXPECT_EQ(ask("count payments where amount is between 75.25 and 100"), Rows{"2"});
    EXPECT_EQ(ask("count payments where status is not approved"), Rows{"2"});
    EXPECT_EQ(ask("highest 2 payments by amount").size(), 2u);
    EXPECT_EQ(ask("maximum amount of payments"), Rows{"1000.00"});
    EXPECT_EQ(ask("number of distinct currencies of payments"), Rows{"2"});
    // Joins follow foreign keys many-to-one: the customer's and the currency's names.
    EXPECT_EQ(ask("total amount by customer name sorted by customer name"), (Rows{"'Abe'|1075.25", "'Ann'|350.50"}));
    EXPECT_EQ(ask("count payments by currency name sorted by currency name"), (Rows{"'Euro'|1", "'US Dollar'|3"}));
    // Bare words match case-insensitively; quoted values exactly.
    EXPECT_EQ(ask("count payments where currency is usd"), Rows{"3"});
    EXPECT_EQ(ask("count payments where currency is 'usd'"), Rows{"0"});
    EXPECT_EQ(ask("count payments where status is APPROVED"), Rows{"2"});
    EXPECT_EQ(ask("count payments where status is 'APPROVED'"), Rows{"0"});
    EXPECT_EQ(ask("customers whose name contains n sorted by id").size(), 1u);
    // Synonyms from annotations.
    EXPECT_EQ(ask("total value of transactions"), Rows{"1425.75"});
}

TEST_F(Nl2SqlFixture, TimeRangesAreAnchoredToTheGivenClock) {
    // now = 2026-12-04 (Friday)
    EXPECT_EQ(ask("count payments in the last 30 days"), Rows{"2"});      // 11-05 .. 12-04
    EXPECT_EQ(ask("count payments in the last 2 months"), Rows{"3"});     // 10-05 .. 12-04
    EXPECT_EQ(ask("count payments this month"), Rows{"1"});               // 12-01 .. 12-04
    EXPECT_EQ(ask("count payments last month"), Rows{"1"});               // November
    EXPECT_EQ(ask("count payments this year"), Rows{"3"});
    EXPECT_EQ(ask("count payments in 2025"), Rows{"1"});
    EXPECT_EQ(ask("count payments since 2026-11-20"), Rows{"2"});
    EXPECT_EQ(ask("count payments before 2026-11-20"), Rows{"2"});
    EXPECT_EQ(ask("count payments on 2026-11-20"), Rows{"1"});
    EXPECT_EQ(ask("count payments this week"), Rows{"1"});                // Mon 11-30 .. Fri 12-04
    EXPECT_EQ(ask("latest 1 payments").front().substr(0, 2), "1|");
    EXPECT_EQ(ask("the oldest payment").front().substr(0, 2), "4|");

    auto ir = compiler->lower(std::get<Intent>(compiler->parse_question("payments in the last 2 months")), kNow);
    const std::string text = to_string(std::get<IrQuery>(ir));
    EXPECT_NE(text.find("ge DATE '2026-10-05'"), std::string::npos) << text;
    EXPECT_NE(text.find("lt DATE '2026-12-05'"), std::string::npos) << text;
}

// --------------------------------------------------------------------------------- security

TEST_F(Nl2SqlFixture, RowLevelSecurityIsInjectedAsBoundParameters) {
    const CompiledQuery q = compile("total amount by customer name", acme);
    EXPECT_TRUE(q.sql.starts_with("SELECT ")) << q.sql;
    EXPECT_EQ(q.sql.find("acme"), std::string::npos) << "tenant must be a parameter: " << q.sql;
    EXPECT_NE(q.sql.find("FROM (SELECT"), std::string::npos) << q.sql;
    EXPECT_NE(q.sql.find("WHERE payments.tenant = ?"), std::string::npos) << q.sql;
    EXPECT_NE(q.sql.find("WHERE customers.tenant = ?"), std::string::npos) << q.sql;
    EXPECT_EQ(std::count(q.parameters.begin(), q.parameters.end(), sql::Value{std::string("acme")}), 2);
    // The text is a single SELECT that re-parses to itself.
    auto reparsed = sql::parse_statement(q.sql);
    ASSERT_TRUE(reparsed.ok());
    EXPECT_TRUE(std::holds_alternative<sql::SelectStmt>(reparsed.value()));
    ASSERT_TRUE(q.ir.has_value());
    EXPECT_NE(to_string(*q.ir).find("left join t1"), std::string::npos) << to_string(*q.ir);
}

TEST_F(Nl2SqlFixture, EachTenantSeesOnlyItsOwnRows) {
    EXPECT_EQ(ask("how many payments are there", &globex), Rows{"2"});
    EXPECT_EQ(ask("total amount by customer name", &globex), Rows{"'Gus'|100004.00"});
    EXPECT_EQ(ask("customers sorted by id", &globex).size(), 1u);
    const SecurityContext auditor{"user:aud", "platform", {"auditor"}};
    EXPECT_EQ(ask("how many payments are there", &auditor), Rows{"6"});
    const SecurityContext stranger{"user:x", "initech", {}};
    EXPECT_EQ(ask("how many payments are there", &stranger), Rows{"0"});
}

TEST_F(Nl2SqlFixture, MaskingIsDynamicAndCannotBeProbed) {
    EXPECT_EQ(ask("customers sorted by id"),
              (Rows{"1|'acme'|'Ann'|'a***'|'****3000'|'retail'", "2|'acme'|'Abe'|'a***'|'****2606'|'corporate'"}));
    const SecurityContext finance{"user:fin", "acme", {"finance"}};
    EXPECT_EQ(ask("iban of customers sorted by id", &finance).front(), "'DE89370400440532013000'");
    // Predicates see the masked value, so they cannot be used to recover the raw one.
    EXPECT_EQ(run_sql("SELECT name FROM customers WHERE iban LIKE 'DE89%'", acme), Rows{});
    EXPECT_EQ(run_sql("SELECT substr(iban, 1, 4) FROM customers ORDER BY id", acme), (Rows{"'****'", "'****'"}));
    EXPECT_EQ(run_sql("SELECT count(*) FROM customers WHERE email = 'ann@acme.test'", acme), Rows{"0"});
    // Denied columns are absent from `*` and refused by name.
    EXPECT_EQ(refused("password hash of customers").code, Errc::column_denied);
    auto denied = compiler->compile_sql("SELECT c.name FROM customers c WHERE c.password_hash = 'h1'", acme);
    ASSERT_TRUE(std::holds_alternative<Diagnostic>(denied));
    EXPECT_EQ(std::get<Diagnostic>(denied).code, Errc::column_denied);
}

TEST_F(Nl2SqlFixture, HandWrittenSelectsAreSecuredInEveryShape) {
    const char* queries[] = {
        "SELECT * FROM payments",
        "SELECT p.id, c.name FROM payments p JOIN customers c ON c.id = p.customer_id",
        "SELECT c.name, p.amount FROM customers c LEFT JOIN payments p ON p.customer_id = c.id",
        "SELECT p.amount FROM customers c RIGHT JOIN payments p ON p.customer_id = c.id",
        "SELECT c.name FROM customers c FULL JOIN payments p ON p.customer_id = c.id",
        "SELECT a.id FROM payments a CROSS JOIN payments b",
        "SELECT name FROM customers WHERE id IN (SELECT customer_id FROM payments WHERE amount > 50000)",
        "SELECT name FROM customers c WHERE EXISTS (SELECT 1 FROM payments p WHERE p.customer_id = c.id)",
        "SELECT (SELECT max(amount) FROM payments), (SELECT count(*) FROM customers)",
        "SELECT x.total FROM (SELECT sum(amount) AS total FROM payments) AS x",
        "SELECT tenant, count(*) FROM payments GROUP BY tenant",
        "SELECT * FROM payments p JOIN currencies cu ON cu.code = p.currency",
    };
    for (const char* text : queries) {
        for (const std::string& row : run_sql(text, acme)) {
            EXPECT_EQ(row.find("globex"), std::string::npos) << text;
            EXPECT_EQ(row.find("Gus"), std::string::npos) << text;
            EXPECT_EQ(row.find("99999"), std::string::npos) << text;
            EXPECT_EQ(row.find("100004"), std::string::npos) << text;
        }
    }
    EXPECT_EQ(run_sql("SELECT (SELECT max(amount) FROM payments), (SELECT count(*) FROM customers)", acme),
              Rows{"1000.00|2"});
    EXPECT_EQ(run_sql("SELECT name FROM customers WHERE id IN (SELECT customer_id FROM payments WHERE amount > 50000)",
                      acme),
              Rows{});
    // Subqueries whose own rows decide the answer: another tenant's payment must not exist there.
    EXPECT_EQ(run_sql("SELECT count(*) FROM customers WHERE 99999.00 IN (SELECT amount FROM payments)", acme), Rows{"0"});
    EXPECT_EQ(run_sql("SELECT count(*) FROM customers WHERE EXISTS (SELECT 1 FROM payments WHERE amount > 50000)", acme),
              Rows{"0"});
    EXPECT_EQ(run_sql("SELECT count(*) FROM customers WHERE 99999.00 IN (SELECT amount FROM payments)", globex),
              Rows{"1"});
}

TEST_F(Nl2SqlFixture, TablesWithoutAPolicyFailClosed) {
    EXPECT_EQ(refused("show audit log").code, Errc::table_not_permitted);
    for (const char* text : {"SELECT * FROM audit_log",
                             "SELECT name FROM customers WHERE EXISTS (SELECT 1 FROM audit_log)",
                             "SELECT c.name FROM customers c JOIN audit_log a ON a.id = c.id"}) {
        auto r = compiler->compile_sql(text, acme);
        ASSERT_TRUE(std::holds_alternative<Diagnostic>(r)) << text;
        EXPECT_EQ(std::get<Diagnostic>(r).code, Errc::table_not_permitted) << text;
    }
    EXPECT_EQ(run_sql("SELECT name FROM currencies ORDER BY code", acme).size(), 3u);  // Unrestricted.
}

TEST_F(Nl2SqlFixture, OnlySelectEverCompiles) {
    for (const char* text : {"INSERT INTO payments VALUES (9, 'acme', 1, 1.00, 'USD', 'x', '2026-01-01')",
                             "UPDATE payments SET amount = 0", "DELETE FROM payments",
                             "CREATE TABLE t (x INT)", "CREATE INDEX i ON payments (status)", "BEGIN", "COMMIT"}) {
        auto r = compiler->compile_sql(text, acme);
        ASSERT_TRUE(std::holds_alternative<Diagnostic>(r)) << text;
        EXPECT_EQ(std::get<Diagnostic>(r).code, Errc::mutation_blocked) << text;
    }
    auto stacked = compiler->compile_sql("SELECT 1; DROP TABLE payments", acme);
    ASSERT_TRUE(std::holds_alternative<Diagnostic>(stacked));
    EXPECT_EQ(std::get<Diagnostic>(stacked).code, Errc::not_understood);
    auto placeholder = compiler->compile_sql("SELECT * FROM payments WHERE id = ?", acme);
    EXPECT_EQ(std::get<Diagnostic>(placeholder).code, Errc::unsupported);
    EXPECT_EQ(refused("delete payments where status is rejected").code, Errc::mutation_blocked);
    EXPECT_EQ(must_run(*session, "SELECT count(*) FROM payments").rows[0][0], sql::Value{std::int64_t{6}});
}

// ------------------------------------------------------------------------- validation errors

TEST_F(Nl2SqlFixture, AmbiguityAndMismatchAreReportedNotGuessed) {
    EXPECT_EQ(refused("total amount of payments by name").code, Errc::ambiguous_field);  // customer or currency name
    EXPECT_EQ(refused("total amount by name").code, Errc::unknown_entity);  // no single table relates both
    EXPECT_EQ(refused("total amount of customers").code, Errc::no_join_path);              // would fan out
    EXPECT_EQ(refused("average status of payments").code, Errc::type_mismatch);
    EXPECT_EQ(refused("payments where amount is lots").code, Errc::invalid_value);
    EXPECT_EQ(refused("payments where amount contains 5").code, Errc::type_mismatch);
    EXPECT_EQ(refused("payments where amount is between 10 and 5").code, Errc::invalid_value);
    EXPECT_EQ(refused("top 20000 payments by amount").code, Errc::limit_exceeded);
    EXPECT_EQ(refused("customers in the last 3 days").code, Errc::unsupported);  // no date column
    EXPECT_EQ(refused("payments by status").code, Errc::unsupported);            // grouping without a measure
    EXPECT_EQ(refused("total amount by currency sorted by id").code, Errc::unsupported);
}

TEST_F(Nl2SqlFixture, PoliciesAreValidatedAgainstTheLiveCatalog) {
    DataSecurityPolicy bad = policy;
    bad.masks.push_back({"payments", "amount", MaskMethod::keep_last, 4, {}});
    EXPECT_EQ(validate(bad, db->catalog())->code, Errc::invalid_policy);
    bad = policy;
    bad.row_filters.push_back({"payments", "nope", RowFilterSource::tenant, {}, {}});
    EXPECT_EQ(validate(bad, db->catalog())->code, Errc::invalid_policy);
    bad = policy;
    bad.masks.push_back({"payments", "tenant", MaskMethod::redact, 4, {}});
    EXPECT_EQ(validate(bad, db->catalog())->code, Errc::invalid_policy);
    // A constant filter needs its value, and only a constant filter may carry one.
    bad = policy;
    bad.row_filters.push_back({"payments", "status", RowFilterSource::constant, {}, {}});
    EXPECT_EQ(validate(bad, db->catalog())->code, Errc::invalid_policy);
    bad = policy;
    bad.row_filters.push_back({"payments", "status", RowFilterSource::tenant, {}, "approved"});
    EXPECT_EQ(validate(bad, db->catalog())->code, Errc::invalid_policy);
    bad = policy;
    bad.row_filters.push_back({"payments", "status", RowFilterSource::constant, {}, "approved"});
    EXPECT_FALSE(validate(bad, db->catalog()));
    EXPECT_FALSE(validate(policy, db->catalog()));

    policy.masks.push_back({"payments", "status", MaskMethod::keep_last, 0, {}});
    rebuild();
    EXPECT_EQ(refused("show payments").code, Errc::invalid_policy);
}

TEST_F(Nl2SqlFixture, CompiledQueriesGoStaleWhenTheCatalogChanges) {
    const CompiledQuery q = compile("how many payments are there", acme);
    must_run(*session, "CREATE TABLE extra (x INT)");
    auto r = execute(*session, db->catalog(), q);
    ASSERT_TRUE(std::holds_alternative<Diagnostic>(r));
    EXPECT_EQ(std::get<Diagnostic>(r).code, Errc::stale_catalog);
    EXPECT_EQ(ask("how many payments are there"), Rows{"4"});  // Recompiled against the new version.
    // The lexicon follows the live catalog: the new table is vocabulary now.
    EXPECT_EQ(refused("show extras").code, Errc::table_not_permitted);
}

// ---------------------------------------------------------------------------- determinism

TEST_F(Nl2SqlFixture, OutputIsByteIdenticalAcrossRunsAndPhrasings) {
    const CompiledQuery first = compile("total amount of payments by currency", acme);
    for (int i = 0; i < 25; ++i) {
        Compiler fresh(db->catalog(), annotations, policy);
        auto again = fresh.compile_question("total amount of payments by currency", acme, kNow);
        ASSERT_TRUE(std::holds_alternative<CompiledQuery>(again));
        EXPECT_EQ(std::get<CompiledQuery>(again).sql, first.sql);
        EXPECT_EQ(std::get<CompiledQuery>(again).fingerprint, first.fingerprint);
    }
    for (const char* same : {"sum of amount per currency for payments", "Total Amount of Payments grouped by Currency",
                             "currency and total amount of payments", "total value of transactions by currency"}) {
        EXPECT_EQ(compile(same, acme).sql, first.sql) << same;
    }
    auto from_json = parse_intent_json(
        R"({"operation": "read", "entity": "payments", "measures": [{"aggregate": "sum", "field": "amount"}],
            "group_by": ["currency"]})");
    auto compiled = compiler->compile_intent(std::get<Intent>(from_json), acme, kNow);
    EXPECT_EQ(std::get<CompiledQuery>(compiled).sql, first.sql);
    EXPECT_EQ(std::get<CompiledQuery>(compiled).fingerprint, first.fingerprint);
    // A different viewer binds a different value: same SQL, different fingerprint.
    const CompiledQuery other = compile("total amount of payments by currency", globex);
    EXPECT_EQ(other.sql, first.sql);
    EXPECT_NE(other.fingerprint, first.fingerprint);
}

// ---------------------------------------------------------------------------------- fuzzing

TEST_F(Nl2SqlFixture, RandomQuestionsNeverEscapeTheirTenant) {
    const std::vector<std::string> vocabulary = {
        "show", "how many", "total", "average", "maximum", "count", "payments", "customers", "currencies",
        "amount", "status", "currency", "customer name", "name", "iban", "email", "segment", "id", "created",
        "where", "and", "or", "is", "is not", "over", "under", "between", "contains", "approved", "pending",
        "'USD'", "100", "2026-11-01", "by", "per", "sorted by", "desc", "top 3", "in the last 30 days",
        "this year", "since", "distinct", "delete", "drop", "update", "tenant", "globex", "password hash",
        "audit log", ",", "number of", "latest", "first 2", "with", "starts with", "'A'"};
    std::mt19937_64 rng(32);
    std::size_t compiled = 0;
    for (int i = 0; i < 3000; ++i) {
        std::string question;
        const std::size_t n = 1 + rng() % 8;
        for (std::size_t k = 0; k < n; ++k) {
            question += vocabulary[rng() % vocabulary.size()] + " ";
        }
        auto r = compiler->compile_question(question, acme, kNow);
        if (auto* d = std::get_if<Diagnostic>(&r)) {
            ASSERT_NE(d->code, Errc::catalog_validation_failed) << question << " -> " << d->message;
            ASSERT_LE(d->span.offset + d->span.length, question.size()) << question;
            continue;
        }
        const CompiledQuery& q = std::get<CompiledQuery>(r);
        ++compiled;
        ASSERT_TRUE(q.sql.starts_with("SELECT ")) << q.sql;
        auto executed = execute(*session, db->catalog(), q);
        ASSERT_TRUE(std::holds_alternative<sql::QueryResult>(executed))
            << question << "\n" << q.sql << "\n" << std::get<Diagnostic>(executed).message;
        for (const std::string& row : cells(std::get<sql::QueryResult>(executed))) {
            ASSERT_EQ(row.find("globex"), std::string::npos) << question << "\n" << q.sql;
            ASSERT_EQ(row.find("Gus"), std::string::npos) << question;
            ASSERT_EQ(row.find("99999"), std::string::npos) << question;
            ASSERT_EQ(row.find("DE89"), std::string::npos) << question;  // masked iban
            ASSERT_EQ(row.find("@acme"), std::string::npos) << question;  // masked email
            ASSERT_EQ(row.find("'h1'"), std::string::npos) << question;  // denied password hash
        }
    }
    EXPECT_GT(compiled, 150u);
    EXPECT_EQ(must_run(*session, "SELECT count(*) FROM payments").rows[0][0], sql::Value{std::int64_t{6}});
}

}  // namespace
