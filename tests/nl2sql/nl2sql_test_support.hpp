#pragma once

#include "blackbox/nl2sql/compiler.hpp"
#include "blackbox/storage/sql/database.hpp"

#include <gtest/gtest.h>

#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace blackbox::nl2sql::testing {

namespace sql = storage::sql;

/// 2026-12-04T10:00:00Z, a Friday.
inline constexpr sql::Timestamp kNow{1'796'378'400'000'000};

inline sql::QueryResult must_run(sql::Session& session, std::string_view text) {
    auto r = session.execute(text);
    EXPECT_TRUE(r.ok()) << text << " -> " << (r.ok() ? "" : r.error().message);
    return r.ok() ? std::move(r).value() : sql::QueryResult{};
}

inline std::vector<std::string> cells(const sql::QueryResult& result) {
    std::vector<std::string> out;
    for (const auto& row : result.rows) {
        std::string line;
        for (std::size_t i = 0; i < row.size(); ++i) {
            line += (i == 0 ? "" : "|") + sql::format_value(row[i]);
        }
        out.push_back(line);
    }
    return out;
}

/// Two tenants' payments and customers, a reference table, and a table with no policy.
class Nl2SqlFixture : public ::testing::Test {
protected:
    std::unique_ptr<sql::Database> db;
    std::unique_ptr<sql::Session> session;
    DataSecurityPolicy policy;
    Annotations annotations;
    std::unique_ptr<Compiler> compiler;
    SecurityContext acme{"user:ann", "acme", {"analyst"}};
    SecurityContext globex{"user:gil", "globex", {"analyst"}};

    void SetUp() override {
        auto opened = sql::Database::open();
        ASSERT_TRUE(opened.ok());
        db = std::move(opened).value();
        session = db->connect();
        must_run(*session, "CREATE TABLE currencies (code TEXT PRIMARY KEY, name TEXT NOT NULL)");
        must_run(*session, "CREATE TABLE customers (id INT PRIMARY KEY, tenant TEXT NOT NULL, name TEXT NOT NULL, "
                           "email TEXT, iban TEXT, segment TEXT, password_hash TEXT)");
        must_run(*session, "CREATE TABLE payments (id INT PRIMARY KEY, tenant TEXT NOT NULL, "
                           "customer_id INT REFERENCES customers, amount DECIMAL(12, 2) NOT NULL, "
                           "currency TEXT NOT NULL REFERENCES currencies (code), status TEXT NOT NULL, "
                           "created DATE NOT NULL)");
        must_run(*session, "CREATE TABLE audit_log (id INT PRIMARY KEY, message TEXT)");
        must_run(*session, "INSERT INTO currencies VALUES ('USD', 'US Dollar'), ('EUR', 'Euro'), ('GBP', 'Pound')");
        must_run(*session, "INSERT INTO customers VALUES "
                           "(1, 'acme', 'Ann', 'ann@acme.test', 'DE89370400440532013000', 'retail', 'h1'), "
                           "(2, 'acme', 'Abe', 'abe@acme.test', 'FR1420041010050500013M02606', 'corporate', 'h2'), "
                           "(3, 'globex', 'Gus', 'gus@globex.test', 'GB82WEST12345698765432', 'retail', 'h3')");
        must_run(*session, "INSERT INTO payments VALUES "
                           "(1, 'acme', 1, 100.00, 'USD', 'approved', '2026-12-01'), "
                           "(2, 'acme', 1, 250.50, 'EUR', 'pending', '2026-11-20'), "
                           "(3, 'acme', 2, 1000.00, 'USD', 'approved', '2026-10-15'), "
                           "(4, 'acme', 2, 75.25, 'USD', 'rejected', '2025-06-30'), "
                           "(5, 'globex', 3, 99999.00, 'USD', 'approved', '2026-12-02'), "
                           "(6, 'globex', 3, 5.00, 'GBP', 'approved', '2026-12-03')");
        must_run(*session, "INSERT INTO audit_log VALUES (1, 'secret')");

        policy.row_filters = {{"customers", "tenant", RowFilterSource::tenant, {"auditor"}, {}},
                              {"payments", "tenant", RowFilterSource::tenant, {"auditor"}, {}}};
        policy.masks = {{"customers", "iban", MaskMethod::keep_last, 4, {"finance"}},
                        {"customers", "email", MaskMethod::email, 4, {"finance"}},
                        {"customers", "password_hash", MaskMethod::deny, 4, {}}};
        policy.unrestricted_tables = {"currencies"};
        annotations.table_synonyms["payments"] = {"transaction", "transfer"};
        annotations.column_synonyms["payments.amount"] = {"value", "money"};
        annotations.column_synonyms["payments.created"] = {"date", "created on"};
        rebuild();
    }

    void rebuild(CompilerOptions options = {}) {
        compiler = std::make_unique<Compiler>(db->catalog(), annotations, policy, options);
    }

    CompiledQuery compile(std::string_view question, const SecurityContext& viewer) {
        auto r = compiler->compile_question(question, viewer, kNow);
        if (auto* d = std::get_if<Diagnostic>(&r)) {
            ADD_FAILURE() << "'" << question << "' -> " << to_string(d->code) << ": " << d->message;
            return {};
        }
        return std::get<CompiledQuery>(r);
    }

    std::vector<std::string> ask(std::string_view question, const SecurityContext* viewer = nullptr) {
        const CompiledQuery q = compile(question, viewer != nullptr ? *viewer : acme);
        if (q.sql.empty()) {
            return {"<compile failed>"};
        }
        auto r = execute(*session, db->catalog(), q);
        if (auto* d = std::get_if<Diagnostic>(&r)) {
            ADD_FAILURE() << question << "\n  " << q.sql << "\n  -> " << d->message;
            return {"<execution failed>"};
        }
        return cells(std::get<sql::QueryResult>(r));
    }

    Diagnostic refused(std::string_view question, const SecurityContext* viewer = nullptr) {
        auto r = compiler->compile_question(question, viewer != nullptr ? *viewer : acme, kNow);
        if (auto* q = std::get_if<CompiledQuery>(&r)) {
            ADD_FAILURE() << "'" << question << "' compiled, expected a refusal:\n  " << q->sql;
            return {};
        }
        return std::get<Diagnostic>(r);
    }

    std::vector<std::string> run_sql(std::string_view text, const SecurityContext& viewer) {
        auto r = compiler->compile_sql(text, viewer);
        if (auto* d = std::get_if<Diagnostic>(&r)) {
            ADD_FAILURE() << text << " -> " << to_string(d->code) << ": " << d->message;
            return {"<compile failed>"};
        }
        auto executed = execute(*session, db->catalog(), std::get<CompiledQuery>(r));
        if (auto* d = std::get_if<Diagnostic>(&executed)) {
            ADD_FAILURE() << std::get<CompiledQuery>(r).sql << " -> " << d->message;
            return {"<execution failed>"};
        }
        return cells(std::get<sql::QueryResult>(executed));
    }
};

}  // namespace blackbox::nl2sql::testing
