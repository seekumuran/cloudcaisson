#include "blackbox/policy/sql_guard.hpp"

#include <algorithm>

namespace blackbox::policy {

namespace sql = storage::sql;

void TableResourceCatalog::add(TableResource resource) {
    std::string name = resource.table;
    tables_.insert_or_assign(std::move(name), std::move(resource));
}

const TableResource* TableResourceCatalog::find(std::string_view table) const noexcept {
    const auto it = tables_.find(table);
    return it == tables_.end() ? nullptr : &it->second;
}

std::string db_action(sql::AccessAction action) { return "db." + std::string(sql::to_string(action)); }

namespace {

AttrValue to_attr(const sql::Value& value) {
    struct Visitor {
        AttrValue operator()(sql::NullValue) const { return {}; }
        AttrValue operator()(bool v) const { return AttrValue{v}; }
        AttrValue operator()(std::int64_t v) const { return AttrValue{v}; }
        AttrValue operator()(const sql::Decimal& v) const { return AttrValue{Amount{v.unscaled, v.scale}}; }
        AttrValue operator()(const std::string& v) const { return AttrValue{v}; }
        AttrValue operator()(double) const { return AttrValue{sql::format_value(value)}; }
        AttrValue operator()(const std::vector<std::uint8_t>&) const { return AttrValue{sql::format_value(value)}; }
        AttrValue operator()(const sql::Date& v) const { return AttrValue{sql::format_date(v)}; }
        AttrValue operator()(const sql::Timestamp& v) const { return AttrValue{sql::format_timestamp(v)}; }
        const sql::Value& value;
    };
    return std::visit(Visitor{value}, value);
}

const sql::Value* column_value(const sql::TableSchema& table, const std::vector<sql::Value>& row, std::string_view name) {
    const std::optional<std::uint32_t> index = table.find_column(name);
    return index && *index < row.size() ? &row[*index] : nullptr;
}

/// Money must be exact: a DECIMAL or integer column (or NULL: no money).
bool exact_amount(const sql::Value* value) noexcept {
    return value == nullptr || sql::is_null(*value) || std::holds_alternative<sql::Decimal>(*value) ||
           std::holds_alternative<std::int64_t>(*value);
}

Sensitivity max_level(Sensitivity a, Sensitivity b) noexcept {
    return static_cast<std::uint8_t>(a) >= static_cast<std::uint8_t>(b) ? a : b;
}

}  // namespace

PolicyAccessController::PolicyAccessController(PolicyEngine& engine, Principal subject,
                                               std::shared_ptr<const TableResourceCatalog> catalog, Clock clock)
    : engine_(engine), subject_(std::move(subject)), catalog_(std::move(catalog)), clock_(std::move(clock)) {
    if (!catalog_) {
        catalog_ = std::make_shared<const TableResourceCatalog>();
    }
}

const PolicySet& PolicyAccessController::policy() {
    if (!statement_policy_) {
        statement_policy_ = engine_.snapshot();
        statement_now_ = clock_();
    }
    return *statement_policy_;
}

Request PolicyAccessController::request(std::string action, const Resource& resource) const {
    Request r;
    r.subject = &subject_;
    r.action = std::move(action);
    r.resource = &resource;
    r.env.now_ms = statement_now_;
    r.env.channel = "sql";
    r.approver = approver_ ? &*approver_ : nullptr;
    return r;
}

std::optional<std::string> PolicyAccessController::denial(const Decision& decision, std::string_view what) {
    last_denial_ = decision;
    return std::string(what) + ": " + std::string(to_string(decision.code)) + ": " + decision.reason;
}

Resource PolicyAccessController::row_resource(const sql::TableSchema& table, const std::vector<sql::Value>& row) const {
    Resource resource;
    resource.type = "table";
    resource.id = table.name;
    const TableResource* spec = catalog_->find(table.name);
    if (spec == nullptr) {
        resource.sensitivity = catalog_->default_sensitivity();
        return resource;
    }
    resource.sensitivity = spec->sensitivity;
    if (spec->tenant_column) {
        resource.tenant_scoped = true;
        // A row whose tenant is NULL or not text belongs to no tenant: only cross-tenant roles see it.
        if (const sql::Value* tenant = column_value(table, row, *spec->tenant_column)) {
            if (const auto* text = std::get_if<std::string>(tenant)) {
                resource.tenant = *text;
            }
        }
    }
    if (spec->amount_column) {
        if (const sql::Value* amount = column_value(table, row, *spec->amount_column)) {
            if (const auto* d = std::get_if<sql::Decimal>(amount)) {
                resource.amount = Amount{d->unscaled, d->scale};
            } else if (const auto* i = std::get_if<std::int64_t>(amount)) {
                resource.amount = Amount{*i, 0};
            }
        }
    }
    if (spec->currency_column) {
        if (const sql::Value* currency = column_value(table, row, *spec->currency_column)) {
            if (const auto* text = std::get_if<std::string>(currency)) {
                resource.currency = *text;
            }
        }
    } else {
        resource.currency = spec->fixed_currency;
    }
    for (const auto& [column, attribute] : spec->attribute_columns) {
        if (const sql::Value* value = column_value(table, row, column)) {
            resource.attributes.set(attribute, to_attr(*value));
        }
    }
    return resource;
}

std::optional<std::string> PolicyAccessController::check_statement(const sql::StatementAccess& access) {
    // A new statement: a fresh, consistent policy snapshot and clock reading for all its checks.
    statement_policy_.reset();
    const PolicySet& set = policy();
    ++stats_.statements_checked;
    for (const sql::TableUse& use : access.tables) {
        Resource resource;
        resource.type = "table";
        resource.id = use.table;
        // DML reaches rows, each checked again with its real attributes; DDL has no row phase.
        resource.partial =
            use.action != sql::AccessAction::create_table && use.action != sql::AccessAction::create_index;
        const TableResource* spec = catalog_->find(use.table);
        resource.sensitivity = spec != nullptr ? spec->sensitivity : catalog_->default_sensitivity();
        if (spec != nullptr) {
            const auto raise = [&](const std::vector<std::string>& columns) {
                for (const std::string& column : columns) {
                    const auto it = spec->column_sensitivity.find(column);
                    if (it != spec->column_sensitivity.end()) {
                        resource.sensitivity = max_level(resource.sensitivity, it->second);
                    }
                }
            };
            raise(use.columns_read);
            raise(use.columns_written);
        }
        const Decision decision = engine_.authorize(set, request(db_action(use.action), resource));
        if (!decision.permitted()) {
            ++stats_.statements_denied;
            return denial(decision, db_action(use.action) + " on " + use.table);
        }
    }
    return std::nullopt;
}

bool PolicyAccessController::row_visible(const sql::TableSchema& table, const std::vector<sql::Value>& row) {
    const PolicySet& set = policy();
    ++stats_.rows_checked;
    const Resource resource = row_resource(table, row);
    if (engine_.evaluate(set, request("db.select", resource)).permitted()) {
        return true;
    }
    ++stats_.rows_hidden;
    return false;
}

std::optional<std::string> PolicyAccessController::check_row_write(sql::AccessAction action,
                                                                   const sql::TableSchema& table,
                                                                   const std::vector<sql::Value>* old_row,
                                                                   const std::vector<sql::Value>* new_row) {
    const PolicySet& set = policy();
    const std::string verb = db_action(action);
    if (const TableResource* spec = catalog_->find(table.name); spec != nullptr && spec->amount_column) {
        for (const std::vector<sql::Value>* row : {old_row, new_row}) {
            if (row != nullptr && !exact_amount(column_value(table, *row, *spec->amount_column))) {
                ++stats_.writes_denied;
                Decision d;
                d.code = DecisionCode::invalid_request;
                d.reason = "amount column '" + *spec->amount_column + "' must hold an exact DECIMAL or integer";
                d.policy_version = set.version();
                return denial(d, verb + " on " + table.name);
            }
        }
    }
    for (const std::vector<sql::Value>* row : {old_row, new_row}) {
        if (row == nullptr) {
            continue;
        }
        ++stats_.writes_checked;
        const Resource resource = row_resource(table, *row);
        const Decision decision = engine_.authorize(set, request(verb, resource));
        if (!decision.permitted()) {
            ++stats_.writes_denied;
            const bool old_image = row == old_row && new_row != nullptr;
            return denial(decision, verb + " on " + table.name + (old_image ? " (existing row)" : ""));
        }
    }
    return std::nullopt;
}

std::variant<GuardedSession, std::error_code> open_guarded_session(sql::Database& database, PolicyEngine& engine,
                                                                    const CredentialAuthority& authority,
                                                                    std::string_view token,
                                                                    std::shared_ptr<const TableResourceCatalog> catalog,
                                                                    Clock clock, std::string_view approval_token) {
    const std::int64_t now = clock();
    CredentialResult<Principal> subject = authority.verify(token, now);
    if (auto* error = std::get_if<std::error_code>(&subject)) {
        return *error;
    }
    std::optional<Principal> approver;
    if (!approval_token.empty()) {
        CredentialResult<Principal> verified = authority.verify(approval_token, now);
        if (auto* error = std::get_if<std::error_code>(&verified)) {
            return *error;
        }
        approver = std::move(std::get<Principal>(verified));
    }
    auto controller = std::make_shared<PolicyAccessController>(engine, std::move(std::get<Principal>(subject)),
                                                               std::move(catalog), std::move(clock));
    controller->set_approver(std::move(approver));
    GuardedSession out;
    out.session = database.connect(controller);
    out.session->set_actor(controller->subject().subject);
    out.controller = std::move(controller);
    return out;
}

}  // namespace blackbox::policy
