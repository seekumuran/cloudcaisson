#pragma once

// SQL database: parse -> bind -> optimize -> execute, over ACID transactions.
//
// Storage. Tables, indexes and the catalog live in one MvccStore (see src/storage/sql/codec.hpp
// for the key layout), so every statement is atomic, isolated (snapshot isolation by default,
// serializable on request) and, with a redo log, durable. DDL and data share the log, so a
// reopened database has exactly the committed tables, indexes and rows.
//
// Execution. A vectorized Volcano engine: operators pull column-major batches of up to
// DatabaseOptions::batch_size rows from their inputs.
//
// Sessions.
//   * Outside BEGIN ... COMMIT every statement runs in its own transaction (autocommit).
//   * BEGIN [ISOLATION LEVEL SERIALIZABLE] opens an explicit transaction. An error inside it
//     rolls back its work and leaves the session in a failed state: later statements fail
//     with transaction_state until ROLLBACK (or COMMIT, which then rolls back).
//   * Concurrent writers to the same row, or (serializable) to data another transaction read,
//     fail at commit with transaction_conflict; the transaction is rolled back and may be
//     retried.
//   * Constraints are enforced as rows are written: PRIMARY KEY / UNIQUE (unique_violation),
//     NOT NULL, CHECK, FOREIGN KEY with RESTRICT semantics for deletes and key updates.
//   * DDL (CREATE TABLE / CREATE INDEX) runs in its own transaction and is not allowed inside
//     BEGIN ... COMMIT. A transaction that wrote a table whose schema changed concurrently
//     (e.g. an index was added) fails at commit.
//
// Database and Session members are thread-safe; use one Session per thread.

#include "blackbox/storage/log_storage.hpp"
#include "blackbox/storage/sql/access_control.hpp"
#include "blackbox/storage/sql/catalog.hpp"
#include "blackbox/storage/sql/logical_plan.hpp"
#include "blackbox/storage/sql/optimizer.hpp"
#include "blackbox/storage/sql/statistics.hpp"
#include "blackbox/storage/sql/token.hpp"
#include "blackbox/storage/sql/types.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace blackbox::storage::sql {

/// What a session reports after every execute() call, successful or not (see
/// DatabaseOptions::statement_observer).
struct StatementEvent {
    std::string_view sql;
    const std::vector<Value>& parameters;
    std::string_view actor;  ///< Session::set_actor(), e.g. the verified principal.
    bool ok{false};
    std::string_view tag;     ///< "SELECT", "INSERT", ... (ok only)
    std::uint64_t rows_affected{0};
    std::size_t rows_returned{0};
    std::optional<SqlErrc> error;
    std::string_view error_message;
    bool in_transaction{false};  ///< Inside BEGIN ... COMMIT after the statement ran.
};

struct DatabaseOptions {
    storage::LogStorage* log{nullptr};  ///< Redo log for durability; null keeps everything in memory.
    bool sync_commits{false};
    std::size_t batch_size{1024};       ///< Rows per execution batch.
    OptimizerOptions optimizer;
    /// Fail closed: sessions opened without an AccessController refuse every statement.
    bool require_access_control{false};
    /// Called on the session's thread after every statement a session executes (including
    /// refused, failed and transaction-control statements), e.g. to append it to an audit log.
    /// Must not throw; exceptions are swallowed so an audit failure cannot corrupt a session.
    std::function<void(const StatementEvent&)> statement_observer;
};

struct QueryResult {
    std::string tag;                     ///< "SELECT", "INSERT", "UPDATE", "DELETE", "BEGIN", ...
    std::vector<OutputColumn> columns;   ///< SELECT only.
    std::vector<std::vector<Value>> rows;
    std::uint64_t rows_affected{0};      ///< INSERT / UPDATE / DELETE.
};

class Session;

class Database {
public:
    /// Opens a database, replaying `options.log` if given.
    [[nodiscard]] static SqlResult<std::unique_ptr<Database>> open(const DatabaseOptions& options = {});
    ~Database();
    Database(const Database&) = delete;
    Database& operator=(const Database&) = delete;

    [[nodiscard]] std::unique_ptr<Session> connect();
    /// A session whose every statement, row read and row write is checked by `access`
    /// (see access_control.hpp). A null controller is the same as connect().
    [[nodiscard]] std::unique_ptr<Session> connect(std::shared_ptr<AccessController> access);

    [[nodiscard]] const Catalog& catalog() const noexcept;
    [[nodiscard]] StatisticsCatalog& statistics() noexcept;

    /// Computes statistics for a table from all its committed rows (like ANALYZE).
    [[nodiscard]] SqlResult<TableStatistics> analyze(std::string_view table);

    struct State;

private:
    explicit Database(std::unique_ptr<State> state);
    std::unique_ptr<State> state_;
};

class Session {
public:
    ~Session();  ///< Rolls back an open transaction.
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;

    /// Executes one statement. `parameters` bind `?` placeholders in order; each is converted to
    /// the type the statement needs (as by assignment).
    [[nodiscard]] SqlResult<QueryResult> execute(std::string_view sql, const std::vector<Value>& parameters = {});

    /// The optimized physical plan of a SELECT / INSERT / UPDATE / DELETE.
    [[nodiscard]] SqlResult<std::string> explain(std::string_view sql, bool show_costs = false);

    [[nodiscard]] bool in_transaction() const noexcept;
    /// Who this session acts for, reported to DatabaseOptions::statement_observer.
    void set_actor(std::string actor) { actor_ = std::move(actor); }
    [[nodiscard]] const std::string& actor() const noexcept { return actor_; }
    [[nodiscard]] bool transaction_failed() const noexcept;

private:
    friend class Database;
    Session(Database::State& db, std::shared_ptr<AccessController> access);

    [[nodiscard]] SqlResult<QueryResult> execute_statement(std::string_view sql, const std::vector<Value>& parameters);

    /// Asks the controller about a bound statement; the denial, if any.
    [[nodiscard]] std::optional<SqlError> authorize(const LogicalPlan& plan, const PhysicalPlan* physical);

    struct Transaction;
    Database::State& db_;
    std::shared_ptr<AccessController> access_;
    std::string actor_;
    std::unique_ptr<Transaction> txn_;
};

}  // namespace blackbox::storage::sql
