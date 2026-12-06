#pragma once

// Access-control hook of the SQL engine: the policy enforcement point for every database call.
//
// A Session given an AccessController (Database::connect(controller)) consults it at three
// points, none of which a statement can route around:
//
//   1. Statement. After a statement is bound and optimized, and before it touches storage,
//      check_statement() receives what the statement does to each table: the action, the
//      columns it reads (output columns, plus every column a predicate, index key, join key or
//      assignment looks at, including inside subqueries) and the columns it writes. DDL is
//      summarized the same way. A denial fails the statement with SqlErrc::permission_denied;
//      inside BEGIN ... COMMIT the transaction is marked failed, as for any other error.
//      EXPLAIN is checked too, so plans cannot be used to probe tables one may not read.
//
//   2. Row read. Every row any scan reads (table and index scans, for queries, subqueries and
//      the row-finding scans of UPDATE / DELETE) is offered to row_visible() before the
//      statement's own predicates run. A row it rejects does not exist for that statement:
//      it is not returned, counted, joined, updated or deleted, and a WHERE clause cannot
//      observe it (not even through an error raised while evaluating a predicate on it).
//
//   3. Row write. Every row INSERT, UPDATE or DELETE writes is offered to check_row_write()
//      (UPDATE with both images) before it is stored. A denial fails the whole statement,
//      which is rolled back atomically: no partial multi-row write survives.
//
// Integrity checks the engine performs on behalf of the statement (PRIMARY KEY / UNIQUE
// probes, FOREIGN KEY lookups) are not row reads and do not consult row_visible().
//
// DatabaseOptions::require_access_control makes the database fail closed: sessions opened
// without a controller refuse every statement.
//
// A controller is used by one session at a time (sessions are single-threaded), so its
// methods need no internal locking for per-session state.

#include "blackbox/storage/sql/catalog.hpp"
#include "blackbox/storage/sql/types.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace blackbox::storage::sql {

enum class AccessAction : std::uint8_t { select, insert, update, delete_, create_table, create_index };

[[nodiscard]] std::string_view to_string(AccessAction action) noexcept;

/// What one statement does to one table. A table read by several scans appears once per
/// action, with the union of the columns.
struct TableUse {
    std::string table;
    AccessAction action{AccessAction::select};
    std::vector<std::string> columns_read;     ///< Sorted, unique.
    std::vector<std::string> columns_written;  ///< Sorted, unique.

    bool operator==(const TableUse&) const = default;
};

struct StatementAccess {
    /// The tables in a deterministic order: by table name, then action.
    std::vector<TableUse> tables;

    [[nodiscard]] const TableUse* find(std::string_view table, AccessAction action) const noexcept;
};

class AccessController {
public:
    AccessController() = default;
    virtual ~AccessController() = default;
    AccessController(const AccessController&) = delete;
    AccessController& operator=(const AccessController&) = delete;

    /// nullopt allows the statement; otherwise the reason it is denied.
    [[nodiscard]] virtual std::optional<std::string> check_statement(const StatementAccess& access) = 0;

    /// Whether the statement may see this row (full table row, in table column order).
    [[nodiscard]] virtual bool row_visible(const TableSchema& table, const std::vector<Value>& row) = 0;

    /// nullopt allows writing the row; otherwise the reason it is denied. `old_row` is set for
    /// UPDATE and DELETE, `new_row` for INSERT and UPDATE.
    [[nodiscard]] virtual std::optional<std::string> check_row_write(AccessAction action, const TableSchema& table,
                                                                     const std::vector<Value>* old_row,
                                                                     const std::vector<Value>* new_row) = 0;
};

}  // namespace blackbox::storage::sql
