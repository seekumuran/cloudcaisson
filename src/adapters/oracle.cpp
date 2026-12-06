#include "blackbox/adapters/oracle.hpp"

#include "read.hpp"

#include <map>

namespace blackbox::adapters::oracle {

namespace {

using detail::CodeMap;
using detail::JsonFields;
using detail::Need;
using detail::Node;

constexpr std::array<std::pair<std::string_view, UnitOfMeasure>, 10> kUnits = {{
    {"Ea", UnitOfMeasure::each},
    {"KG", UnitOfMeasure::kilogram},
    {"G", UnitOfMeasure::gram},
    {"L", UnitOfMeasure::litre},
    {"M", UnitOfMeasure::metre},
    {"HR", UnitOfMeasure::hour},
    {"HRS", UnitOfMeasure::hour},
    {"BOX", UnitOfMeasure::box},
    {"PAL", UnitOfMeasure::pallet},
    {"PLT", UnitOfMeasure::pallet},
}};
constexpr std::array<std::pair<std::string_view, OrderStatus>, 9> kStatuses = {{
    {"DOO_DRAFT", OrderStatus::draft},
    {"DRAFT", OrderStatus::draft},
    {"OPEN", OrderStatus::open},
    {"DOO_OPEN", OrderStatus::open},
    {"PROCESSING", OrderStatus::open},
    {"CLOSED", OrderStatus::fulfilled},
    {"DOO_CLOSED", OrderStatus::fulfilled},
    {"CANCELED", OrderStatus::cancelled},
    {"DOO_CANCELED", OrderStatus::cancelled},
}};
const CodeMap<UnitOfMeasure> kUom{kUnits, true};
const CodeMap<OrderStatus> kStatus{kStatuses, true};

void finish(Inbound& out, Issues& record, std::optional<Event> event) {
    const bool failed = has_errors(record) || !event;
    detail::merge_issues(out.issues, record);
    if (failed) {
        ++out.rejected;
    } else {
        out.events.push_back(std::move(*event));
    }
}

/// The first object of a child that may be an object, an array, or a wrapped array.
std::optional<std::pair<const Node*, std::string>> first_object(const JsonFields& f, std::string_view key) {
    const Node* n = f.raw(key);
    if (n == nullptr) {
        return std::nullopt;
    }
    if (n->is(contracts::NodeKind::mapping) && n->find("items") == nullptr) {
        return std::make_pair(n, f.path(key));
    }
    const auto list = f.collection(key, Need::optional);
    if (!list || list->first->items().empty()) {
        return std::nullopt;
    }
    const Node& first = list->first->items().front();
    if (!first.is(contracts::NodeKind::mapping)) {
        f.error("invalid_type", key, "expected objects");
        return std::nullopt;
    }
    return std::make_pair(&first, detail::pointer(list->second, 0));
}

std::optional<Event> account(const JsonFields& f, IdentityMap& ids, Timestamp received_at) {
    Issues& issues = f.issues();
    const std::optional<std::string> key = f.text("PartyNumber", Need::required);
    if (const std::optional<std::string> type = f.text("PartyType", Need::optional); type && *type != "ORGANIZATION") {
        f.error("unsupported_value", "PartyType", "accounts are organizations; '" + *type + "' is not translated");
    }
    Customer c;
    c.kind = PartyKind::organization;
    c.name = f.text("OrganizationName", Need::required).value_or(std::string());
    if (const auto addr = first_object(f, "PrimaryAddress")) {
        const JsonFields a(*addr->first, addr->second, issues);
        PostalAddress pa;
        pa.line1 = a.text_or_empty("AddressLine1");
        pa.line2 = a.text_or_empty("AddressLine2");
        pa.city = a.text_or_empty("City");
        pa.region = a.text_or_empty("State");
        pa.postal_code = a.text_or_empty("PostalCode");
        if (const std::optional<CountryCode> country = a.country("Country", Need::required)) {
            pa.country = *country;
        }
        c.address = pa;
    }
    c.email = f.email("EmailAddress", Need::optional);
    c.currency = f.currency("CurrencyCode", Need::optional);
    const std::string status = f.text_or_empty("PartyStatus");
    if (status == "I") {
        c.blocked = true;
    } else if (!status.empty() && status != "A") {
        f.error("invalid_value", "PartyStatus", "'" + status + "' is neither A (active) nor I (inactive)");
    }
    const Timestamp occurred = f.timestamp("LastUpdateDate", Need::optional).value_or(received_at);
    if (!key || has_errors(issues)) {
        return std::nullopt;
    }
    const auto id =
        detail::canonical_id<CustomerId>(ids, EntityType::customer, SourceSystem::oracle_fusion, *key, issues, f.path());
    if (!id) {
        return std::nullopt;
    }
    c.id = *id;
    detail::validate_into(c, f.path(), issues);
    if (has_errors(issues)) {
        return std::nullopt;
    }
    return make_upsert_event(c, SourceRef{SourceSystem::oracle_fusion, "accounts", *key}, occurred);
}

std::optional<Event> sales_order(const JsonFields& f, IdentityMap& ids, Timestamp received_at) {
    Issues& issues = f.issues();
    const std::optional<std::string> key = f.text("OrderNumber", Need::required);
    const std::optional<std::string> buyer = f.text("BuyingPartyNumber", Need::required);
    const std::optional<CurrencyCode> currency = f.currency("TransactionalCurrencyCode", Need::required);
    SalesOrder o;
    if (const std::optional<Date> d = f.date("TransactionOn", Need::required)) {
        o.order_date = *d;
    }
    if (const std::optional<std::string> status = f.text("StatusCode", Need::required)) {
        if (const std::optional<OrderStatus> s = kStatus.decode(*status)) {
            o.status = *s;
        } else {
            f.error("invalid_value", "StatusCode", "no CDM status for Oracle status '" + *status + "'");
        }
    }
    const auto lines = f.collection("lines", Need::required);
    if (currency && lines) {
        o.currency = *currency;
        for (std::size_t i = 0; i < lines->first->items().size(); ++i) {
            const JsonFields l(lines->first->items()[i], detail::pointer(lines->second, i), issues);
            OrderLine line;
            if (const std::optional<std::string> n = l.text("LineNumber", Need::required)) {
                if (const std::optional<std::uint32_t> number = detail::parse_line_number(*n)) {
                    line.line_number = *number;
                } else {
                    l.error("invalid_value", "LineNumber", "'" + *n + "' is not a line number");
                }
            }
            if (const std::optional<std::string> product = l.text("ProductNumber", Need::required)) {
                if (const std::optional<ProductId> p = ProductId::make(*product)) {
                    line.product = *p;
                } else {
                    l.error("invalid_value", "ProductNumber", "'" + *product + "' is not a product id");
                }
            }
            line.description = l.text_or_empty("ProductDescription");
            if (const std::optional<Decimal> q = l.decimal("OrderedQuantity", 6, Need::required)) {
                line.quantity.value = *q;
            }
            if (const std::optional<std::string> uom = l.text("OrderedUOMCode", Need::required)) {
                if (const std::optional<UnitOfMeasure> u = kUom.decode(*uom)) {
                    line.quantity.unit = *u;
                } else {
                    l.error("unknown_unit", "OrderedUOMCode", "no CDM unit for Oracle UOM '" + *uom + "'");
                }
            }
            if (const std::optional<Money> price = l.money("UnitSellingPrice", *currency, Need::required)) {
                line.unit_price = *price;
            }
            if (const std::optional<Money> net = l.money("ExtendedAmount", *currency, Need::required)) {
                line.net_amount = *net;
            }
            o.lines.push_back(std::move(line));
        }
    }
    const Timestamp occurred = f.timestamp("LastUpdateDate", Need::optional).value_or(received_at);
    if (!key || !buyer || has_errors(issues)) {
        return std::nullopt;
    }
    const auto id =
        detail::canonical_id<SalesOrderId>(ids, EntityType::sales_order, SourceSystem::oracle_fusion, *key, issues, f.path());
    const auto customer = detail::canonical_id<CustomerId>(ids, EntityType::customer, SourceSystem::oracle_fusion, *buyer,
                                                           issues, f.path("BuyingPartyNumber"));
    if (!id || !customer) {
        return std::nullopt;
    }
    o.id = *id;
    o.customer = *customer;
    o.order_number = *key;
    detail::validate_into(o, f.path(), issues);
    if (has_errors(issues)) {
        return std::nullopt;
    }
    return make_upsert_event(o, SourceRef{SourceSystem::oracle_fusion, "salesOrdersForOrderHub", *key}, occurred);
}

template <typename F>
Inbound each_record(std::string_view json, F translate) {
    Inbound out;
    const std::optional<Node> root = detail::parse_json_document(json, out.issues);
    if (!root) {
        return out;
    }
    for (const auto& [node, path] : detail::records(*root)) {
        Issues record;
        std::optional<Event> event;
        if (!node->is(contracts::NodeKind::mapping)) {
            add_error(record, "invalid_type", path, "a record must be an object");
        } else {
            event = translate(JsonFields(*node, path, record));
        }
        finish(out, record, std::move(event));
    }
    return out;
}

// --- FBDI ---------------------------------------------------------------------------------

/// Typed access to one positional FBDI row.
class FbdiRow {
public:
    FbdiRow(const csv::Row& row, std::string file, std::size_t number, std::span<const std::string_view> columns,
            Issues& issues)
        : row_(row), file_(std::move(file)), number_(number), columns_(columns), issues_(issues) {}

