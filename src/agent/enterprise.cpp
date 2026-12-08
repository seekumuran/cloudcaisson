// bb-agent enterprise tools: sql.query (bb-nl2sql), costing.estimate, procurement.create_purchase_order.

#include "blackbox/agent/enterprise.hpp"

#include "blackbox/saga/idempotency.hpp"

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace blackbox::agent {

namespace sql = storage::sql;

namespace {

ArgSchema must_schema(std::string_view json) {
    auto parsed = parse_arg_schema(json);
    if (const auto* e = std::get_if<std::string>(&parsed)) {
        throw std::logic_error("built-in tool schema is invalid: " + *e);
    }
    return std::get<ArgSchema>(std::move(parsed));
}

/// Plain text for the model (no SQL quoting of strings).
std::string plain(const sql::Value& v) {
    if (const auto* s = std::get_if<std::string>(&v)) {
        return *s;
    }
    if (sql::is_null(v)) {
        return "NULL";
    }
    return sql::format_value(v);
}

std::string argument_string(const contracts::Node& args, std::string_view key) {
    const contracts::Node* n = args.find(key);
    return n != nullptr && n->is(contracts::NodeKind::string) ? n->as_string() : std::string();
}

std::int64_t argument_integer(const contracts::Node& args, std::string_view key) {
    const contracts::Node* n = args.find(key);
    return n != nullptr && n->is(contracts::NodeKind::integer) ? n->as_integer() : 0;
}

sql::Value decimal_value(const policy::Amount& a) { return sql::Decimal{a.unscaled, a.scale}; }

// ------------------------------------------------------------------------------- sql.query

ToolOutcome run_query(ToolInvocation& inv, const EnterpriseToolsConfig& config) {
    const std::string question = argument_string(inv.arguments, "question");
    const nl2sql::SecurityContext viewer{inv.user.subject, inv.user.tenant, inv.user.roles};
    auto compiled = config.compiler->compile_question(question, viewer, sql::Timestamp{inv.now_ms * 1000});
    if (const auto* d = std::get_if<nl2sql::Diagnostic>(&compiled)) {
        return {false, "could not translate the question: " + d->message};
    }
    const nl2sql::CompiledQuery& query = std::get<nl2sql::CompiledQuery>(compiled);
    auto executed = nl2sql::execute(inv.session, *config.catalog, query);
    if (const auto* d = std::get_if<nl2sql::Diagnostic>(&executed)) {
        return {false, "query refused: " + d->message};
    }
    const sql::QueryResult& result = std::get<sql::QueryResult>(executed);
    std::string out = "sql: " + query.sql + "\n";
    for (std::size_t i = 0; i < result.columns.size(); ++i) {
        out += (i ? " | " : "") + result.columns[i].name;
    }
    out += "\n";
    const std::size_t shown = std::min(result.rows.size(), config.max_rows);
    for (std::size_t r = 0; r < shown; ++r) {
        for (std::size_t i = 0; i < result.rows[r].size(); ++i) {
            out += (i ? " | " : "") + plain(result.rows[r][i]);
        }
        out += "\n";
    }
    out += "(" + std::to_string(result.rows.size()) + " row" + (result.rows.size() == 1 ? "" : "s");
    if (shown < result.rows.size()) {
        out += ", first " + std::to_string(shown) + " shown";
    }
    out += ")";
    return {true, out};
}

// ------------------------------------------------------------------------- costing.estimate

struct Rate {
    policy::Amount unit_cost;
    std::string currency;
    std::string description;
    std::int64_t supplier_id{0};
};

/// The cheapest visible rate for a SKU (optionally from one supplier), read as the user.
std::variant<Rate, std::string> lookup_rate(sql::Session& session, const std::string& sku,
                                            std::optional<std::int64_t> supplier) {
    const std::string text = supplier ? "SELECT unit_cost, currency, description, supplier_id FROM cost_rates "
                                        "WHERE sku = ? AND supplier_id = ? ORDER BY unit_cost, id LIMIT 1"
                                      : "SELECT unit_cost, currency, description, supplier_id FROM cost_rates "
                                        "WHERE sku = ? ORDER BY unit_cost, id LIMIT 1";
    std::vector<sql::Value> params{sql::Value{sku}};
    if (supplier) {
        params.emplace_back(*supplier);
    }
    auto result = session.execute(text, params);
    if (!result.ok()) {
        return "cost lookup refused: " + result.error().message;
    }
    const sql::QueryResult& rows = result.value();
    if (rows.rows.empty()) {
        return supplier ? "supplier " + std::to_string(*supplier) + " has no rate for SKU " + sku
                        : "no cost rate for SKU " + sku;
    }
    const auto& row = rows.rows.front();
    const auto cost = to_amount(row[0]);
    const auto* currency = std::get_if<std::string>(&row[1]);
    if (!cost || currency == nullptr) {
        return "cost rate for SKU " + sku + " is malformed";
    }
    const auto* supplier_id = std::get_if<std::int64_t>(&row[3]);
    return Rate{*cost, *currency, plain(row[2]), supplier_id != nullptr ? *supplier_id : 0};
}

ToolOutcome run_estimate(ToolInvocation& inv) {
    const std::string currency = argument_string(inv.arguments, "currency");
    const contracts::Node* lines = inv.arguments.find("lines");
    policy::Amount total{0, 0};
    std::string out;
    for (const contracts::Node& line : lines->items()) {
        const std::string sku = argument_string(line, "sku");
        const std::int64_t quantity = argument_integer(line, "quantity");
        auto rate = lookup_rate(inv.session, sku, std::nullopt);
        if (const auto* e = std::get_if<std::string>(&rate)) {
            return {false, *e};
        }
        const Rate& r = std::get<Rate>(rate);
        if (r.currency != currency) {
            return {false, "SKU " + sku + " is priced in " + r.currency + ", not " + currency +
                               " (no currency conversion is performed)"};
        }
        const auto line_total = decimal_multiply(r.unit_cost, quantity);
        const auto running = line_total ? decimal_add(total, *line_total) : std::nullopt;
        if (!running) {
            return {false, "amount overflow"};
        }
        total = *running;
        out += sku + " (" + r.description + ") x " + std::to_string(quantity) + " @ " + r.unit_cost.to_string() +
               " = " + line_total->to_string() + " " + currency + "\n";
    }
    out += "total: " + total.to_string() + " " + currency;
    return {true, out};
}

// ---------------------------------------------------------- procurement.create_purchase_order

std::variant<ToolAssessment, std::string> assess_purchase(ToolInvocation& inv) {
    const std::int64_t supplier = argument_integer(inv.arguments, "supplier_id");
    const std::string sku = argument_string(inv.arguments, "sku");
    const std::int64_t quantity = argument_integer(inv.arguments, "quantity");
    const std::string currency = argument_string(inv.arguments, "currency");

    auto status = inv.session.execute("SELECT status, name FROM suppliers WHERE id = ?", {sql::Value{supplier}});
    if (!status.ok()) {
        return "supplier lookup refused: " + status.error().message;
    }
    if (status.value().rows.empty()) {
        return "unknown supplier " + std::to_string(supplier);  // or another tenant's: RLS hides it
    }
    const auto& srow = status.value().rows.front();
    if (plain(srow[0]) != "approved") {
        return "supplier " + std::to_string(supplier) + " is not approved (status " + plain(srow[0]) + ")";
    }
    auto rate = lookup_rate(inv.session, sku, supplier);
    if (const auto* e = std::get_if<std::string>(&rate)) {
        return *e;
    }
    const Rate& r = std::get<Rate>(rate);
    if (r.currency != currency) {
        return "supplier " + std::to_string(supplier) + " prices SKU " + sku + " in " + r.currency + ", not " + currency;
    }
    const auto amount = decimal_multiply(r.unit_cost, quantity);
    if (!amount) {
        return std::string("amount overflow");
    }
    ToolAssessment a;
    a.amount = *amount;
    a.currency = currency;
    a.attributes = {{"supplier_id", std::to_string(supplier)},
                    {"supplier", plain(srow[1])},
                    {"sku", sku},
                    {"quantity", std::to_string(quantity)},
                    {"unit_price", r.unit_cost.to_string()}};
    a.summary = "purchase order: " + std::to_string(quantity) + " x " + sku + " from " + plain(srow[1]) + " = " +
                amount->to_string() + " " + currency;
    return a;
}

ToolOutcome run_purchase(ToolInvocation& inv, const ToolAssessment& approved) {
    // Re-read the facts at execution: what runs must be what was assessed (and approved).
    auto fresh = assess_purchase(inv);
    if (const auto* e = std::get_if<std::string>(&fresh)) {
        return {false, *e};
    }
    const ToolAssessment& now = std::get<ToolAssessment>(fresh);
    if (!approved.amount || !now.amount || *now.amount != *approved.amount ||
        now.attributes.at("unit_price") != approved.attributes.at("unit_price")) {
        return {false, "the price changed since the call was assessed; nothing was ordered"};
    }
    // Exactly once per (tenant, user, session-qualified call id): a replay of the same call maps
    // to the same order, while equal call ids from other tenants, users or sessions never
    // collide (a collision would refuse a legitimate order and reveal that another exists).
    saga::Sha256 h;
    h.update(std::string_view("bb-agent/po/v2"));
    for (const std::string_view part : {std::string_view(inv.user.tenant), std::string_view(inv.user.subject),
                                        std::string_view(inv.call_id)}) {
        h.update(std::to_string(part.size()) + ":");
        h.update(part);
    }
    const saga::Digest d = h.finish();
    const std::string po_id = "PO-" + saga::to_hex(d).substr(0, 16);
    const auto unit = policy::Amount::parse(now.attributes.at("unit_price"));
    const std::vector<sql::Value> row{
        sql::Value{po_id},
        sql::Value{inv.user.tenant},
        sql::Value{argument_integer(inv.arguments, "supplier_id")},
        sql::Value{argument_string(inv.arguments, "sku")},
        sql::Value{argument_integer(inv.arguments, "quantity")},
        decimal_value(*unit),
        decimal_value(*now.amount),
        sql::Value{now.currency},
        sql::Value{std::string("submitted")},
        sql::Value{inv.user.subject},
        sql::Value{inv.agent.subject},
        inv.approval_id.empty() ? sql::Value{sql::NullValue{}} : sql::Value{inv.approval_id},
        inv.approver ? sql::Value{inv.approver->subject} : sql::Value{sql::NullValue{}},
        sql::Value{argument_string(inv.arguments, "justification")},
    };
    auto inserted = inv.session.execute(
        "INSERT INTO purchase_orders (id, tenant, supplier_id, sku, quantity, unit_price, amount, currency, status, "
        "requested_by, agent, approval_id, approved_by, justification) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)",
        row);
    if (!inserted.ok()) {
        return {false, "purchase order refused by the database: " + inserted.error().message};
    }
    return {true, "created purchase order " + po_id + ": " + now.summary + " (status submitted" +
                      (inv.approval_id.empty() ? "" : ", approval " + inv.approval_id) + ")"};
}

}  // namespace

void register_enterprise_tools(ToolRegistry& registry, const EnterpriseToolsConfig& config) {
    if (config.compiler == nullptr || config.catalog == nullptr || config.max_rows == 0) {
        throw std::invalid_argument("register_enterprise_tools: compiler, catalog and max_rows are required");
    }
    const EnterpriseToolsConfig cfg = config;

    ToolDefinition query;
    query.name = "sql.query";
    query.description = "Answer a question about suppliers, cost rates or purchase orders from the database.";
    query.parameters = must_schema(R"({"type":"object","additionalProperties":false,"required":["question"],
        "properties":{"question":{"type":"string","minLength":3,"maxLength":500,
                                  "description":"The question in plain English"}}})");
    query.sensitivity = policy::Sensitivity::internal;
    query.run = [cfg](ToolInvocation& inv, const ToolAssessment&) { return run_query(inv, cfg); };

    ToolDefinition estimate;
    estimate.name = "costing.estimate";
    estimate.description = "Estimate the cost of a list of SKUs and quantities at the cheapest contracted rate.";
    estimate.parameters = must_schema(R"({"type":"object","additionalProperties":false,"required":["lines","currency"],
        "properties":{
          "currency":{"type":"string","format":"currency"},
          "lines":{"type":"array","minItems":1,"maxItems":50,"items":{
            "type":"object","additionalProperties":false,"required":["sku","quantity"],
            "properties":{"sku":{"type":"string","minLength":1,"maxLength":40},
                          "quantity":{"type":"integer","minimum":1,"maximum":1000000}}}}}})");
    estimate.sensitivity = policy::Sensitivity::confidential;
    estimate.run = [](ToolInvocation& inv, const ToolAssessment&) { return run_estimate(inv); };

    ToolDefinition purchase;
    purchase.name = "procurement.create_purchase_order";
    purchase.description = "Raise a purchase order with an approved supplier at its contracted price.";
    purchase.parameters = must_schema(R"({"type":"object","additionalProperties":false,
        "required":["supplier_id","sku","quantity","currency","justification"],
        "properties":{
          "supplier_id":{"type":"integer","minimum":1},
          "sku":{"type":"string","minLength":1,"maxLength":40},
          "quantity":{"type":"integer","minimum":1,"maximum":100000},
          "currency":{"type":"string","format":"currency"},
          "justification":{"type":"string","minLength":10,"maxLength":500}}})");
    purchase.sensitivity = policy::Sensitivity::confidential;
    purchase.mutating = true;
    purchase.assess = assess_purchase;
    purchase.run = run_purchase;

    for (ToolDefinition* t : {&query, &estimate, &purchase}) {
        if (!registry.add(std::move(*t))) {
            throw std::invalid_argument("register_enterprise_tools: a tool with this name is already registered");
        }
    }
}

