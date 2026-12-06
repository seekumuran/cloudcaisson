#pragma once

// Internal: the vectorized Volcano execution engine.
//
// Operators form a pull-based tree (open / next / close). Each next() hands back a DataChunk:
// a column-major batch of up to ExecutionContext::batch_size rows. Expressions are evaluated a
// column at a time over a chunk, restricted to a selection vector of row indexes, so
// conditional constructs (CASE) evaluate each branch only on the rows that reach it.
//
// All errors raise ExecutionFailure, which the session turns into an SqlResult and a rollback.

#include "blackbox/storage/mvcc.hpp"
#include "blackbox/storage/sql/access_control.hpp"
#include "blackbox/storage/sql/catalog.hpp"
#include "blackbox/storage/sql/physical_plan.hpp"
#include "blackbox/storage/sql/types.hpp"

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace blackbox::storage::sql::detail {

struct ExecutionFailure {
    SqlError error;
};

[[noreturn]] void raise(SqlErrc code, std::string message);

using Column = std::vector<Value>;
using Selection = std::vector<std::uint32_t>;

struct DataChunk {
    std::vector<Column> columns;
    std::size_t size{0};
    std::vector<std::string> row_keys;  ///< Row suffixes, only from for_update scans.

    void reset(std::size_t width) {
        columns.assign(width, Column{});
        size = 0;
        row_keys.clear();
    }
    [[nodiscard]] std::vector<Value> row(std::size_t i) const;
    void append(std::vector<Value> row);
    /// Keeps only the rows in `selection` (ascending), and their row keys.
    void keep(const Selection& selection);
};

[[nodiscard]] Selection all_rows(std::size_t size);

/// Allocates row ids for tables without a PRIMARY KEY.
class RowIdSource {
public:
    RowIdSource() = default;
    virtual ~RowIdSource() = default;
    RowIdSource(const RowIdSource&) = delete;
    RowIdSource& operator=(const RowIdSource&) = delete;
    [[nodiscard]] virtual std::uint64_t next_row_id(const TableSchema& table) = 0;
};

struct SubqueryResult {
    std::vector<Value> first_column;
    std::size_t rows{0};
};

struct ExecutionContext {
    storage::MvccTransaction* txn{nullptr};
    const Catalog* catalog{nullptr};
    RowIdSource* row_ids{nullptr};
    /// The session's access controller: consulted for every row read and written. May be null.
    AccessController* access{nullptr};
    std::vector<Value> parameters;
    Timestamp now;
    std::size_t batch_size{1024};

    /// Rows of the enclosing queries while a correlated subquery runs (innermost last).
    std::vector<const std::vector<Value>*> outer_rows;
    /// Results of uncorrelated subqueries, computed once per statement.
    std::unordered_map<const BoundSubquery*, SubqueryResult> subquery_cache;
    /// Whether each subquery reads enclosing rows (memoized).
    std::unordered_map<const BoundSubquery*, bool> correlated;
    /// Schema snapshots of the tables this statement wrote (checked again at commit).
    std::map<TableId, std::shared_ptr<const TableSchema>> written;
};

class Operator {
public:
    Operator() = default;
    virtual ~Operator() = default;
    Operator(const Operator&) = delete;
    Operator& operator=(const Operator&) = delete;

    virtual void open() = 0;
    /// Replaces `out` with the next non-empty batch; false (and `out` empty) when exhausted.
    virtual bool next(DataChunk& out) = 0;
    virtual void close() {}
};

[[nodiscard]] std::unique_ptr<Operator> build_operator(const PhysicalPlan& plan, ExecutionContext& ctx);

// --- expressions ------------------------------------------------------------------------------

/// Evaluates `e` for the rows in `selection`; out has chunk.size entries (others left NULL).
void evaluate(const BoundExpr& e, const DataChunk& chunk, const Selection& selection, Column& out,
              ExecutionContext& ctx);
[[nodiscard]] Column evaluate_all(const BoundExpr& e, const DataChunk& chunk, ExecutionContext& ctx);
/// Evaluates an expression that reads no input columns (constants, parameters, outer rows).
[[nodiscard]] Value evaluate_scalar(const BoundExpr& e, ExecutionContext& ctx);
[[nodiscard]] inline bool is_true(const Value& v) noexcept {
    const auto* b = std::get_if<bool>(&v);
    return b != nullptr && *b;
}
/// Runs a physical plan to completion and returns all its rows.
[[nodiscard]] std::vector<std::vector<Value>> run_plan(const PhysicalPlan& plan, ExecutionContext& ctx);

// --- table storage ----------------------------------------------------------------------------

/// Reads and writes rows and index entries in the MVCC store, enforcing PRIMARY KEY, UNIQUE,
/// NOT NULL and FOREIGN KEY (RESTRICT) constraints. CHECK constraints are evaluated by the DML
/// operators, which know the bound expressions.
class TableAccess {
public:
    explicit TableAccess(ExecutionContext& ctx) : ctx_(ctx) {}

    struct Entry {
        std::string key;
        std::string value;
    };

    /// Up to `limit` entries with start <= key < end, in key order.
    [[nodiscard]] std::vector<Entry> range(const std::string& start, const std::string& end, std::size_t limit);
    [[nodiscard]] std::optional<std::vector<Value>> get(const TableSchema& table, std::string_view suffix);

    void insert(const std::shared_ptr<const TableSchema>& table, const std::vector<Value>& row);
    void update(const std::shared_ptr<const TableSchema>& table, const std::string& suffix,
                const std::vector<Value>& old_row, const std::vector<Value>& new_row);
    void erase(const std::shared_ptr<const TableSchema>& table, const std::string& suffix,
               const std::vector<Value>& row);

    /// Writes the entries of one index for every row of `table` (CREATE INDEX backfill).
    void build_index(const TableSchema& table, const IndexRef& index);

    /// The store key of an index entry and whether it is in unique (suffix-free) form.
    [[nodiscard]] static std::string entry_key(const TableSchema& table, const IndexRef& index,
                                               const std::vector<Value>& row, std::string_view suffix,
                                               bool& unique_form);
    [[nodiscard]] static std::string key_of(const std::vector<Value>& row, const std::vector<std::uint32_t>& columns);

private:
    [[nodiscard]] bool exists(const std::string& key);
    void put(const std::string& key, const std::string& value);
    void remove(const std::string& key);
    [[nodiscard]] std::string suffix_for(const TableSchema& table, const std::vector<Value>& row);
    void put_entry(const TableSchema& table, const IndexRef& index, const std::vector<Value>& row,
                   std::string_view suffix);
    static void check_not_null(const TableSchema& table, const std::vector<Value>& row);
    void check_foreign_keys(const TableSchema& table, const std::vector<Value>& row, const std::vector<Value>* old_row);
    void check_not_referenced(const TableSchema& table, const std::string& suffix, const std::vector<Value>& old_row,
                              const std::vector<Value>* new_row);
    [[nodiscard]] bool key_exists(const TableSchema& table, const std::vector<std::uint32_t>& columns,
                                  const std::vector<Value>& values, const std::string* except_suffix);

    ExecutionContext& ctx_;
};

}  // namespace blackbox::storage::sql::detail