    [[nodiscard]] std::string path(std::size_t column) const {
        return file_ + ":" + std::to_string(number_) + ":" + std::string(columns_[column]);
    }
    [[nodiscard]] std::string cell(std::size_t column) const {
        return column < row_.size() ? row_[column] : std::string();
    }
    std::optional<std::string> required(std::size_t column) const {
        std::string v = cell(column);
        if (v.empty()) {
            add_error(issues_, "missing_field", path(column), "required column is empty");
            return std::nullopt;
        }
        return v;
    }
    std::optional<Money> money(std::size_t column, CurrencyCode currency) const {
        const std::optional<std::string> t = required(column);
        if (!t) {
            return std::nullopt;
        }
        const std::optional<Decimal> d = Decimal::parse(*t);
        const std::optional<Money> m = d ? Money::of(*d, currency) : std::nullopt;
        if (!m) {
            add_error(issues_, "invalid_amount", path(column),
                      "'" + *t + "' is not an exact amount in " + std::string(currency.code()));
        }
        return m;
    }
    [[nodiscard]] Issues& issues() const noexcept { return issues_; }

private:
    const csv::Row& row_;
    std::string file_;
    std::size_t number_;
    std::span<const std::string_view> columns_;
    Issues& issues_;
};

constexpr const char* kInvoicesFile = "ApInvoicesInterface.csv";
constexpr const char* kLinesFile = "ApInvoiceLinesInterface.csv";

struct PendingInvoice {
    SupplierInvoice invoice;
    std::string key;
    std::string path;
    Issues issues;
    bool header_ok{false};
};

}  // namespace

Inbound accounts_from_rest(std::string_view json, IdentityMap& ids, Timestamp received_at) {
    return each_record(json, [&](const JsonFields& f) { return account(f, ids, received_at); });
}

Inbound sales_orders_from_rest(std::string_view json, IdentityMap& ids, Timestamp received_at) {
    return each_record(json, [&](const JsonFields& f) { return sales_order(f, ids, received_at); });
}

Translated<std::string> account_to_rest(const Customer& c, const IdentityMap& ids) {
    Translated<std::string> out;
    out.issues = validate(c);
    if (c.kind == PartyKind::person) {
        add_error(out.issues, "unsupported_value", "kind", "Oracle accounts are organizations; persons are contacts");
    }
    if (has_errors(out.issues)) {
        return out;
    }
    json::Value v = json::Value::object();
    if (const std::optional<std::string> key =
            ids.external_key(EntityType::customer, c.id.value(), SourceSystem::oracle_fusion)) {
        v.set("PartyNumber", json::Value::string(*key));
    }
    v.set("PartyType", json::Value::string("ORGANIZATION"))
        .set("OrganizationName", json::Value::string(c.name))
        .set("PartyStatus", json::Value::string(c.blocked ? "I" : "A"));
    if (c.address) {
        v.set("PrimaryAddress", json::Value::array().push(json::Value::object()
                                                              .set("AddressLine1", json::Value::string(c.address->line1))
                                                              .set("AddressLine2", json::Value::string(c.address->line2))
                                                              .set("City", json::Value::string(c.address->city))
                                                              .set("State", json::Value::string(c.address->region))
                                                              .set("PostalCode", json::Value::string(c.address->postal_code))
                                                              .set("Country", json::Value::string(c.address->country.code()))));
    }
    if (c.email) {
        v.set("EmailAddress", json::Value::string(c.email->value()));
    }
    if (c.currency) {
        v.set("CurrencyCode", json::Value::string(c.currency->code()));
    }
    out.value = v.dump();
    return out;
}

Translated<std::string> sales_order_to_rest(const SalesOrder& o, const IdentityMap& ids) {
    Translated<std::string> out;
    out.issues = validate(o);
    const std::optional<std::string> buyer = detail::reference_key(ids, EntityType::customer, o.customer.value(),
                                                                   SourceSystem::oracle_fusion, out.issues, "customer");
    if (has_errors(out.issues)) {
        return out;
    }
    json::Value v = json::Value::object();
    if (const std::optional<std::string> key =
            ids.external_key(EntityType::sales_order, o.id.value(), SourceSystem::oracle_fusion)) {
        v.set("OrderNumber", json::Value::string(*key));
    } else {
        v.set("SourceTransactionSystem", json::Value::string("BLACKBOX"))
            .set("SourceTransactionNumber", json::Value::string(o.order_number));
    }
    v.set("BuyingPartyNumber", json::Value::string(*buyer))
        .set("TransactionalCurrencyCode", json::Value::string(o.currency.code()))
        .set("TransactionOn", json::Value::string(o.order_date.iso() + "T00:00:00+00:00"))
        .set("StatusCode", json::Value::string(*kStatus.encode(o.status)));
    json::Value lines = json::Value::array();
    for (const OrderLine& l : o.lines) {
        lines.push(json::Value::object()
                       .set("LineNumber", json::Value::integer(l.line_number))
                       .set("ProductNumber", json::Value::string(l.product.value()))
                       .set("ProductDescription", json::Value::string(l.description))
                       .set("OrderedQuantity", json::Value::number_text(l.quantity.value.to_string()))
                       .set("OrderedUOMCode", json::Value::string(*kUom.encode(l.quantity.unit)))
                       .set("UnitSellingPrice", json::Value::number_text(l.unit_price.amount().to_string()))
                       .set("ExtendedAmount", json::Value::number_text(l.net_amount.amount().to_string())));
    }
    v.set("lines", std::move(lines));
    out.value = v.dump();
    return out;
}

Inbound ap_invoices_from_fbdi(const FbdiApInvoices& files, IdentityMap& ids, Timestamp received_at) {
    Inbound out;
    const csv::ParseResult headers = csv::parse(files.invoices_csv);
    const csv::ParseResult lines = csv::parse(files.lines_csv);
    if (!headers.error.empty()) {
        add_error(out.issues, "malformed_document", std::string(kInvoicesFile) + ":" + std::to_string(headers.line),
                  headers.error);
    }
    if (!lines.error.empty()) {
        add_error(out.issues, "malformed_document", std::string(kLinesFile) + ":" + std::to_string(lines.line),
                  lines.error);
    }
    if (has_errors(out.issues)) {
        return out;
    }
    std::map<std::string, PendingInvoice> pending;  // by INVOICE_ID
    std::vector<std::string> order;
    for (std::size_t r = 0; r < headers.rows.size(); ++r) {
        PendingInvoice p;
        const FbdiRow row(headers.rows[r], kInvoicesFile, r + 1, kFbdiInvoiceColumns, p.issues);
        p.path = std::string(kInvoicesFile) + ":" + std::to_string(r + 1);
        const std::optional<std::string> invoice_id = row.required(0);
        if (invoice_id && invoice_id->find_first_not_of("0123456789") != std::string::npos) {
            add_error(p.issues, "invalid_value", row.path(0), "'" + *invoice_id + "' is not a numeric INVOICE_ID");
        }
        const std::optional<std::string> number = row.required(3);
        const std::optional<std::string> supplier = row.required(7);
        const std::optional<std::string> currency_code = row.required(9);
        std::optional<CurrencyCode> currency;
        if (currency_code) {
            currency = CurrencyCode::parse(*currency_code);
            if (!currency) {
                add_error(p.issues, "invalid_currency", row.path(9), "'" + *currency_code + "' is not a supported currency");
            }
        }
        if (const std::string payment = row.cell(10); !payment.empty() && payment != currency_code.value_or("")) {
            add_error(p.issues, "unsupported_value", row.path(10), "payment in another currency is not modeled");
        }
        if (const std::optional<std::string> date = row.required(5)) {
            if (const std::optional<Date> d = Date::parse_separated(*date, '/')) {
                p.invoice.invoice_date = *d;
            } else {
                add_error(p.issues, "invalid_date", row.path(5), "'" + *date + "' is not a YYYY/MM/DD date");
            }
        }
        if (currency) {
            if (const std::optional<Money> total = row.money(4, *currency)) {
                p.invoice.total = *total;
            }
        }
        p.invoice.business_unit = row.cell(1);
        p.invoice.supplier_name = row.cell(6);
        p.invoice.description = row.cell(11);
        if (invoice_id && number && supplier) {
            p.invoice.invoice_number = *number;
            p.invoice.supplier_number = *supplier;
            p.key = *supplier + ":" + *number;
            p.header_ok = true;
            if (pending.contains(*invoice_id)) {
                add_error(out.issues, "duplicate_key", row.path(0), "INVOICE_ID " + *invoice_id + " appears twice");
                ++out.rejected;
                continue;
            }
            order.push_back(*invoice_id);
            pending.emplace(*invoice_id, std::move(p));
        } else {
            detail::merge_issues(out.issues, p.issues);
            ++out.rejected;
        }
    }
    for (std::size_t r = 0; r < lines.rows.size(); ++r) {
        Issues orphan;
        const csv::Row& raw = lines.rows[r];
        const std::string invoice_id = raw.empty() ? std::string() : raw[0];
        const auto it = pending.find(invoice_id);
        Issues& issues = it != pending.end() ? it->second.issues : orphan;
        const FbdiRow row(raw, kLinesFile, r + 1, kFbdiLineColumns, issues);
        if (it == pending.end()) {
            add_error(orphan, "unknown_reference", row.path(0), "no invoice with INVOICE_ID '" + invoice_id + "'");
            detail::merge_issues(out.issues, orphan);
            continue;
        }
        SupplierInvoice& inv = it->second.invoice;
        InvoiceLine line;
        if (const std::optional<std::string> n = row.required(1)) {
            if (const std::optional<std::uint32_t> number = detail::parse_line_number(*n)) {
                line.line_number = *number;
            } else {
                add_error(issues, "invalid_value", row.path(1), "'" + *n + "' is not a line number");
            }
        }
        if (const std::optional<std::string> type = row.required(2); type && *type != "ITEM") {
            add_error(issues, "unsupported_value", row.path(2), "only ITEM lines are translated, not '" + *type + "'");
        }
        if (!inv.total.currency().is_none()) {
            if (const std::optional<Money> amount = row.money(3, inv.total.currency())) {
                line.amount = *amount;
            }
        }
        for (const std::size_t ignored : {std::size_t{4}, std::size_t{5}, std::size_t{6}}) {
            if (!row.cell(ignored).empty()) {
                add_warning(issues, "field_not_supported", row.path(ignored), "invoice line quantities are not modeled");
            }
        }
        line.description = row.cell(7);
        line.distribution_account = row.cell(8);
        inv.lines.push_back(std::move(line));
    }
    for (const std::string& invoice_id : order) {
        PendingInvoice& p = pending.at(invoice_id);
        std::optional<Event> event;
        if (!has_errors(p.issues)) {
            if (const auto id = detail::canonical_id<SupplierInvoiceId>(ids, EntityType::supplier_invoice,
                                                                         SourceSystem::oracle_fusion, p.key, p.issues,
                                                                         p.path)) {
                p.invoice.id = *id;
                detail::validate_into(p.invoice, p.path, p.issues);
                if (!has_errors(p.issues)) {
                    event = make_upsert_event(p.invoice, SourceRef{SourceSystem::oracle_fusion, "ApInvoicesInterface", p.key},
                                              received_at);
                }
            }
        }
        finish(out, p.issues, std::move(event));
    }
    return out;
}

Translated<FbdiApInvoices> ap_invoices_to_fbdi(std::span<const SupplierInvoice> invoices, std::string_view source) {
    Translated<FbdiApInvoices> out;
    std::vector<csv::Row> header_rows;
    std::vector<csv::Row> line_rows;
    for (std::size_t i = 0; i < invoices.size(); ++i) {
        const SupplierInvoice& inv = invoices[i];
        for (Issue issue : validate(inv)) {
            issue.path = "invoices[" + std::to_string(i) + "]." + issue.path;
            out.issues.push_back(std::move(issue));
        }
        const std::string invoice_id = std::to_string(i + 1);
        const std::string currency(inv.total.currency().code());
        header_rows.push_back(csv::Row{invoice_id, inv.business_unit, std::string(source), inv.invoice_number,
                                       inv.total.amount().to_string(), inv.invoice_date.separated('/'), inv.supplier_name,
                                       inv.supplier_number, "", currency, currency, inv.description});
        for (const InvoiceLine& l : inv.lines) {
            line_rows.push_back(csv::Row{invoice_id, std::to_string(l.line_number), "ITEM", l.amount.amount().to_string(),
                                         "", "", "", l.description, l.distribution_account});
        }
    }
    if (!has_errors(out.issues)) {
        out.value = FbdiApInvoices{csv::write(header_rows), csv::write(line_rows)};
    }
    return out;
}

}  // namespace blackbox::adapters::oracle