std::vector<std::string> enterprise_schema() {
    return {
        "CREATE TABLE suppliers (id INT PRIMARY KEY, tenant TEXT NOT NULL, name TEXT NOT NULL, "
        "status TEXT NOT NULL, country TEXT NOT NULL)",
        "CREATE TABLE cost_rates (id INT PRIMARY KEY, tenant TEXT NOT NULL, sku TEXT NOT NULL, "
        "description TEXT NOT NULL, supplier_id INT NOT NULL REFERENCES suppliers, "
        "unit_cost DECIMAL(12, 2) NOT NULL, currency TEXT NOT NULL)",
        "CREATE TABLE purchase_orders (id TEXT PRIMARY KEY, tenant TEXT NOT NULL, supplier_id INT NOT NULL, "
        "sku TEXT NOT NULL, quantity INT NOT NULL, unit_price DECIMAL(12, 2) NOT NULL, "
        "amount DECIMAL(14, 2) NOT NULL, currency TEXT NOT NULL, status TEXT NOT NULL, "
        "requested_by TEXT NOT NULL, agent TEXT NOT NULL, approval_id TEXT, approved_by TEXT, "
        "justification TEXT NOT NULL)",
    };
}

std::vector<policy::TableResource> enterprise_table_resources() {
    policy::TableResource suppliers;
    suppliers.table = "suppliers";
    suppliers.sensitivity = policy::Sensitivity::internal;
    suppliers.tenant_column = "tenant";
    suppliers.attribute_columns = {{"status", "status"}};

    policy::TableResource rates;
    rates.table = "cost_rates";
    rates.sensitivity = policy::Sensitivity::confidential;
    rates.tenant_column = "tenant";

    policy::TableResource orders;
    orders.table = "purchase_orders";
    orders.sensitivity = policy::Sensitivity::confidential;
    orders.tenant_column = "tenant";
    orders.amount_column = "amount";
    orders.currency_column = "currency";
    orders.attribute_columns = {{"status", "status"}, {"agent", "agent"}};
    return {suppliers, rates, orders};
}

nl2sql::DataSecurityPolicy enterprise_data_security() {
    nl2sql::DataSecurityPolicy p;
    p.row_filters = {{"suppliers", "tenant", nl2sql::RowFilterSource::tenant, {}, {}},
                     {"cost_rates", "tenant", nl2sql::RowFilterSource::tenant, {}, {}},
                     {"purchase_orders", "tenant", nl2sql::RowFilterSource::tenant, {}, {}}};
    p.masks = {{"purchase_orders", "justification", nl2sql::MaskMethod::redact, 4, {"procurement_manager"}}};
    return p;
}

nl2sql::Annotations enterprise_annotations() {
    nl2sql::Annotations a;
    a.table_synonyms = {{"suppliers", {"supplier", "vendor", "vendors"}},
                        {"cost_rates", {"cost rate", "cost rates", "rates", "prices"}},
                        {"purchase_orders", {"purchase order", "purchase orders", "orders", "po", "pos"}}};
    a.column_synonyms = {{"cost_rates.unit_cost", {"cost", "unit cost", "price"}},
                         {"purchase_orders.amount", {"value", "total"}}};
    return a;
}

}  // namespace blackbox::agent
