// bb-policy on every database call: statement checks, row-level tenant isolation, column
// sensitivity, financial thresholds and dual control on writes, rules, DDL, expiry, hot swaps.

#include "blackbox/policy/sql_guard.hpp"

#include "policy_test_support.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <set>

namespace {

using namespace blackbox::policy;
using namespace blackbox::policy::testing;
using namespace blackbox::storage::sql;

QueryResult run(Session& session, std::string_view sql) {
    SqlResult<QueryResult> result = session.execute(sql);
    EXPECT_TRUE(result.ok()) << sql << "\n  -> " << (result.ok() ? "" : result.error().message);
    return result.ok() ? std::move(result).value() : QueryResult{};
}

SqlError fails(Session& session, std::string_view sql, SqlErrc code = SqlErrc::permission_denied) {
    SqlResult<QueryResult> result = session.execute(sql);
    EXPECT_FALSE(result.ok()) << "expected an error from: " << sql;
    if (result.ok()) {
        return {};
    }
    EXPECT_EQ(result.error().code, code) << sql << "\n  -> " << result.error().message;
    return result.error();
}

/// Every cell rendered as text, row by row.
std::vector<std::string> cells(const QueryResult& result) {
    std::vector<std::string> out;
    for (const auto& row : result.rows) {
        for (const Value& v : row) {
            out.push_back(format_value(v));
        }
    }
    return out;
}

std::int64_t count_of(Session& session, std::string_view sql) {
    const QueryResult r = run(session, sql);
    return r.rows.empty() ? -1 : std::get<std::int64_t>(r.rows[0][0]);
}

class SqlPolicyTest : public ::testing::Test {
protected:
    CredentialAuthority authority{"k1"};
    AuditLog audit;
    PolicyEngine engine{reference_policy(), &audit};
    std::unique_ptr<Database> db;
    std::unique_ptr<Session> admin;  // Unguarded: fixture setup and ground truth only.
    std::shared_ptr<TableResourceCatalog> catalog = std::make_shared<TableResourceCatalog>();
    std::shared_ptr<std::atomic<std::int64_t>> now = std::make_shared<std::atomic<std::int64_t>>(kNow);

    void SetUp() override {
        ASSERT_TRUE(authority.add_key("k1", secret('k')));
        auto opened = Database::open();
        ASSERT_TRUE(opened.ok());
        db = std::move(opened).value();
        admin = db->connect();
        run(*admin, "CREATE TABLE payments (id INT PRIMARY KEY, tenant TEXT NOT NULL, amount DECIMAL(14, 2) NOT NULL, "
                    "currency TEXT NOT NULL, status TEXT NOT NULL, memo TEXT)");
        run(*admin, "CREATE TABLE customers (id INT PRIMARY KEY, tenant TEXT, name TEXT, iban TEXT)");
        run(*admin, "CREATE TABLE profiles (id INT PRIMARY KEY, owner TEXT, bio TEXT)");
        run(*admin, "CREATE TABLE secrets (id INT PRIMARY KEY, tenant TEXT, value TEXT)");
        run(*admin, "INSERT INTO payments VALUES "
                    "(1, 'acme', 100.00, 'USD', 'draft', NULL), (2, 'acme', 2500.50, 'USD', 'approved', NULL), "
                    "(3, 'acme', 900.00, 'EUR', 'draft', NULL), (4, 'globex', 7000.00, 'USD', 'draft', 'g'), "
                    "(5, 'globex', 80000.00, 'USD', 'approved', 'g'), (6, 'globex', 15.00, 'EUR', 'draft', 'g')");
        run(*admin, "INSERT INTO customers VALUES (1, 'acme', 'Ann', 'DE89370400440532013000'), "
                    "(2, 'acme', 'Abe', 'FR1420041010050500013M02606'), (3, 'globex', 'Gus', 'GB82WEST12345698765432')");
        run(*admin, "INSERT INTO profiles VALUES (1, 'user:mia', 'mine'), (2, 'user:zed', 'theirs'), "
                    "(3, 'user:mia', 'also mine')");
        run(*admin, "INSERT INTO secrets VALUES (1, 'acme', 'hunter2')");

        TableResource payments;
        payments.table = "payments";
        payments.tenant_column = "tenant";
        payments.amount_column = "amount";
        payments.currency_column = "currency";
        payments.attribute_columns = {{"status", "status"}};
        catalog->add(payments);
        TableResource customers;
        customers.table = "customers";
        customers.tenant_column = "tenant";
        customers.column_sensitivity = {{"iban", Sensitivity::restricted}};
        catalog->add(customers);
        TableResource profiles;
        profiles.table = "profiles";
        profiles.attribute_columns = {{"owner", "owner"}};
        catalog->add(profiles);
        // "secrets" is deliberately unclassified: the catalog default (restricted) applies.
    }

