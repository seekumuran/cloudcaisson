#include "blackbox/storage/sql/database.hpp"

#include "blackbox/storage/mvcc.hpp"
#include "blackbox/storage/sql/binder.hpp"
#include "blackbox/storage/sql/parser.hpp"
#include "blackbox/storage/storage_error.hpp"
#include "access_summary.hpp"
#include "codec.hpp"
#include "execution.hpp"

#include <algorithm>
#include <chrono>
#include <exception>
#include <map>
#include <mutex>
#include <shared_mutex>
#include <stdexcept>
#include <utility>

namespace blackbox::storage::sql {

struct Database::State final : detail::RowIdSource {
    DatabaseOptions options;
    std::unique_ptr<storage::MvccStore> store;
    Catalog catalog;
    StatisticsCatalog statistics;
    /// DDL holds it exclusively; commits hold it shared while checking their schemas.
    std::shared_mutex ddl_mutex;

    std::mutex row_id_mutex;
    std::map<TableId, std::uint64_t> next_row_ids;

    std::uint64_t next_row_id(const TableSchema& table) override {
        const std::lock_guard lock(row_id_mutex);
        auto it = next_row_ids.find(table.id);
        if (it == next_row_ids.end()) {
            // First insert into this table in this process: continue after the largest stored id.
            // Every transaction of an earlier process has finished, so no larger id is in flight.
            std::uint64_t largest = 0;
            const std::string prefix = detail::table_prefix(table.id);
            const std::string end = detail::prefix_successor(prefix);
            auto txn = store->begin();
            (void)txn->scan(detail::bytes_of(prefix), detail::bytes_of(end), [&](ByteView key, ByteView) {
                const std::string_view k = detail::text_of(key);
                if (k.size() > prefix.size() && k < std::string_view(end)) {
                    largest = std::max(largest, detail::parse_row_id(k.substr(prefix.size())).value_or(0));
                }
                return true;
            });
            txn->abort();
            it = next_row_ids.emplace(table.id, largest + 1).first;
        }
        return it->second++;
    }
};

namespace {

SqlError error(SqlErrc code, std::string message) { return SqlError{code, std::move(message), {}}; }

SqlError storage_error(std::error_code ec) {
    if (ec == StorageErrc::write_conflict || ec == StorageErrc::serialization_failure) {
        return error(SqlErrc::transaction_conflict,
                     "could not serialize access due to concurrent update (" + ec.message() +
                         "); the transaction was rolled back");
    }
    return error(SqlErrc::storage_failure, "storage error: " + ec.message());
}

LogicalType type_of(const Value& value) {
    return std::visit(
        [](const auto& v) -> LogicalType {
            using V = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<V, NullValue>) {
                return LogicalType::of(TypeId::null_);
            } else if constexpr (std::is_same_v<V, bool>) {
                return LogicalType::of(TypeId::boolean);
            } else if constexpr (std::is_same_v<V, std::int64_t>) {
                return LogicalType::of(TypeId::bigint);
            } else if constexpr (std::is_same_v<V, double>) {
                return LogicalType::of(TypeId::double_);
            } else if constexpr (std::is_same_v<V, Decimal>) {
                return LogicalType::decimal(kMaxDecimalPrecision, v.scale);
            } else if constexpr (std::is_same_v<V, std::string>) {
                return LogicalType::of(TypeId::text);
            } else if constexpr (std::is_same_v<V, std::vector<std::uint8_t>>) {
                return LogicalType::of(TypeId::blob);
            } else if constexpr (std::is_same_v<V, Date>) {
                return LogicalType::of(TypeId::date);
            } else {
                return LogicalType::of(TypeId::timestamp);
            }
        },
        value);
}

Timestamp current_time() {
    const auto micros = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::system_clock::now().time_since_epoch());
    return Timestamp{static_cast<std::int64_t>(micros.count())};
}

/// Writes the catalog into `txn` and commits it.
std::optional<SqlError> persist_catalog(const Catalog& catalog, storage::MvccTransaction& txn) {
    const std::vector<std::byte> bytes = catalog.serialize();
    if (const std::error_code ec = txn.put(detail::bytes_of(detail::kCatalogKey), bytes)) {
        txn.abort();
        return storage_error(ec);
    }
    if (const std::error_code ec = txn.commit()) {
        return storage_error(ec);
    }
    return std::nullopt;
}

}  // namespace

// ---------------------------------------------------------------------------------------------
// Database
// ---------------------------------------------------------------------------------------------

Database::Database(std::unique_ptr<State> state) : state_(std::move(state)) {}
Database::~Database() = default;

