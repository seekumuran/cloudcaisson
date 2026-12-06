#include "blackbox/adapters/salesforce.hpp"

#include "read.hpp"

namespace blackbox::adapters::salesforce {

namespace {

using contracts::Member;
using contracts::SourceLocation;
using detail::JsonFields;
using detail::Need;
using detail::Node;

void finish(Inbound& out, Issues& record, std::optional<Event> event) {
    const bool failed = has_errors(record) || !event;
    detail::merge_issues(out.issues, record);
    if (failed) {
        ++out.rejected;
    } else {
        out.events.push_back(std::move(*event));
    }
}

std::optional<std::string> sf_id(const JsonFields& f, std::string_view key, Need need) {
    const std::optional<std::string> raw = f.text(key, need);
    if (!raw) {
        return std::nullopt;
    }
    std::optional<std::string> id = normalize_id(*raw);
    if (!id) {
        f.error("invalid_value", key, "'" + *raw + "' is not a Salesforce id (or its checksum is wrong)");
    }
    return id;
}

/// Billing address from flat Billing* fields or a compound BillingAddress (REST: lower camel
/// case, CDC: upper camel case).
std::optional<PostalAddress> billing_address(const JsonFields& f) {
    std::string street;
    std::string city;
    std::string state;
    std::string postal;
    std::optional<std::string> country_code;
    std::optional<std::string> country_name;
    std::string code_path;
    if (const Node* compound = f.object("BillingAddress", Need::optional)) {
        const JsonFields a(*compound, f.path("BillingAddress"), f.issues());
        const auto pick = [&](std::string_view lower, std::string_view upper) {
            return a.raw(lower) != nullptr ? a.text_or_empty(lower) : a.text_or_empty(upper);
        };
        street = pick("street", "Street");
        city = pick("city", "City");
        state = pick("state", "State");
        postal = pick("postalCode", "PostalCode");
        const std::string code = pick("countryCode", "CountryCode");
        const std::string name = pick("country", "Country");
        country_code = code.empty() ? std::nullopt : std::optional<std::string>(code);
        country_name = name.empty() ? std::nullopt : std::optional<std::string>(name);
        code_path = a.path(a.raw("countryCode") != nullptr ? "countryCode" : "CountryCode");
    } else {
        street = f.text_or_empty("BillingStreet");
        city = f.text_or_empty("BillingCity");
        state = f.text_or_empty("BillingState");
        postal = f.text_or_empty("BillingPostalCode");
        country_code = f.text("BillingCountryCode", Need::optional);
        country_name = f.text("BillingCountry", Need::optional);
        code_path = f.path("BillingCountryCode");
    }
    if (street.empty() && city.empty() && state.empty() && postal.empty() && !country_code && !country_name) {
        return std::nullopt;
    }
    PostalAddress a;
    const std::size_t newline = street.find('\n');
    if (newline == std::string::npos) {
        a.line1 = street;
    } else {
        a.line1 = street.substr(0, newline);
        if (!a.line1.empty() && a.line1.back() == '\r') {
            a.line1.pop_back();
        }
        a.line2 = street.substr(newline + 1);
    }
    a.city = city;
    a.region = state;
    a.postal_code = postal;
    if (!country_code) {
        add_error(f.issues(), "country_code_required", code_path,
                  country_name ? "the country is only given by name ('" + *country_name +
                                     "'); enable state and country picklists to get ISO codes"
                               : std::string("the billing address has no country code"));
        return std::nullopt;
    }
    if (const std::optional<CountryCode> c = CountryCode::parse(*country_code)) {
        a.country = *c;
    } else {
        add_error(f.issues(), "invalid_country", code_path, "'" + *country_code + "' is not an ISO 3166-1 alpha-2 code");
        return std::nullopt;
    }
    return a;
}

Timestamp last_modified(const JsonFields& f, Timestamp fallback) {
    if (f.raw("LastModifiedDate") != nullptr) {
        return f.timestamp("LastModifiedDate", Need::required).value_or(fallback);
    }
    if (f.raw("SystemModstamp") != nullptr) {
        return f.timestamp("SystemModstamp", Need::required).value_or(fallback);
    }
    return fallback;
}

std::optional<Event> account(const JsonFields& f, IdentityMap& ids, Timestamp received_at, const Options& options) {
    Issues& issues = f.issues();
    const std::optional<std::string> key = sf_id(f, "Id", Need::required);
    Customer c;
    bool person = f.flag("IsPersonAccount", Need::optional).value_or(false);
    if (options.person_account_record_type_id) {
        if (const std::optional<std::string> rt = f.text("RecordTypeId", Need::optional)) {
            const std::optional<std::string> a = normalize_id(*rt);
            const std::optional<std::string> b = normalize_id(*options.person_account_record_type_id);
            person = person || (a && b && *a == *b);
        }
    }
    if (person) {
        c.kind = PartyKind::person;
        const std::optional<std::string> last = f.text("LastName", Need::required);
        c.name = detail::join_words(f.text_or_empty("FirstName"), last.value_or(std::string()));
        c.email = f.email("PersonEmail", Need::optional);
    } else {
        c.kind = PartyKind::organization;
        c.name = f.text("Name", Need::required).value_or(std::string());
    }
    c.address = billing_address(f);
    c.currency = f.currency("CurrencyIsoCode", Need::optional);
    const Timestamp occurred = last_modified(f, received_at);
    if (!key || has_errors(issues)) {
        return std::nullopt;
    }
    const auto id = detail::canonical_id<CustomerId>(ids, EntityType::customer, SourceSystem::salesforce, *key, issues, f.path());
    if (!id) {
        return std::nullopt;
    }
    c.id = *id;
    detail::validate_into(c, f.path(), issues);
    if (has_errors(issues)) {
        return std::nullopt;
    }
    return make_upsert_event(c, SourceRef{SourceSystem::salesforce, "Account", *key}, occurred);
}

std::optional<Event> order(const JsonFields& f, IdentityMap& ids, Timestamp received_at, const Options& options) {
    Issues& issues = f.issues();
    const std::optional<std::string> key = sf_id(f, "Id", Need::required);
    const std::optional<std::string> account_id = sf_id(f, "AccountId", Need::required);
    SalesOrder o;
    o.order_number = f.text_or_empty("OrderReferenceNumber");
    if (o.order_number.empty()) {
        o.order_number = f.text("OrderNumber", Need::required).value_or(std::string());
    }
    if (const std::optional<Date> d = f.date("EffectiveDate", Need::required)) {
        o.order_date = *d;
    }
    if (const std::optional<std::string> status = f.text("Status", Need::required)) {
        bool known = false;
        for (const auto& [value, mapped] : options.order_status) {
            if (value == *status) {
                o.status = mapped;
                known = true;
                break;
            }
        }
        if (!known) {
            f.error("invalid_value", "Status", "no CDM status is configured for Order Status '" + *status + "'");
        }
    }
    std::optional<CurrencyCode> currency = f.currency("CurrencyIsoCode", Need::optional);
    if (!currency && f.raw("CurrencyIsoCode") == nullptr) {
        currency = options.default_currency;
        if (!currency) {
            f.error("missing_field", "CurrencyIsoCode", "no CurrencyIsoCode and no default currency is configured");
        }
    }
    const auto items = f.collection("OrderItems", Need::required);
    if (currency && items) {
        o.currency = *currency;
        for (std::size_t i = 0; i < items->first->items().size(); ++i) {
            const JsonFields it(items->first->items()[i], detail::pointer(items->second, i), issues);
            OrderLine line;
            line.line_number = static_cast<std::uint32_t>(i + 1);
            if (const std::optional<std::string> n = it.text("OrderItemNumber", Need::optional)) {
                if (const std::optional<std::uint32_t> number = detail::parse_line_number(*n)) {
                    line.line_number = *number;
                } else {
                    it.error("invalid_value", "OrderItemNumber", "'" + *n + "' is not a line number");
                }
            }
            if (const Node* product = it.object("Product2", Need::required)) {
                const JsonFields p(*product, it.path("Product2"), issues);
                if (const std::optional<std::string> code = p.text(options.product_code_field, Need::required)) {
                    if (const std::optional<ProductId> pid = ProductId::make(*code)) {
                        line.product = *pid;
                    } else {
                        p.error("invalid_value", options.product_code_field, "'" + *code + "' is not a product id");
                    }
                }
            }
            line.description = it.text_or_empty("Description");
            if (const std::optional<Decimal> q = it.decimal("Quantity", 6, Need::required)) {
                line.quantity = Quantity{*q, UnitOfMeasure::each};
            }
            if (const std::optional<Money> price = it.money("UnitPrice", *currency, Need::required)) {
                line.unit_price = *price;
            }
            if (const std::optional<Money> net = it.money("TotalPrice", *currency, Need::optional)) {
                line.net_amount = *net;
            } else if (const std::optional<Decimal> extended = line.unit_price.amount().times(line.quantity.value)) {
                if (const std::optional<Money> computed = Money::of(*extended, *currency)) {
                    line.net_amount = *computed;
                } else {
                    it.error("invalid_amount", "UnitPrice", "unit price x quantity is not exact in " +
                                                                std::string(currency->code()));
                }
            }
            o.lines.push_back(std::move(line));
        }
        if (const std::optional<Money> stated = f.money("TotalAmount", *currency, Need::optional)) {
            const std::optional<Money> total = o.total();
            if (!total || !(*total == *stated)) {
                f.error("total_mismatch", "TotalAmount", "Salesforce states " + stated->to_string() +
                                                             " but the items add up to " +
                                                             (total ? total->to_string() : std::string("too much")));
            }
        }
    }
    const Timestamp occurred = last_modified(f, received_at);
    if (!key || !account_id || has_errors(issues)) {
        return std::nullopt;
    }
    const auto id =
        detail::canonical_id<SalesOrderId>(ids, EntityType::sales_order, SourceSystem::salesforce, *key, issues, f.path());
    const auto customer = detail::canonical_id<CustomerId>(ids, EntityType::customer, SourceSystem::salesforce, *account_id,
                                                           issues, f.path("AccountId"));
    if (!id || !customer) {
        return std::nullopt;
    }
    o.id = *id;
    o.customer = *customer;
    detail::validate_into(o, f.path(), issues);
    if (has_errors(issues)) {
        return std::nullopt;
    }
    return make_upsert_event(o, SourceRef{SourceSystem::salesforce, "Order", *key}, occurred);
}

std::optional<Event> sobject(const JsonFields& f, IdentityMap& ids, Timestamp received_at, const Options& options) {
    const Node* attributes = f.object("attributes", Need::required);
    if (attributes == nullptr) {
        return std::nullopt;
    }
    const JsonFields a(*attributes, f.path("attributes"), f.issues());
    const std::optional<std::string> type = a.text("type", Need::required);
    if (!type) {
        return std::nullopt;
    }
    if (*type == "Account") {
        return account(f, ids, received_at, options);
    }
    if (*type == "Order") {
        return order(f, ids, received_at, options);
    }
    a.error("unsupported_object", "type", "no CDM translation for sObject type '" + *type + "'");
    return std::nullopt;
}

std::optional<EntityType> entity_for(std::string_view sobject_type) {
    if (sobject_type == "Account") {
        return EntityType::customer;
    }
    if (sobject_type == "Order") {
        return EntityType::sales_order;
    }
    return std::nullopt;
}

Node string_node(std::string value) { return Node::make_string(std::move(value), SourceLocation{}); }

}  // namespace

std::optional<std::string> normalize_id(std::string_view id) {
    if (id.size() != 15 && id.size() != 18) {
        return std::nullopt;
    }
    for (const char c : id) {
        const bool alnum = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
        if (!alnum) {
            return std::nullopt;
        }
    }
    static constexpr std::string_view kAlphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZ012345";
    std::string out(id.substr(0, 15));
    for (std::size_t chunk = 0; chunk < 3; ++chunk) {
        unsigned bits = 0;
        for (std::size_t j = 0; j < 5; ++j) {
            const char c = id[chunk * 5 + j];
            if (c >= 'A' && c <= 'Z') {
                bits |= 1u << j;
            }
        }
        out.push_back(kAlphabet[bits]);
    }
    if (id.size() == 18 && id.substr(15) != std::string_view(out).substr(15)) {
        return std::nullopt;
    }
    return out;
}

Inbound from_sobjects(std::string_view json, IdentityMap& ids, Timestamp received_at, const Options& options) {
    Inbound out;
    const std::optional<Node> root = detail::parse_json_document(json, out.issues);
    if (!root) {
        return out;
    }
    for (const auto& [node, path] : detail::records(*root)) {
        Issues record;
        std::optional<Event> event;
        if (!node->is(contracts::NodeKind::mapping)) {
            add_error(record, "invalid_type", path, "an sObject must be an object");
        } else {
            event = sobject(JsonFields(*node, path, record), ids, received_at, options);
        }
        finish(out, record, std::move(event));
    }
    return out;
}

Inbound from_change_event(std::string_view json, IdentityMap& ids, Timestamp received_at, const Options& options) {
    Inbound out;
    const std::optional<Node> root = detail::parse_json_document(json, out.issues);
    if (!root) {
        return out;
    }
    const Node* payload = nullptr;
    std::string path;
    if (root->find("ChangeEventHeader") != nullptr) {
        payload = &*root;
    } else if (const Node* data = root->find("data"); data != nullptr && data->find("payload") != nullptr) {
        payload = data->find("payload");
        path = "/data/payload";
    } else if (const Node* p = root->find("payload"); p != nullptr) {
        payload = p;
        path = "/payload";
    }
    if (payload == nullptr || !payload->is(contracts::NodeKind::mapping)) {
        add_error(out.issues, "malformed_document", path, "no change event payload with a ChangeEventHeader");
        return out;
    }
    const JsonFields body(*payload, path, out.issues);
    const Node* header_node = body.object("ChangeEventHeader", Need::required);
    if (header_node == nullptr) {
        return out;
    }
    const JsonFields header(*header_node, body.path("ChangeEventHeader"), out.issues);
    const std::optional<std::string> entity = header.text("entityName", Need::required);
    const std::optional<std::string> change = header.text("changeType", Need::required);
    const auto record_ids = header.collection("recordIds", Need::required);
    std::optional<Timestamp> committed;
    if (const Node* ts = header.raw("commitTimestamp"); ts == nullptr) {
        add_warning(out.issues, "missing_field", header.path("commitTimestamp"),
                    "no commit time: the event is stamped with the receive time");
        committed = received_at;
    } else if (ts->is(contracts::NodeKind::integer)) {
        committed = Timestamp::from_unix_ms(ts->as_integer());
    } else {
        header.error("invalid_type", "commitTimestamp", "expected epoch milliseconds");
    }
    if (!entity || !change || !record_ids || !committed) {
        return out;
    }
    const std::optional<EntityType> type = entity_for(*entity);
    if (!type) {
        header.error("unsupported_object", "entityName", "no CDM translation for '" + *entity + "'");
        return out;
    }
    std::vector<std::string> keys;
    for (std::size_t i = 0; i < record_ids->first->items().size(); ++i) {
        const Node& n = record_ids->first->items()[i];
        const std::optional<std::string> id =
            n.is(contracts::NodeKind::string) ? normalize_id(n.as_string()) : std::nullopt;
        if (!id) {
            add_error(out.issues, "invalid_value", detail::pointer(record_ids->second, i), "not a Salesforce id");
            return out;
        }
        keys.push_back(*id);
    }
    if (*change == "DELETE") {
        for (const std::string& key : keys) {
            out.events.push_back(make_delete_event(*type, ids.resolve(*type, SourceSystem::salesforce, key),
                                                   SourceRef{SourceSystem::salesforce, *entity, key}, *committed));
        }
        return out;
    }
    if (*change == "CREATE") {
        if (keys.size() != 1) {
            header.error("unsupported_value", "recordIds", "a CREATE event for several records carries no per-record fields");
            out.rejected = keys.size();
            return out;
        }
        // The full record: the payload fields plus its Id and sObject type.
        std::vector<Member> members;
        for (const Member& m : payload->members()) {
            if (m.key != "ChangeEventHeader") {
                members.push_back(m);
            }
        }
        members.push_back(Member{"Id", SourceLocation{}, string_node(keys.front())});
        std::vector<Member> attributes;
        attributes.push_back(Member{"type", SourceLocation{}, string_node(*entity)});
        members.push_back(Member{"attributes", SourceLocation{}, Node::make_mapping(std::move(attributes), SourceLocation{})});
        const Node record = Node::make_mapping(std::move(members), SourceLocation{});
        Issues issues;
        std::optional<Event> event = sobject(JsonFields(record, path, issues), ids, *committed, options);
        finish(out, issues, std::move(event));
        return out;
    }
    for (const std::string& key : keys) {
        add_error(out.issues, "partial_change_requires_fetch", header.path("changeType"),
                  *change + " of " + *entity + " " + key +
                      " carries only changed fields: fetch the record and ingest it as an sObject");
        ++out.rejected;
    }
    return out;
}

Translated<std::string> account_to_sobject(const Customer& c, const IdentityMap& ids, const Options& options) {
    Translated<std::string> out;
    out.issues = validate(c);
    json::Value v = json::Value::object();
    v.set("attributes", json::Value::object().set("type", json::Value::string("Account")));
    if (const std::optional<std::string> key = ids.external_key(EntityType::customer, c.id.value(), SourceSystem::salesforce)) {
        v.set("Id", json::Value::string(*key));
    }
    if (c.kind == PartyKind::person) {
        if (!options.person_account_record_type_id) {
            add_error(out.issues, "person_accounts_not_configured", "kind",
                      "writing a person account needs Options::person_account_record_type_id");
        } else {
            const std::size_t space = c.name.find(' ');
            v.set("RecordTypeId", json::Value::string(*options.person_account_record_type_id));
            v.set("FirstName", json::Value::string(space == std::string::npos ? std::string() : c.name.substr(0, space)));
            v.set("LastName", json::Value::string(space == std::string::npos ? c.name : c.name.substr(space + 1)));
            if (c.email) {
                v.set("PersonEmail", json::Value::string(c.email->value()));
            }
        }
    } else {
        v.set("Name", json::Value::string(c.name));
        if (c.email) {
            add_warning(out.issues, "field_not_supported", "email", "business accounts have no email field; not sent");
        }
    }
    if (c.address) {
        v.set("BillingStreet",
              json::Value::string(c.address->line2.empty() ? c.address->line1 : c.address->line1 + "\n" + c.address->line2))
            .set("BillingCity", json::Value::string(c.address->city))
            .set("BillingState", json::Value::string(c.address->region))
            .set("BillingPostalCode", json::Value::string(c.address->postal_code))
            .set("BillingCountryCode", json::Value::string(c.address->country.code()));
    }
    if (c.currency) {
        v.set("CurrencyIsoCode", json::Value::string(c.currency->code()));
    }
    if (c.blocked) {
        add_warning(out.issues, "field_not_supported", "blocked", "Account has no standard blocked flag; not sent");
    }
    if (!has_errors(out.issues)) {
        out.value = v.dump();
    }
    return out;
}

Translated<std::string> order_to_sobject_tree(const SalesOrder& o, const IdentityMap& ids, const Options& options) {
    Translated<std::string> out;
    out.issues = validate(o);
    const std::optional<std::string> account = detail::reference_key(ids, EntityType::customer, o.customer.value(),
                                                                      SourceSystem::salesforce, out.issues, "customer");
    std::optional<std::string> status;
    for (const auto& [value, mapped] : options.order_status) {
        if (mapped == o.status) {
            status = value;
            break;
        }
    }
    if (!status) {
        add_error(out.issues, "unsupported_value", "status",
                  "no Order Status is configured for " + std::string(to_string(o.status)));
    }
    for (std::size_t i = 0; i < o.lines.size(); ++i) {
        if (o.lines[i].line_number != i + 1) {
            add_error(out.issues, "unsupported_value", "lines[" + std::to_string(i) + "].line_number",
                      "Salesforce numbers order items itself: lines must be numbered 1..n");
        }
        if (o.lines[i].quantity.unit != UnitOfMeasure::each) {
            add_error(out.issues, "unsupported_unit", "lines[" + std::to_string(i) + "].quantity",
                      "Salesforce order items have no unit of measure; only 'each' can be sent");
        }
    }
    if (has_errors(out.issues)) {
        return out;
    }
    json::Value record = json::Value::object();
    record.set("attributes", json::Value::object()
                                 .set("type", json::Value::string("Order"))
                                 .set("referenceId", json::Value::string("order-" + o.order_number)));
    if (const std::optional<std::string> key = ids.external_key(EntityType::sales_order, o.id.value(), SourceSystem::salesforce)) {
        record.set("Id", json::Value::string(*key));
    }
    record.set("AccountId", json::Value::string(*account))
        .set("OrderReferenceNumber", json::Value::string(o.order_number))
        .set("EffectiveDate", json::Value::string(o.order_date.iso()))
        .set("Status", json::Value::string(*status))
        .set("CurrencyIsoCode", json::Value::string(o.currency.code()));
    json::Value items = json::Value::array();
    for (const OrderLine& l : o.lines) {
        items.push(json::Value::object()
                       .set("attributes", json::Value::object()
                                              .set("type", json::Value::string("OrderItem"))
                                              .set("referenceId", json::Value::string("item-" + std::to_string(l.line_number))))
                       .set("Product2", json::Value::object().set(options.product_code_field,
                                                                  json::Value::string(l.product.value())))
                       .set("Description", json::Value::string(l.description))
                       .set("Quantity", json::Value::number_text(l.quantity.value.to_string()))
                       .set("UnitPrice", json::Value::number_text(l.unit_price.amount().to_string())));
    }
    record.set("OrderItems", json::Value::object().set("records", std::move(items)));
    out.value = json::Value::object().set("records", json::Value::array().push(std::move(record))).dump();
    return out;
}

}  // namespace blackbox::adapters::salesforce
