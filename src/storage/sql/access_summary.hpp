#pragma once

// Internal: what a statement does to each table, for AccessController::check_statement.

#include "blackbox/storage/sql/access_control.hpp"
#include "blackbox/storage/sql/logical_plan.hpp"
#include "blackbox/storage/sql/physical_plan.hpp"

namespace blackbox::storage::sql::detail {

/// Queries and DML, from the optimized plan (whose scans list exactly the columns they output).
[[nodiscard]] StatementAccess summarize_access(const PhysicalPlan& plan);

/// CREATE TABLE / CREATE INDEX, from the bound plan.
[[nodiscard]] StatementAccess summarize_ddl(const LogicalPlan& plan);

}  // namespace blackbox::storage::sql::detail