SqlResult<std::unique_ptr<Database>> Database::open(const DatabaseOptions& options) {
    auto state = std::make_unique<State>();
    state->options = options;
    if (state->options.batch_size == 0) {
        state->options.batch_size = 1;
    }
    storage::MvccOptions mvcc;
    mvcc.log = options.log;
    mvcc.sync_commits = options.sync_commits;
    if (const std::error_code ec = storage::MvccStore::open(mvcc, state->store)) {
        return storage_error(ec);
    }
    auto txn = state->store->begin();
    std::vector<std::byte> bytes;
    const std::error_code ec = txn->get(detail::bytes_of(detail::kCatalogKey), bytes);
    txn->abort();
    if (!ec) {
        SqlResult<std::size_t> loaded = state->catalog.deserialize(bytes);
        if (!loaded) {
            return loaded.error();
        }
    } else if (ec != StorageErrc::key_not_found) {
        return storage_error(ec);
    }
    return std::unique_ptr<Database>(new Database(std::move(state)));
}

std::unique_ptr<Session> Database::connect() { return std::unique_ptr<Session>(new Session(*state_, nullptr)); }

std::unique_ptr<Session> Database::connect(std::shared_ptr<AccessController> access) {
    return std::unique_ptr<Session>(new Session(*state_, std::move(access)));
}

const Catalog& Database::catalog() const noexcept { return state_->catalog; }

StatisticsCatalog& Database::statistics() noexcept { return state_->statistics; }

SqlResult<TableStatistics> Database::analyze(std::string_view table_name) {
    const std::shared_ptr<const TableSchema> table = state_->catalog.find_table(table_name);
    if (!table) {
        return error(SqlErrc::unknown_table, "table \"" + std::string(table_name) + "\" does not exist");
    }
    auto txn = state_->store->begin();
    detail::ExecutionContext ctx;
    ctx.txn = txn.get();
    ctx.catalog = &state_->catalog;
    ctx.row_ids = state_.get();
    ctx.batch_size = state_->options.batch_size;
    std::vector<std::vector<Value>> rows;
    try {
        detail::TableAccess access(ctx);
        const std::string prefix = detail::table_prefix(table->id);
        const std::string end = detail::prefix_successor(prefix);
        std::string start = prefix;
        for (;;) {
            const auto entries = access.range(start, end, ctx.batch_size);
            for (const auto& entry : entries) {
                auto row = detail::decode_row(entry.value, table->columns.size());
                if (!row) {
                    return error(SqlErrc::storage_failure, "corrupt row in table \"" + table->name + "\"");
                }
                rows.push_back(std::move(*row));
            }
            if (entries.size() < ctx.batch_size) {
                break;
            }
            start = entries.back().key + '\0';
        }
    } catch (detail::ExecutionFailure& failure) {
        return std::move(failure.error);
    }
    txn->abort();
    TableStatistics stats = analyze_rows(*table, rows);
    state_->statistics.set(table->id, stats);
    return stats;
}

// ---------------------------------------------------------------------------------------------
// Session
// ---------------------------------------------------------------------------------------------

struct Session::Transaction {
    std::unique_ptr<storage::MvccTransaction> txn;
    bool failed{false};
    std::map<TableId, std::shared_ptr<const TableSchema>> written;
};

namespace {

/// Commits after checking that no table this transaction wrote changed schema meanwhile.
std::optional<SqlError> commit_checked(Database::State& db, storage::MvccTransaction& txn,
                                       const std::map<TableId, std::shared_ptr<const TableSchema>>& written) {
    const std::shared_lock lock(db.ddl_mutex);
    for (const auto& [id, schema] : written) {
        if (db.catalog.find_table(id) != schema) {
            txn.abort();
            return error(SqlErrc::transaction_conflict, "table \"" + schema->name +
                                                            "\" was altered by a concurrent transaction; the "
                                                            "transaction was rolled back");
        }
    }
    if (const std::error_code ec = txn.commit()) {
        return storage_error(ec);
    }
    return std::nullopt;
}

}  // namespace

Session::Session(Database::State& db, std::shared_ptr<AccessController> access) : db_(db), access_(std::move(access)) {}

std::optional<SqlError> Session::authorize(const LogicalPlan& plan, const PhysicalPlan* physical) {
    if (!access_) {
        return std::nullopt;
    }
    try {
        const StatementAccess summary = physical != nullptr ? detail::summarize_access(*physical)
                                                            : detail::summarize_ddl(plan);
        if (std::optional<std::string> denied = access_->check_statement(summary)) {
            return error(SqlErrc::permission_denied, std::move(*denied));
        }
        return std::nullopt;
    } catch (const std::exception& failure) {
        // A controller that cannot decide denies: enforcement fails closed.
        return error(SqlErrc::permission_denied, std::string("access check failed: ") + failure.what());
    }
}