    Clock clock() const {
        return [now = now] { return now->load(); };
    }

    GuardedSession login(const Principal& who, const Principal* co_signer = nullptr) {
        const std::string token = must_issue(authority, who);
        const std::string approval = co_signer != nullptr ? must_issue(authority, *co_signer) : std::string();
        auto opened = open_guarded_session(*db, engine, authority, token, catalog, clock(), approval);
        if (auto* error = std::get_if<std::error_code>(&opened)) {
            ADD_FAILURE() << "login failed: " << error->message();
            return {};
        }
        return std::move(std::get<GuardedSession>(opened));
    }
};

// ------------------------------------------------------------------------------ tenant isolation

TEST_F(SqlPolicyTest, EveryReadShapeSeesOnlyTheCallersTenant) {
    GuardedSession acme = login(principal("user:vic", "acme", {"viewer"}));
    const char* queries[] = {
        "SELECT * FROM payments",
        "SELECT id, tenant, memo FROM payments WHERE tenant = 'globex'",
        "SELECT id FROM payments WHERE id = 4",                       // primary-key index scan
        "SELECT id FROM payments WHERE id BETWEEN 1 AND 6 ORDER BY id DESC LIMIT 10",
        "SELECT tenant, sum(amount), count(*) FROM payments GROUP BY tenant",
        "SELECT p.id, c.name FROM payments p JOIN customers c ON c.tenant = p.tenant",
        "SELECT c.name FROM customers c LEFT JOIN payments p ON p.id = c.id + 3",
        "SELECT name FROM customers WHERE id IN (SELECT id FROM payments WHERE memo = 'g')",
        "SELECT name FROM customers WHERE EXISTS (SELECT 1 FROM payments WHERE tenant = 'globex')",
        "SELECT (SELECT max(amount) FROM payments), (SELECT count(*) FROM customers)",
        "SELECT DISTINCT tenant FROM payments",
    };
    for (const char* sql : queries) {
        const QueryResult result = run(*acme.session, sql);
        for (const std::string& cell : cells(result)) {
            EXPECT_EQ(cell.find("globex"), std::string::npos) << sql;
            EXPECT_EQ(cell.find("Gus"), std::string::npos) << sql;
            EXPECT_NE(cell, "80000.00") << sql;
            EXPECT_NE(cell, "'g'") << sql;
        }
    }
    EXPECT_EQ(count_of(*acme.session, "SELECT count(*) FROM payments"), 3);
    EXPECT_EQ(count_of(*acme.session, "SELECT count(*) FROM payments WHERE tenant = 'globex'"), 0);
    const QueryResult scalar = run(*acme.session, "SELECT (SELECT max(amount) FROM payments)");
    EXPECT_EQ(format_value(scalar.rows[0][0]), "2500.50");
    EXPECT_GT(acme.controller->stats().rows_hidden, 0u);
}

TEST_F(SqlPolicyTest, HiddenRowsCannotBeProbedThroughPredicateErrors) {
    // 1 / (id - 4) divides by zero only on globex's row 4: acme must not be able to tell it exists.
    GuardedSession acme = login(principal("user:vic", "acme", {"viewer"}));
    EXPECT_EQ(run(*acme.session, "SELECT id FROM payments WHERE 1 / (id - 4) > 0").rows.size(), 0u);
    GuardedSession globex = login(principal("user:gil", "globex", {"viewer"}));
    fails(*globex.session, "SELECT id FROM payments WHERE 1 / (id - 4) > 0", SqlErrc::division_by_zero);
}

TEST_F(SqlPolicyTest, WritesNeverReachAnotherTenantsRows) {
    GuardedSession clerk = login(principal("user:carl", "acme", {"clerk"}));
    EXPECT_EQ(run(*clerk.session, "UPDATE payments SET memo = 'touched' WHERE status = 'draft'").rows_affected, 2u);
    GuardedSession manager = login(principal("user:mona", "acme", {"manager"}));
    EXPECT_EQ(run(*manager.session, "DELETE FROM payments WHERE id = 4").rows_affected, 0u);
    EXPECT_EQ(run(*manager.session, "DELETE FROM payments WHERE tenant = 'globex'").rows_affected, 0u);
    // Ground truth: globex is untouched.
    EXPECT_EQ(count_of(*admin, "SELECT count(*) FROM payments WHERE tenant = 'globex' AND memo = 'g'"), 3);
    EXPECT_EQ(count_of(*admin, "SELECT count(*) FROM payments WHERE memo = 'touched'"), 2);

    // Writing a row into another tenant, or moving one there, is refused and rolled back.
    const SqlError insert = fails(*clerk.session, "INSERT INTO payments VALUES (7, 'globex', 1.00, 'USD', 'draft', NULL)");
    EXPECT_NE(insert.message.find("tenant_mismatch"), std::string::npos) << insert.message;
    fails(*clerk.session, "UPDATE payments SET tenant = 'globex' WHERE id = 1");
    EXPECT_EQ(count_of(*admin, "SELECT count(*) FROM payments WHERE tenant = 'acme'"), 3);
    EXPECT_EQ(count_of(*admin, "SELECT count(*) FROM payments"), 6);
}

TEST_F(SqlPolicyTest, CrossTenantRolesSeeEverything) {
    GuardedSession auditor = login(principal("user:aud", "platform", {"auditor"}));
    EXPECT_EQ(count_of(*auditor.session, "SELECT count(*) FROM payments"), 6);
    EXPECT_EQ(count_of(*auditor.session, "SELECT count(*) FROM customers"), 3);
    fails(*auditor.session, "UPDATE payments SET memo = 'x'");  // Read-only role.
}

// ---------------------------------------------------------------------------- column sensitivity

TEST_F(SqlPolicyTest, RestrictedColumnsNeedRestrictedClearance) {
    GuardedSession vic = login(principal("user:vic", "acme", {"viewer"}, Sensitivity::confidential));
    EXPECT_EQ(run(*vic.session, "SELECT name FROM customers ORDER BY id").rows.size(), 2u);
    const char* leaks[] = {
        "SELECT * FROM customers",
        "SELECT iban FROM customers",
        "SELECT name FROM customers WHERE iban LIKE 'DE%'",          // a predicate reveals iban
        "SELECT count(*) FROM customers WHERE iban = 'x'",
        "SELECT name FROM customers ORDER BY iban",
        "SELECT p.id FROM payments p JOIN customers c ON c.iban = p.memo",
        "SELECT id FROM payments WHERE memo IN (SELECT iban FROM customers)",
    };
    for (const char* sql : leaks) {
        const SqlError error = fails(*vic.session, sql);
        EXPECT_NE(error.message.find("insufficient_clearance"), std::string::npos) << sql << ": " << error.message;
    }
    const SqlResult<std::string> plan = vic.session->explain("SELECT iban FROM customers");
    ASSERT_FALSE(plan.ok());
    EXPECT_EQ(plan.error().code, SqlErrc::permission_denied);

    GuardedSession cleared = login(principal("user:rae", "acme", {"viewer"}, Sensitivity::restricted));
    EXPECT_EQ(run(*cleared.session, "SELECT iban FROM customers").rows.size(), 2u);
}

TEST_F(SqlPolicyTest, UnclassifiedTablesFailClosed) {
    GuardedSession auditor = login(principal("user:aud", "platform", {"auditor"}, Sensitivity::confidential));
    const SqlError error = fails(*auditor.session, "SELECT * FROM secrets");
    EXPECT_NE(error.message.find("insufficient_clearance"), std::string::npos) << error.message;
}

// ------------------------------------------------------------------------- financial thresholds

TEST_F(SqlPolicyTest, ApprovalLimitsApplyToEveryRowWritten) {
    GuardedSession clerk = login(principal("user:carl", "acme", {"clerk"}));
    run(*clerk.session, "INSERT INTO payments VALUES (10, 'acme', 10000.00, 'USD', 'draft', NULL)");
    const SqlError over = fails(*clerk.session, "INSERT INTO payments VALUES (11, 'acme', 10000.01, 'USD', 'draft', NULL)");
    EXPECT_NE(over.message.find("approval_limit_exceeded"), std::string::npos) << over.message;
    fails(*clerk.session, "INSERT INTO payments VALUES (11, 'acme', 5000.01, 'EUR', 'draft', NULL)");
    fails(*clerk.session, "INSERT INTO payments VALUES (11, 'acme', 1.00, 'JPY', 'draft', NULL)");

    // One row over the limit fails the whole multi-row statement atomically.
    fails(*clerk.session, "INSERT INTO payments VALUES (20, 'acme', 1.00, 'USD', 'draft', NULL), "
                          "(21, 'acme', 99999.00, 'USD', 'draft', NULL), (22, 'acme', 2.00, 'USD', 'draft', NULL)");
    EXPECT_EQ(count_of(*admin, "SELECT count(*) FROM payments WHERE id >= 20"), 0);

    // Raising an amount past the limit is an update of a financial value: refused.
    fails(*clerk.session, "UPDATE payments SET amount = amount * 101 WHERE id = 1");
    EXPECT_EQ(format_value(run(*admin, "SELECT amount FROM payments WHERE id = 1").rows[0][0]), "100.00");
}

TEST_F(SqlPolicyTest, DeniedWriteInsideATransactionAbortsIt) {
    GuardedSession clerk = login(principal("user:carl", "acme", {"clerk"}));
    run(*clerk.session, "BEGIN");
    run(*clerk.session, "INSERT INTO payments VALUES (30, 'acme', 10.00, 'USD', 'draft', NULL)");
    fails(*clerk.session, "INSERT INTO payments VALUES (31, 'acme', 20000.00, 'USD', 'draft', NULL)");
    EXPECT_TRUE(clerk.session->transaction_failed());
    fails(*clerk.session, "SELECT 1", SqlErrc::transaction_state);
    EXPECT_EQ(run(*clerk.session, "COMMIT").tag, "ROLLBACK");
    EXPECT_EQ(count_of(*admin, "SELECT count(*) FROM payments WHERE id >= 30"), 0);
}

TEST_F(SqlPolicyTest, DualControlNeedsAnotherQualifiedCoSigner) {
    const Principal mona = principal("user:mona", "acme", {"manager"});
    const char* big = "INSERT INTO payments VALUES (40, 'acme', 60000.00, 'USD', 'draft', NULL)";
    GuardedSession alone = login(mona);
    const SqlError error = fails(*alone.session, big);
    EXPECT_NE(error.message.find("dual_control_required"), std::string::npos) << error.message;

    const Principal clerk = principal("user:carl", "acme", {"clerk"});
    GuardedSession weak = login(mona, &clerk);
    fails(*weak.session, big);

    const Principal max = principal("user:max", "acme", {"manager"});
    GuardedSession cosigned = login(mona, &max);
    run(*cosigned.session, big);
    EXPECT_EQ(count_of(*admin, "SELECT count(*) FROM payments WHERE id = 40"), 1);

    // A co-signer token that does not verify blocks the session outright.
    auto forged = open_guarded_session(*db, engine, authority, must_issue(authority, mona), catalog, clock(),
                                       "bbp1.k1.00.00");
    EXPECT_TRUE(std::holds_alternative<std::error_code>(forged));
}

// ---------------------------------------------------------------------------------------- rules

TEST_F(SqlPolicyTest, RulesSeeRowAttributesOnBothImages) {
    GuardedSession clerk = login(principal("user:carl", "acme", {"clerk"}));
    // Old image: payment 2 is approved, so clerks cannot edit it ...
    const SqlError edit = fails(*clerk.session, "UPDATE payments SET memo = 'x' WHERE id = 2");
    EXPECT_NE(edit.message.find("approved-is-final"), std::string::npos) << edit.message;
    EXPECT_NE(edit.message.find("existing row"), std::string::npos) << edit.message;
    // ... new image: nor approve a draft themselves.
    fails(*clerk.session, "UPDATE payments SET status = 'approved' WHERE id = 1");
    GuardedSession manager = login(principal("user:mona", "acme", {"manager"}));
    EXPECT_EQ(run(*manager.session, "UPDATE payments SET status = 'approved' WHERE id = 1").rows_affected, 1u);

    GuardedSession no_mfa = login(principal("user:carl", "acme", {"clerk"}, Sensitivity::confidential, false));
    EXPECT_EQ(count_of(*no_mfa.session, "SELECT count(*) FROM payments"), 3);
    fails(*no_mfa.session, "INSERT INTO payments VALUES (50, 'acme', 1.00, 'USD', 'draft', NULL)");
}

TEST_F(SqlPolicyTest, PermitRulesGrantRowByRow) {
    GuardedSession mia = login(principal("user:mia", "acme", {"member"}));
    const QueryResult mine = run(*mia.session, "SELECT id FROM profiles ORDER BY id");
    ASSERT_EQ(mine.rows.size(), 2u);
    EXPECT_EQ(std::get<std::int64_t>(mine.rows[1][0]), 3);
    EXPECT_EQ(run(*mia.session, "UPDATE profiles SET bio = 'x'").rows_affected, 2u);
    EXPECT_EQ(count_of(*admin, "SELECT count(*) FROM profiles WHERE bio = 'theirs'"), 1);
    // Handing a profile to someone else fails: the new image is no longer hers.
    fails(*mia.session, "UPDATE profiles SET owner = 'user:zed' WHERE id = 1");
    fails(*mia.session, "DELETE FROM profiles");  // No rule or role grants delete.
    fails(*mia.session, "SELECT * FROM payments");
}

// --------------------------------------------------------------------------------- DDL, identity

TEST_F(SqlPolicyTest, DdlNeedsItsOwnGrant) {
    GuardedSession vic = login(principal("user:vic", "acme", {"viewer"}));
    fails(*vic.session, "CREATE TABLE t (x INT)");
    fails(*vic.session, "CREATE INDEX idx ON payments (memo)");
    GuardedSession dba = login(principal("user:dee", "acme", {"dba"}, Sensitivity::confidential));
    run(*dba.session, "CREATE INDEX payments_memo ON payments (memo)");
    // Indexing a restricted column materializes it: needs restricted clearance.
    fails(*dba.session, "CREATE INDEX customers_iban ON customers (iban)");
    EXPECT_FALSE(db->catalog().find_table("t"));
}

TEST_F(SqlPolicyTest, ExpiringCredentialsStopTheSession) {
    GuardedSession vic = login(principal("user:vic", "acme", {"viewer"}));
    EXPECT_EQ(count_of(*vic.session, "SELECT count(*) FROM customers"), 2);
    now->store(kNow + kHour);
    const SqlError error = fails(*vic.session, "SELECT count(*) FROM customers");
    EXPECT_NE(error.message.find("credential_expired"), std::string::npos) << error.message;

    auto late = open_guarded_session(*db, engine, authority, must_issue(authority, principal("u", "acme", {"viewer"})),
                                     catalog, clock());
    ASSERT_TRUE(std::holds_alternative<std::error_code>(late));
    EXPECT_EQ(std::get<std::error_code>(late), CredentialErrc::expired);
    auto garbage = open_guarded_session(*db, engine, authority, "not a token", catalog, clock());
    EXPECT_EQ(std::get<std::error_code>(garbage), CredentialErrc::malformed);
}

TEST_F(SqlPolicyTest, PolicyChangesApplyToOpenSessions) {
    GuardedSession vic = login(principal("user:vic", "acme", {"viewer"}));
    EXPECT_EQ(count_of(*vic.session, "SELECT count(*) FROM payments"), 3);
    engine.install(compile(R"({"version": "lockdown", "roles": {"viewer": {}}})"));
    const SqlError error = fails(*vic.session, "SELECT count(*) FROM payments");
    EXPECT_NE(error.message.find("no_grant"), std::string::npos);
    EXPECT_EQ(vic.controller->last_denial().policy_version, "lockdown");
    engine.install(reference_policy());
    EXPECT_EQ(count_of(*vic.session, "SELECT count(*) FROM payments"), 3);
}

TEST_F(SqlPolicyTest, DecisionsAreAuditedInAnIntactChain) {
    GuardedSession clerk = login(principal("user:carl", "acme", {"clerk"}));
    run(*clerk.session, "INSERT INTO payments VALUES (60, 'acme', 5.00, 'USD', 'draft', NULL)");
    fails(*clerk.session, "INSERT INTO payments VALUES (61, 'acme', 50000.00, 'USD', 'draft', NULL)");
    const std::vector<AuditRecord> records = audit.records();
    ASSERT_GE(records.size(), 4u);  // two statements, two row writes
    EXPECT_FALSE(audit.verify());
    const auto denied = std::find_if(records.begin(), records.end(), [](const AuditRecord& r) {
        return r.code == DecisionCode::approval_limit_exceeded;
    });
    ASSERT_NE(denied, records.end());
    EXPECT_EQ(denied->subject, "user:carl");
    EXPECT_EQ(denied->resource, "table/payments@acme");
    EXPECT_EQ(denied->action, "db.insert");
}

// ------------------------------------------------------------------------- fail-closed database

TEST(SqlPolicyRequired, UnguardedSessionsAreRefused) {
    DatabaseOptions options;
    options.require_access_control = true;
    auto opened = Database::open(options);
    ASSERT_TRUE(opened.ok());
    auto db = std::move(opened).value();
    auto bare = db->connect();
    fails(*bare, "CREATE TABLE t (x INT)");
    fails(*bare, "BEGIN");
    EXPECT_FALSE(bare->explain("SELECT 1").ok());

    PolicyEngine engine(compile(R"({"version": "v", "roles": {"admin": {"grants": [{"actions": ["*"], "resources": ["*"]}]}}})"));
    auto catalog = std::make_shared<TableResourceCatalog>(Sensitivity::internal);
    auto admin = std::make_shared<PolicyAccessController>(engine, principal("root", "ops", {"admin"}), catalog,
                                                          [] { return kNow; });
    auto session = db->connect(admin);
    run(*session, "CREATE TABLE t (x INT)");
    run(*session, "INSERT INTO t VALUES (1), (2)");
    EXPECT_EQ(count_of(*session, "SELECT count(*) FROM t"), 2);
}

// ------------------------------------------------------------------- what statements are seen as

class RecordingController final : public AccessController {
public:
    std::vector<StatementAccess> statements;
    std::size_t rows_seen{0};
    std::size_t writes_seen{0};
    std::optional<std::string> check_statement(const StatementAccess& access) override {
        statements.push_back(access);
        return std::nullopt;
    }
    bool row_visible(const TableSchema&, const std::vector<Value>&) override {
        ++rows_seen;
        return true;
    }
    std::optional<std::string> check_row_write(AccessAction, const TableSchema&, const std::vector<Value>*,
                                               const std::vector<Value>*) override {
        ++writes_seen;
        return std::nullopt;
    }
};

TEST_F(SqlPolicyTest, StatementSummariesNameEveryColumnTouched) {
    auto recorder = std::make_shared<RecordingController>();
    auto session = db->connect(recorder);
    const auto summary = [&](std::string_view sql) {
        recorder->statements.clear();
        run(*session, sql);
        EXPECT_EQ(recorder->statements.size(), 1u) << sql;
        return recorder->statements.empty() ? StatementAccess{} : recorder->statements.back();
    };
    using Cols = std::vector<std::string>;

    StatementAccess s = summary("SELECT name FROM customers WHERE iban = 'x'");
    ASSERT_EQ(s.tables.size(), 1u);
    EXPECT_EQ(s.tables[0].action, AccessAction::select);
    EXPECT_EQ(s.tables[0].columns_read, (Cols{"iban", "name"}));

    s = summary("SELECT id FROM payments WHERE id = 3");
    EXPECT_EQ(s.find("payments", AccessAction::select)->columns_read, (Cols{"id"}));

    s = summary("UPDATE payments SET memo = status WHERE amount > 5");
    const TableUse* update = s.find("payments", AccessAction::update);
    ASSERT_NE(update, nullptr);
    EXPECT_EQ(update->columns_read, (Cols{"amount", "status"}));
    EXPECT_EQ(update->columns_written, (Cols{"memo"}));
    EXPECT_EQ(s.tables.size(), 1u);

    s = summary("DELETE FROM payments WHERE id IN (SELECT id FROM customers WHERE iban = 'nope')");
    ASSERT_NE(s.find("payments", AccessAction::delete_), nullptr);
    EXPECT_EQ(s.find("payments", AccessAction::delete_)->columns_read, (Cols{"id"}));
    ASSERT_NE(s.find("customers", AccessAction::select), nullptr);
    EXPECT_EQ(s.find("customers", AccessAction::select)->columns_read, (Cols{"iban", "id"}));

    s = summary("INSERT INTO profiles VALUES (9, 'u', 'b')");
    EXPECT_EQ(s.find("profiles", AccessAction::insert)->columns_written, (Cols{"bio", "id", "owner"}));

    s = summary("CREATE INDEX profiles_owner ON profiles (owner)");
    EXPECT_EQ(s.find("profiles", AccessAction::create_index)->columns_read, (Cols{"owner"}));

    // Every row the statements read or wrote went through the controller.
    recorder->rows_seen = 0;
    recorder->writes_seen = 0;
    run(*session, "UPDATE payments SET memo = 'r' WHERE tenant = 'acme'");
    EXPECT_EQ(recorder->rows_seen, 6u);   // all rows scanned (no index on tenant)
    EXPECT_EQ(recorder->writes_seen, 3u);
}

}  // namespace
