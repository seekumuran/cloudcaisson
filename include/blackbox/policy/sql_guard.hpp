#pragma once

// Policy enforcement for every database call: an AccessController (see
// blackbox/storage/sql/access_control.hpp) that puts each statement, each row read and each
// row written through the central PolicyEngine on behalf of one verified principal.
//
//   statement   "db.<action>" on "table/<name>", at the sensitivity of the most sensitive
//               table or column the statement reads or writes (column classifications from
//               the TableResource). Not tenant-scoped, no amount: row checks cover those.
//   row read    "db.select" on the row (tenant from the tenant column, amount / currency and
//               custom attributes from their columns). A denied row is invisible: this is
//               row-level security, so a tenant never even counts another tenant's rows.
//   row write   "db.insert" (new row), "db.update" (both the old and the new row: a row may
//               not be moved to another tenant, nor an approved payment edited) and
//               "db.delete" (old row). A denied row fails and rolls back the statement.
//
// One policy snapshot is taken per statement, so a policy installed mid-statement never
// splits it into rows judged by different rules. Statement and row-write decisions are
// audited; row-read decisions are only counted (stats()), since queries read millions.
//
// Tables without a TableResource are classified at the catalog's default sensitivity
// (restricted unless changed): unclassified data fails closed.

#include "blackbox/policy/credentials.hpp"
#include "blackbox/policy/policy.hpp"
#include "blackbox/storage/sql/access_control.hpp"
#include "blackbox/storage/sql/database.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>

namespace blackbox::policy {

/// How a table maps onto policy attributes.
struct TableResource {
    std::string table;
    Sensitivity sensitivity{Sensitivity::internal};
    /// Columns more sensitive than the table (e.g. iban: restricted). Lower values are ignored.
    std::map<std::string, Sensitivity, std::less<>> column_sensitivity;
    std::optional<std::string> tenant_column;    ///< Makes the table tenant-scoped (row-level isolation).
    std::optional<std::string> amount_column;    ///< DECIMAL / integer column with money.
    std::optional<std::string> currency_column;  ///< Text column with the ISO 4217 code ...
    std::string fixed_currency;                  ///< ... or one currency for every row.
    /// column -> resource attribute name, for rule conditions (e.g. "status" -> "status").
    std::map<std::string, std::string, std::less<>> attribute_columns;
};

class TableResourceCatalog {
public:
    explicit TableResourceCatalog(Sensitivity default_sensitivity = Sensitivity::restricted)
        : default_sensitivity_(default_sensitivity) {}

    void add(TableResource resource);
    [[nodiscard]] const TableResource* find(std::string_view table) const noexcept;
    [[nodiscard]] Sensitivity default_sensitivity() const noexcept { return default_sensitivity_; }

private:
    Sensitivity default_sensitivity_;
    std::map<std::string, TableResource, std::less<>> tables_;
};

struct SqlGuardStats {
    std::uint64_t statements_checked{0};
    std::uint64_t statements_denied{0};
    std::uint64_t rows_checked{0};
    std::uint64_t rows_hidden{0};
    std::uint64_t writes_checked{0};
    std::uint64_t writes_denied{0};
};

using Clock = std::function<std::int64_t()>;

class PolicyAccessController final : public storage::sql::AccessController {
public:
    PolicyAccessController(PolicyEngine& engine, Principal subject, std::shared_ptr<const TableResourceCatalog> catalog,
                           Clock clock = system_now_ms);

    /// The verified co-signer for dual-control writes in this session, if any.
    void set_approver(std::optional<Principal> approver) { approver_ = std::move(approver); }

    [[nodiscard]] std::optional<std::string> check_statement(const storage::sql::StatementAccess& access) override;
    [[nodiscard]] bool row_visible(const storage::sql::TableSchema& table,
                                   const std::vector<storage::sql::Value>& row) override;
    [[nodiscard]] std::optional<std::string> check_row_write(storage::sql::AccessAction action,
                                                             const storage::sql::TableSchema& table,
                                                             const std::vector<storage::sql::Value>* old_row,
                                                             const std::vector<storage::sql::Value>* new_row) override;

    [[nodiscard]] const Principal& subject() const noexcept { return subject_; }
    [[nodiscard]] const SqlGuardStats& stats() const noexcept { return stats_; }
    /// The last denial reason (statement or row write), for diagnostics.
    [[nodiscard]] const Decision& last_denial() const noexcept { return last_denial_; }

    /// Builds the policy resource for one row of a table.
    [[nodiscard]] Resource row_resource(const storage::sql::TableSchema& table,
                                        const std::vector<storage::sql::Value>& row) const;

private:
    [[nodiscard]] const PolicySet& policy();
    [[nodiscard]] Request request(std::string action, const Resource& resource) const;
    [[nodiscard]] std::optional<std::string> denial(const Decision& decision, std::string_view what);

    PolicyEngine& engine_;
    Principal subject_;
    std::optional<Principal> approver_;
    std::shared_ptr<const TableResourceCatalog> catalog_;
    Clock clock_;
    std::shared_ptr<const PolicySet> statement_policy_;  ///< Snapshot for the running statement.
    std::int64_t statement_now_{0};
    SqlGuardStats stats_;
    Decision last_denial_;
};

/// "db.select", "db.insert", ... for a statement action.
[[nodiscard]] std::string db_action(storage::sql::AccessAction action);

/// Opens a session for the holder of `token`: the credential is verified first, and every
/// statement the session runs is then checked by a PolicyAccessController. `approval_token`
/// (optional) is the co-signer's credential for dual-control writes.
struct GuardedSession {
    std::unique_ptr<storage::sql::Session> session;
    std::shared_ptr<PolicyAccessController> controller;
};
[[nodiscard]] std::variant<GuardedSession, std::error_code> open_guarded_session(
    storage::sql::Database& database, PolicyEngine& engine, const CredentialAuthority& authority,
    std::string_view token, std::shared_ptr<const TableResourceCatalog> catalog, Clock clock = system_now_ms,
    std::string_view approval_token = {});

}  // namespace blackbox::policy