Session::~Session() {
    if (txn_ && txn_->txn) {
        txn_->txn->abort();
    }
}

bool Session::in_transaction() const noexcept { return txn_ != nullptr; }

bool Session::transaction_failed() const noexcept { return txn_ != nullptr && txn_->failed; }

SqlResult<std::string> Session::explain(std::string_view sql, bool show_costs) {
    if (!access_ && db_.options.require_access_control) {
        return error(SqlErrc::permission_denied, "this database requires an access-controlled session");
    }
    SqlResult<BoundStatement> bound = plan_query(db_.catalog, sql);
    if (!bound) {
        return bound.error();
    }
    const LogicalPlan& plan = bound.value().plan;
    if (plan.is<LogicalCreateTable>() || plan.is<LogicalCreateIndex>()) {
        return error(SqlErrc::unsupported, "EXPLAIN applies to queries and DML, not DDL");
    }
    const PhysicalPlan physical = Optimizer(&db_.statistics, db_.options.optimizer).optimize(plan);
    if (auto denied = authorize(plan, &physical)) {
        return *denied;
    }
    return sql::explain(physical, show_costs);
}

SqlResult<QueryResult> Session::execute(std::string_view sql, const std::vector<Value>& parameters) {
    SqlResult<QueryResult> result = execute_statement(sql, parameters);
    if (db_.options.statement_observer) {
        const bool ok = result.ok();
        const StatementEvent event{
            .sql = sql,
            .parameters = parameters,
            .actor = actor_,
            .ok = ok,
            .tag = ok ? std::string_view(result.value().tag) : std::string_view(),
            .rows_affected = ok ? result.value().rows_affected : 0,
            .rows_returned = ok ? result.value().rows.size() : 0,
            .error = ok ? std::nullopt : std::optional<SqlErrc>(result.error().code),
            .error_message = ok ? std::string_view() : std::string_view(result.error().message),
            .in_transaction = in_transaction(),
        };
        try {
            db_.options.statement_observer(event);
        } catch (...) {
            // An observer failure must not turn a committed statement into an error.
        }
    }
    return result;
}

