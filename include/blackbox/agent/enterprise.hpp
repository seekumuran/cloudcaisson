#pragma once

// bb-agent enterprise tools: governed NL-to-SQL, cost estimation and purchase orders.
//
//   sql.query                         {"question"}                       read, internal
//       bb-nl2sql compiles the question for the *user* (row-level security and masking are
//       injected into the SQL AST), and the query runs in the user's policy-guarded session, so
//       the agent sees exactly what the user may see and nothing it can phrase its way around.
//   costing.estimate                  {"lines": [{"sku", "quantity"}], "currency"}   read, confidential
//       Unit costs come from cost_rates (the cheapest rate per SKU), totals in exact decimals;
//       no currency conversion is ever guessed.
//   procurement.create_purchase_order {"supplier_id", "sku", "quantity", "currency", "justification"}
//                                                                         write, confidential, financial
//       The model chooses *what* to buy; the price is read from the system of record (the model
//       cannot supply one). The assessed amount drives bb-policy's approval limits and dual
//       control and the bb-hitl gate. At execution the price is read again and must be unchanged
//       (no approve-at-one-price, buy-at-another), and the purchase order id is derived from the
//       call id so a replay can never create a second order.
//
// enterprise_schema() creates the tables the tools use; enterprise_table_resources() and
// enterprise_data_security() are the matching bb-policy and bb-nl2sql classifications.

#include "blackbox/agent/tools.hpp"
#include "blackbox/nl2sql/compiler.hpp"
#include "blackbox/policy/sql_guard.hpp"
#include "blackbox/storage/sql/catalog.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace blackbox::agent {

struct EnterpriseToolsConfig {
    const nl2sql::Compiler* compiler{nullptr};       ///< Required for sql.query.
    const storage::sql::Catalog* catalog{nullptr};   ///< Required for sql.query.
    std::size_t max_rows{50};                        ///< Rows shown to the model per query.
};

/// Registers the three tools; throws std::invalid_argument for a config missing what they need.
void register_enterprise_tools(ToolRegistry& registry, const EnterpriseToolsConfig& config);

/// CREATE TABLE statements for suppliers, cost_rates and purchase_orders.
[[nodiscard]] std::vector<std::string> enterprise_schema();
/// bb-policy classification of those tables (tenant-scoped; purchase orders carry the amount).
[[nodiscard]] std::vector<policy::TableResource> enterprise_table_resources();
/// bb-nl2sql row filters (tenant isolation) and annotations (synonyms) for those tables.
[[nodiscard]] nl2sql::DataSecurityPolicy enterprise_data_security();
[[nodiscard]] nl2sql::Annotations enterprise_annotations();

}  // namespace blackbox::agent
