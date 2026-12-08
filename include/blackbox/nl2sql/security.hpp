#pragma once

// bb-nl2sql: Row-Level Security and Dynamic Data Masking, injected into the SQL AST.
//
// secure_select() rewrites a SELECT so that it can only ever see what the viewer may see:
// every reference to a catalog table, wherever it occurs (the FROM list, either side of any
// join kind, derived tables, IN / EXISTS / scalar subqueries, at any depth) is replaced by a
// derived table under the same name:
//
//     payments AS p    =>    (SELECT p.id, ..., <mask(p.iban)> AS iban
//                             FROM payments AS p
//                             WHERE p.tenant = ? AND ...) AS p
//
//   * Row-level security: the WHERE of each derived table carries the table's row filters,
//     with the viewer's tenant / subject as bound parameters (never spliced into SQL text).
//     Because the filter sits inside the table reference, it holds for every join kind and
//     cannot be undone by the outer query: outer joins see filtered rows as missing, and no
//     outer predicate, ORDER BY, GROUP BY or subquery ever observes an unfiltered row.
//   * Dynamic data masking: the derived table exposes each masked column as its masking
//     expression under the column's own name, so every use of the column in the outer query
//     (output, predicates, grouping, ordering, joins) sees only the masked value. Masks are
//     dynamic: a viewer holding one of a rule's unmasked_roles sees the raw column.
//   * Denied columns are not exposed by the derived table at all, and any reference to one
//     is refused up front (column_denied), so `SELECT *` silently omits them.
//   * Fail closed: a referenced table with no row filter that is not listed as unrestricted
//     is refused (table_not_permitted).
//
// Only SELECT is accepted; every other statement kind is a mutation (or transaction control)
// and is refused with mutation_blocked.

#include "blackbox/nl2sql/intent.hpp"
#include "blackbox/storage/sql/ast.hpp"
#include "blackbox/storage/sql/catalog.hpp"
#include "blackbox/storage/sql/types.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace blackbox::nl2sql {

/// Who is asking. Usually filled from a verified bb-policy Principal.
struct SecurityContext {
    std::string subject;
    std::string tenant;
    std::vector<std::string> roles;
};

enum class RowFilterSource : std::uint8_t {
    tenant,   ///< column = viewer's tenant
    subject,  ///< column = viewer's subject
    constant, ///< column = RowFilter::value (a fixed partition, e.g. series = 'EQ')
};

struct RowFilter {
    std::string table;
    std::string column;
    RowFilterSource source{RowFilterSource::tenant};
    std::vector<std::string> bypass_roles;  ///< Viewers holding any of these are not filtered.
    std::string value;                      ///< constant: the only value viewers may see.
};

enum class MaskMethod : std::uint8_t {
    redact,     ///< Text: '****'. Other types: NULL.
    keep_last,  ///< Text: '****' followed by the last `keep` characters.
    email,      ///< Text: first character followed by '***'.
    nullify,    ///< NULL of the column's type.
    deny,       ///< Not exposed; any reference is refused.
};

[[nodiscard]] std::string_view to_string(MaskMethod method) noexcept;

struct MaskRule {
    std::string table;
    std::string column;
    MaskMethod method{MaskMethod::redact};
    std::uint32_t keep{4};                   ///< keep_last: 1..32.
    std::vector<std::string> unmasked_roles; ///< Viewers holding any of these see the raw value.
};

struct DataSecurityPolicy {
    std::vector<RowFilter> row_filters;
    std::vector<MaskRule> masks;
    /// Tables readable without a row filter (reference data). Every other table must have one.
    std::vector<std::string> unrestricted_tables;
};

/// Checks the policy against the live catalog: tables and columns exist, masks fit the
/// column types, row-filter columns hold text, keep_last lengths are sane, no duplicate rules.
[[nodiscard]] std::optional<Diagnostic> validate(const DataSecurityPolicy& policy, const storage::sql::Catalog& catalog);

/// Bound values for the `?` placeholders a secured statement contains, by placeholder id.
struct ParameterTable {
    std::vector<storage::sql::Value> values;

    /// A new placeholder for `value`: its Parameter index is values.size() after the push.
    [[nodiscard]] storage::sql::Expr add(storage::sql::Value value);
};

/// Rewrites `select` in place (see the header comment). Placeholders it adds draw on
/// `parameters`; placeholders already in `select` must already be in `parameters`.
[[nodiscard]] std::optional<Diagnostic> secure_select(storage::sql::SelectStmt& select, const SecurityContext& viewer,
                                                      const DataSecurityPolicy& policy,
                                                      const storage::sql::Catalog& catalog, ParameterTable& parameters);

/// Renumbers placeholders 1, 2, 3, ... in the order they appear in to_sql(select), and
/// returns the values in that order. A placeholder id with no value is an error (nullopt).
[[nodiscard]] std::optional<std::vector<storage::sql::Value>> number_parameters(storage::sql::SelectStmt& select,
                                                                                 const ParameterTable& parameters);

}  // namespace blackbox::nl2sql