SqlResult<QueryResult> Session::execute_statement(std::string_view sql, const std::vector<Value>& parameters) {
    if (!access_ && db_.options.require_access_control) {
        return error(SqlErrc::permission_denied, "this database requires an access-controlled session");
    }
    SqlResult<Statement> parsed = parse_statement(sql);
    if (!parsed) {
        return parsed.error();
    }
    // --- transaction control ---
    if (const auto* control = std::get_if<TransactionStmt>(&parsed.value())) {
        QueryResult result;
        switch (control->kind) {
            case TransactionStmt::Kind::begin:
                if (txn_) {
                    return error(SqlErrc::transaction_state, "there is already a transaction in progress");
                }
                txn_ = std::make_unique<Transaction>();
                txn_->txn = db_.store->begin(control->serializable ? storage::IsolationLevel::serializable
                                                                    : storage::IsolationLevel::snapshot);
                result.tag = "BEGIN";
                return result;
            case TransactionStmt::Kind::commit: {
                if (!txn_) {
                    return error(SqlErrc::transaction_state, "there is no transaction in progress");
                }
                std::unique_ptr<Transaction> finishing = std::move(txn_);
                if (finishing->failed) {
                    finishing->txn->abort();
                    result.tag = "ROLLBACK";
                    return result;
                }
                if (auto failure = commit_checked(db_, *finishing->txn, finishing->written)) {
                    return *failure;
                }
                result.tag = "COMMIT";
                return result;
            }
            case TransactionStmt::Kind::rollback:
                if (!txn_) {
                    return error(SqlErrc::transaction_state, "there is no transaction in progress");
                }
                txn_->txn->abort();
                txn_.reset();
                result.tag = "ROLLBACK";
                return result;
        }
    }

    SqlResult<BoundStatement> bound = Binder(db_.catalog).bind(parsed.value());
    if (!bound) {
        if (txn_) {
            txn_->failed = true;
            txn_->txn->abort();
        }
        return bound.error();
    }
    const LogicalPlan& plan = bound.value().plan;

    // --- DDL: its own transaction, serialized against commits ---
    if (plan.is<LogicalCreateTable>() || plan.is<LogicalCreateIndex>()) {
        if (txn_) {
            return error(SqlErrc::transaction_state, "CREATE TABLE / CREATE INDEX cannot run inside a transaction block");
        }
        if (auto denied = authorize(plan, nullptr)) {
            return *denied;
        }
        const std::unique_lock lock(db_.ddl_mutex);
        QueryResult result;
        const std::uint64_t before = db_.catalog.version();
        if (const auto* create = std::get_if<LogicalCreateTable>(&plan.node)) {
            result.tag = "CREATE TABLE";
            SqlResult<TableId> id = db_.catalog.create_table(create->schema, create->if_not_exists);
            if (!id) {
                return id.error();
            }
            if (db_.catalog.version() == before) {
                return result;  // IF NOT EXISTS and it existed.
            }
            auto txn = db_.store->begin();
            if (auto failure = persist_catalog(db_.catalog, *txn)) {
                (void)db_.catalog.drop_table(create->schema.name);
                return *failure;
            }
            return result;
        }
        const auto& create = std::get<LogicalCreateIndex>(plan.node);
        result.tag = "CREATE INDEX";
        SqlResult<TableId> id = db_.catalog.create_index(create.table->name, create.index, create.if_not_exists);
        if (!id) {
            return id.error();
        }
        if (db_.catalog.version() == before) {
            return result;
        }
        const std::shared_ptr<const TableSchema> table = db_.catalog.find_table(create.table->name);
        auto txn = db_.store->begin();
        std::optional<SqlError> failure;
        try {
            detail::ExecutionContext ctx;
            ctx.txn = txn.get();
            ctx.catalog = &db_.catalog;
            ctx.row_ids = &db_;
            ctx.batch_size = db_.options.batch_size;
            for (const IndexRef& index : table_indexes(*table)) {
                if (index.name == create.index.name) {
                    detail::TableAccess(ctx).build_index(*table, index);
                }
            }
            failure = persist_catalog(db_.catalog, *txn);
        } catch (detail::ExecutionFailure& execution) {
            txn->abort();
            failure = std::move(execution.error);
        }
        if (failure) {
            (void)db_.catalog.drop_index(create.index.name);
            return *failure;
        }
        return result;
    }

    // --- queries and DML ---
    if (txn_ && txn_->failed) {
        return error(SqlErrc::transaction_state,
                     "current transaction is aborted, commands ignored until end of transaction block");
    }
    const std::vector<LogicalType>& types = bound.value().parameter_types;
    if (parameters.size() != types.size()) {
        return error(SqlErrc::invalid_arguments, "statement has " + std::to_string(types.size()) +
                                                     " parameters but " + std::to_string(parameters.size()) +
                                                     " values were supplied");
    }
    detail::ExecutionContext ctx;
    for (std::size_t i = 0; i < parameters.size(); ++i) {
        SqlResult<Value> converted = cast_value(parameters[i], type_of(parameters[i]), types[i], CastMode::assignment);
        if (!converted) {
            return error(converted.error().code, "parameter $" + std::to_string(i + 1) + ": " + converted.error().message);
        }
        ctx.parameters.push_back(std::move(converted).value());
    }

    std::unique_ptr<Transaction> autocommit;
    Transaction* active = txn_.get();
    if (active == nullptr) {
        autocommit = std::make_unique<Transaction>();
        autocommit->txn = db_.store->begin();
        active = autocommit.get();
    }
    ctx.txn = active->txn.get();
    ctx.catalog = &db_.catalog;
    ctx.row_ids = &db_;
    ctx.access = access_.get();
    ctx.now = current_time();
    ctx.batch_size = db_.options.batch_size;

    QueryResult result;
    try {
        const PhysicalPlan physical = Optimizer(&db_.statistics, db_.options.optimizer).optimize(plan);
        if (auto denied = authorize(plan, &physical)) {
            active->txn->abort();
            active->failed = true;
            return *denied;
        }
        std::vector<std::vector<Value>> rows = detail::run_plan(physical, ctx);
        if (plan.is<LogicalInsert>() || plan.is<LogicalUpdate>() || plan.is<LogicalDelete>()) {
            result.tag = plan.is<LogicalInsert>() ? "INSERT" : plan.is<LogicalUpdate>() ? "UPDATE" : "DELETE";
            result.rows_affected = rows.empty() ? 0 : static_cast<std::uint64_t>(std::get<std::int64_t>(rows[0][0]));
        } else {
            result.tag = "SELECT";
            result.columns = plan.columns;
            result.rows = std::move(rows);
        }
    } catch (detail::ExecutionFailure& failure) {
        active->txn->abort();
        active->failed = true;
        return std::move(failure.error);
    } catch (const std::exception& internal) {
        active->txn->abort();
        active->failed = true;
        return error(SqlErrc::storage_failure, std::string("internal error: ") + internal.what());
    }
    for (const auto& [id, schema] : ctx.written) {
        active->written.emplace(id, schema);
    }
    if (autocommit) {
        if (auto failure = commit_checked(db_, *autocommit->txn, autocommit->written)) {
            return *failure;
        }
    }
    return result;
}

}  // namespace blackbox::storage::sql
