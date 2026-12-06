#include "blackbox/adapters/cdm.hpp"

#include "codec.hpp"

#include "blackbox/adapters/formats.hpp"
#include "blackbox/saga/idempotency.hpp"
#include "blackbox/wire/crc32c.hpp"

#include <array>
#include <set>
#include <type_traits>

namespace blackbox::adapters {

namespace {

constexpr std::uint8_t kEventVersion = 1;
constexpr std::size_t kEventHeader = 12;

// --- validation helpers -------------------------------------------------------------------

void require(Issues& issues, bool condition, const char* code, std::string path, std::string message) {
    if (!condition) {
        add_error(issues, code, std::move(path), std::move(message));
    }
}

std::string at(const char* list, std::size_t i, const char* field) {
    return std::string(list) + "[" + std::to_string(i) + "]." + field;
}

// --- binary entity codec ------------------------------------------------------------------

using detail::ByteReader;
using detail::ByteWriter;

void put(ByteWriter& w, const Decimal& d) {
    w.i64(d.units());
    w.u8(d.scale());
}
void put(ByteWriter& w, CurrencyCode c) { w.str(c.code()); }
void put(ByteWriter& w, const Money& m) {
    w.i64(m.minor_units());
    put(w, m.currency());
}
void put(ByteWriter& w, CountryCode c) { w.str(c.code()); }
void put(ByteWriter& w, const Date& d) {
    w.u32(static_cast<std::uint32_t>(d.year()));
    w.u8(static_cast<std::uint8_t>(d.month()));
    w.u8(static_cast<std::uint8_t>(d.day()));
}
void put(ByteWriter& w, const Quantity& q) {
    put(w, q.value);
    w.u8(static_cast<std::uint8_t>(q.unit));
}
template <typename Tag>
void put(ByteWriter& w, const Id<Tag>& id) {
    w.str(id.value());
}
void put(ByteWriter& w, const EmailAddress& e) { w.str(e.value()); }
void put(ByteWriter& w, const PostalAddress& a) {
    w.str(a.line1);
    w.str(a.line2);
    w.str(a.city);
    w.str(a.region);
    w.str(a.postal_code);
    put(w, a.country);
}
template <typename T>
void put_optional(ByteWriter& w, const std::optional<T>& v) {
    w.u8(v ? 1 : 0);
    if (v) {
        put(w, *v);
    }
}

void put_entity(ByteWriter& w, const Customer& c) {
    put(w, c.id);
    w.str(c.name);
    w.u8(static_cast<std::uint8_t>(c.kind));
    put_optional(w, c.address);
    put_optional(w, c.email);
    put_optional(w, c.currency);
    w.u8(c.blocked ? 1 : 0);
}
void put_entity(ByteWriter& w, const SalesOrder& o) {
    put(w, o.id);
    w.str(o.order_number);
    put(w, o.customer);
    put(w, o.order_date);
    w.u8(static_cast<std::uint8_t>(o.status));
    put(w, o.currency);
    w.u32(static_cast<std::uint32_t>(o.lines.size()));
    for (const OrderLine& l : o.lines) {
        w.u32(l.line_number);
        put(w, l.product);
        w.str(l.description);
        put(w, l.quantity);
        put(w, l.unit_price);
        put(w, l.net_amount);
    }
}
void put_entity(ByteWriter& w, const Worker& k) {
    put(w, k.id);
    w.str(k.employee_number);
    w.str(k.given_name);
    w.str(k.family_name);
    put_optional(w, k.work_email);
    put(w, k.hire_date);
    put_optional(w, k.termination_date);
    w.u8(static_cast<std::uint8_t>(k.status));
    w.str(k.job_title);
    put(w, k.work_country);
    w.str(k.cost_center);
}
void put_entity(ByteWriter& w, const SupplierInvoice& v) {
    put(w, v.id);
    w.str(v.invoice_number);
    w.str(v.supplier_number);
    w.str(v.supplier_name);
    w.str(v.business_unit);
    put(w, v.invoice_date);
    put(w, v.total);
    w.str(v.description);
    w.u32(static_cast<std::uint32_t>(v.lines.size()));
    for (const InvoiceLine& l : v.lines) {
        w.u32(l.line_number);
        w.str(l.description);
        put(w, l.amount);
        w.str(l.distribution_account);
    }
}

bool get(ByteReader& r, Decimal& out) {
    const std::int64_t units = r.i64();
    const std::uint8_t scale = r.u8();
    const std::optional<Decimal> d = Decimal::of(units, scale);
    if (!r.ok() || !d) {
        return false;
    }
    out = *d;
    return true;
}
bool get(ByteReader& r, CurrencyCode& out) {
    const std::string code = r.str();
    if (code == "XXX") {
        out = CurrencyCode{};
        return r.ok();
    }
    const std::optional<CurrencyCode> c = CurrencyCode::parse(code);
    if (!c) {
        return false;
    }
    out = *c;
    return r.ok();
}
bool get(ByteReader& r, Money& out) {
    const std::int64_t minor = r.i64();
    CurrencyCode c;
    if (!get(r, c)) {
        return false;
    }
    out = Money::of_minor(minor, c);
    return r.ok();
}
bool get(ByteReader& r, CountryCode& out) {
    const std::string code = r.str();
    if (code == "ZZ") {
        out = CountryCode{};
        return r.ok();
    }
    const std::optional<CountryCode> c = CountryCode::parse(code);
    if (!c || code != c->code()) {
        return false;
    }
    out = *c;
    return r.ok();
}
bool get(ByteReader& r, Date& out) {
    const auto year = static_cast<std::int32_t>(r.u32());
    const unsigned month = r.u8();
    const unsigned day = r.u8();
    const std::optional<Date> d = Date::make(year, month, day);
    if (!r.ok() || !d) {
        return false;
    }
    out = *d;
    return true;
}
bool get(ByteReader& r, Quantity& out) {
    if (!get(r, out.value)) {
        return false;
    }
    const std::uint8_t unit = r.u8();
    if (unit > kMaxUnitOfMeasure) {
        return false;
    }
    out.unit = static_cast<UnitOfMeasure>(unit);
    return r.ok();
}
template <typename Tag>
bool get(ByteReader& r, Id<Tag>& out) {
    const std::string v = r.str();
    if (v.empty()) {
        out = Id<Tag>{};
        return r.ok();
    }
    const std::optional<Id<Tag>> id = Id<Tag>::make(v);
    if (!id) {
        return false;
    }
    out = *id;
    return r.ok();
}
bool get(ByteReader& r, EmailAddress& out) {
    const std::optional<EmailAddress> e = EmailAddress::parse(r.str());
    if (!r.ok() || !e) {
        return false;
    }
    out = *e;
    return true;
}
bool get(ByteReader& r, PostalAddress& a) {
    a.line1 = r.str();
    a.line2 = r.str();
    a.city = r.str();
    a.region = r.str();
    a.postal_code = r.str();
    return get(r, a.country);
}
template <typename T>
bool get_optional(ByteReader& r, std::optional<T>& out) {
    const std::uint8_t present = r.u8();
    if (present > 1 || !r.ok()) {
        return false;
    }
    if (present == 0) {
        out.reset();
        return true;
    }
    T value{};
    if (!get(r, value)) {
        return false;
    }
    out = std::move(value);
    return true;
}
bool get_enum(ByteReader& r, std::uint8_t max, std::uint8_t& out) {
    out = r.u8();
    return r.ok() && out <= max;
}
/// Collections cannot claim more elements than there are bytes left.
bool get_count(ByteReader& r, std::uint32_t& out) {
    out = r.u32();
    return r.ok() && out <= r.remaining();
}

bool get_entity(ByteReader& r, Customer& c) {
    std::uint8_t kind = 0;
    std::uint8_t blocked = 0;
    if (!get(r, c.id)) {
        return false;
    }
    c.name = r.str();
    if (!get_enum(r, 1, kind) || !get_optional(r, c.address) || !get_optional(r, c.email) ||
        !get_optional(r, c.currency) || !get_enum(r, 1, blocked)) {
        return false;
    }
    c.kind = static_cast<PartyKind>(kind);
    c.blocked = blocked == 1;
    return true;
}
bool get_entity(ByteReader& r, SalesOrder& o) {
    std::uint8_t status = 0;
    std::uint32_t n = 0;
    if (!get(r, o.id)) {
        return false;
    }
    o.order_number = r.str();
    if (!get(r, o.customer) || !get(r, o.order_date) || !get_enum(r, 3, status) || !get(r, o.currency) ||
        !get_count(r, n)) {
        return false;
    }
    o.status = static_cast<OrderStatus>(status);
    o.lines.resize(n);
    for (OrderLine& l : o.lines) {
        l.line_number = r.u32();
        if (!get(r, l.product)) {
            return false;
        }
        l.description = r.str();
        if (!get(r, l.quantity) || !get(r, l.unit_price) || !get(r, l.net_amount)) {
            return false;
        }
    }
    return true;
}
bool get_entity(ByteReader& r, Worker& k) {
    std::uint8_t status = 0;
    if (!get(r, k.id)) {
        return false;
    }
    k.employee_number = r.str();
    k.given_name = r.str();
    k.family_name = r.str();
    if (!get_optional(r, k.work_email) || !get(r, k.hire_date) || !get_optional(r, k.termination_date) ||
        !get_enum(r, 2, status)) {
        return false;
    }
    k.status = static_cast<EmploymentStatus>(status);
    k.job_title = r.str();
    if (!get(r, k.work_country)) {
        return false;
    }
    k.cost_center = r.str();
    return r.ok();
}
bool get_entity(ByteReader& r, SupplierInvoice& v) {
    std::uint32_t n = 0;
    if (!get(r, v.id)) {
        return false;
    }
    v.invoice_number = r.str();
    v.supplier_number = r.str();
    v.supplier_name = r.str();
    v.business_unit = r.str();
    if (!get(r, v.invoice_date) || !get(r, v.total)) {
        return false;
    }
    v.description = r.str();
    if (!get_count(r, n)) {
        return false;
    }
    v.lines.resize(n);
    for (InvoiceLine& l : v.lines) {
        l.line_number = r.u32();
        l.description = r.str();
        if (!get(r, l.amount)) {
            return false;
        }
        l.distribution_account = r.str();
    }
    return r.ok();
}

// --- JSON rendering -----------------------------------------------------------------------

json::Value money_json(const Money& m) {
    return json::Value::object()
        .set("amount", json::Value::string(m.amount().to_string()))
        .set("currency", json::Value::string(m.currency().code()));
}

json::Value entity_json(const Customer& c) {
    json::Value v = json::Value::object();
    v.set("id", json::Value::string(c.id.value()))
        .set("name", json::Value::string(c.name))
        .set("kind", json::Value::string(c.kind == PartyKind::person ? "person" : "organization"))
        .set("blocked", json::Value::boolean(c.blocked));
    if (c.address) {
        v.set("address", json::Value::object()
                             .set("line1", json::Value::string(c.address->line1))
                             .set("line2", json::Value::string(c.address->line2))
                             .set("city", json::Value::string(c.address->city))
                             .set("region", json::Value::string(c.address->region))
                             .set("postal_code", json::Value::string(c.address->postal_code))
                             .set("country", json::Value::string(c.address->country.code())));
    }
    if (c.email) {
        v.set("email", json::Value::string(c.email->value()));
    }
    if (c.currency) {
        v.set("currency", json::Value::string(c.currency->code()));
    }
    return v;
}

json::Value entity_json(const SalesOrder& o) {
    json::Value lines = json::Value::array();
    for (const OrderLine& l : o.lines) {
        lines.push(json::Value::object()
                       .set("line_number", json::Value::integer(l.line_number))
                       .set("product", json::Value::string(l.product.value()))
                       .set("description", json::Value::string(l.description))
                       .set("quantity", json::Value::object()
                                            .set("value", json::Value::string(l.quantity.value.to_string()))
                                            .set("unit", json::Value::string(rec20_code(l.quantity.unit))))
                       .set("unit_price", money_json(l.unit_price))
                       .set("net_amount", money_json(l.net_amount)));
    }
    json::Value v = json::Value::object();
    v.set("id", json::Value::string(o.id.value()))
        .set("order_number", json::Value::string(o.order_number))
        .set("customer", json::Value::string(o.customer.value()))
        .set("order_date", json::Value::string(o.order_date.iso()))
        .set("status", json::Value::string(to_string(o.status)))
        .set("currency", json::Value::string(o.currency.code()));
    if (const std::optional<Money> total = o.total()) {
        v.set("total", money_json(*total));
    }
    v.set("lines", std::move(lines));
    return v;
}

json::Value entity_json(const Worker& k) {
    json::Value v = json::Value::object();
    v.set("id", json::Value::string(k.id.value()))
        .set("employee_number", json::Value::string(k.employee_number))
        .set("given_name", json::Value::string(k.given_name))
        .set("family_name", json::Value::string(k.family_name))
        .set("hire_date", json::Value::string(k.hire_date.iso()))
        .set("status", json::Value::string(to_string(k.status)))
        .set("job_title", json::Value::string(k.job_title))
        .set("work_country", json::Value::string(k.work_country.code()))
        .set("cost_center", json::Value::string(k.cost_center));
    if (k.work_email) {
        v.set("work_email", json::Value::string(k.work_email->value()));
    }
    if (k.termination_date) {
        v.set("termination_date", json::Value::string(k.termination_date->iso()));
    }
    return v;
}

json::Value entity_json(const SupplierInvoice& inv) {
    json::Value lines = json::Value::array();
    for (const InvoiceLine& l : inv.lines) {
        lines.push(json::Value::object()
                       .set("line_number", json::Value::integer(l.line_number))
                       .set("description", json::Value::string(l.description))
                       .set("amount", money_json(l.amount))
                       .set("distribution_account", json::Value::string(l.distribution_account)));
    }
    return json::Value::object()
        .set("id", json::Value::string(inv.id.value()))
        .set("invoice_number", json::Value::string(inv.invoice_number))
        .set("supplier_number", json::Value::string(inv.supplier_number))
        .set("supplier_name", json::Value::string(inv.supplier_name))
        .set("business_unit", json::Value::string(inv.business_unit))
        .set("invoice_date", json::Value::string(inv.invoice_date.iso()))
        .set("total", money_json(inv.total))
        .set("description", json::Value::string(inv.description))
        .set("lines", std::move(lines));
}

}  // namespace

// --- Names --------------------------------------------------------------------------------

std::string_view to_string(SourceSystem system) noexcept {
    switch (system) {
        case SourceSystem::blackbox: return "blackbox";
        case SourceSystem::sap_s4hana: return "sap_s4hana";
        case SourceSystem::oracle_fusion: return "oracle_fusion";
        case SourceSystem::workday: return "workday";
        case SourceSystem::salesforce: return "salesforce";
    }
    return "unknown";
}

std::string_view to_string(OrderStatus status) noexcept {
    switch (status) {
        case OrderStatus::draft: return "draft";
        case OrderStatus::open: return "open";
        case OrderStatus::fulfilled: return "fulfilled";
        case OrderStatus::cancelled: return "cancelled";
    }
    return "unknown";
}

std::string_view to_string(EmploymentStatus status) noexcept {
    switch (status) {
        case EmploymentStatus::active: return "active";
        case EmploymentStatus::on_leave: return "on_leave";
        case EmploymentStatus::terminated: return "terminated";
    }
    return "unknown";
}

std::string_view to_string(EntityType type) noexcept {
    switch (type) {
        case EntityType::customer: return "customer";
        case EntityType::sales_order: return "sales_order";
        case EntityType::worker: return "worker";
        case EntityType::supplier_invoice: return "supplier_invoice";
    }
    return "unknown";
}

EntityType entity_type(const Entity& entity) noexcept {
    return static_cast<EntityType>(entity.index() + 1);
}

const std::string& entity_id(const Entity& entity) noexcept {
    return std::visit([](const auto& e) -> const std::string& { return e.id.value(); }, entity);
}

std::optional<Money> SalesOrder::total() const noexcept {
    Money sum = Money::of_minor(0, currency);
    for (const OrderLine& l : lines) {
        const std::optional<Money> next = sum.plus(l.net_amount);
        if (!next) {
            return std::nullopt;
        }
        sum = *next;
    }
    return sum;
}

// --- Validation ---------------------------------------------------------------------------

Issues validate(const Customer& c) {
    Issues issues;
    require(issues, !c.id.empty(), "missing_id", "id", "a customer needs a canonical id");
    require(issues, !c.name.empty(), "missing_name", "name", "a customer needs a name");
    if (c.address) {
        require(issues, !c.address->country.is_unknown(), "missing_country", "address.country",
                "an address needs a country");
    }
    if (c.currency) {
        require(issues, !c.currency->is_none(), "invalid_currency", "currency", "XXX is not a billing currency");
    }
    return issues;
}

Issues validate(const SalesOrder& o) {
    Issues issues;
    require(issues, !o.id.empty(), "missing_id", "id", "an order needs a canonical id");
    require(issues, !o.order_number.empty(), "missing_order_number", "order_number", "an order needs a number");
    require(issues, !o.customer.empty(), "missing_customer", "customer", "an order needs a customer");
    require(issues, !o.currency.is_none(), "invalid_currency", "currency", "an order needs a currency");
    require(issues, !o.lines.empty(), "no_lines", "lines", "an order needs at least one line");
    std::set<std::uint32_t> numbers;
    for (std::size_t i = 0; i < o.lines.size(); ++i) {
        const OrderLine& l = o.lines[i];
        require(issues, l.line_number > 0 && numbers.insert(l.line_number).second, "duplicate_line_number",
                at("lines", i, "line_number"), "line numbers must be positive and unique");
        require(issues, !l.product.empty(), "missing_product", at("lines", i, "product"), "a line needs a product");
        require(issues, l.quantity.value > Decimal{}, "invalid_quantity", at("lines", i, "quantity"),
                "a line quantity must be positive");
        require(issues, l.unit_price.currency() == o.currency && l.net_amount.currency() == o.currency,
                "currency_mismatch", at("lines", i, "net_amount"), "lines must be in the order currency");
        const std::optional<Decimal> extended = l.unit_price.amount().times(l.quantity.value);
        const std::optional<Money> expected =
            extended ? Money::of(*extended, o.currency) : std::optional<Money>{};
        require(issues, expected && *expected == l.net_amount, "net_amount_mismatch", at("lines", i, "net_amount"),
                "net amount " + l.net_amount.to_string() + " is not unit price " + l.unit_price.to_string() +
                    " x quantity " + l.quantity.value.to_string());
    }
    require(issues, o.total().has_value(), "total_overflow", "lines", "the order total cannot be represented");
    return issues;
}

Issues validate(const Worker& k) {
    Issues issues;
    require(issues, !k.id.empty(), "missing_id", "id", "a worker needs a canonical id");
    require(issues, !k.employee_number.empty(), "missing_employee_number", "employee_number",
            "a worker needs an employee number");
    require(issues, !k.given_name.empty() && !k.family_name.empty(), "missing_name", "family_name",
            "a worker needs a given and a family name");
    require(issues, !k.work_country.is_unknown(), "missing_country", "work_country", "a worker needs a work country");
    require(issues, (k.status == EmploymentStatus::terminated) == k.termination_date.has_value(),
            "termination_inconsistent", "termination_date",
            "a terminated worker needs a termination date, and only a terminated worker has one");
    if (k.termination_date) {
        require(issues, *k.termination_date >= k.hire_date, "termination_before_hire", "termination_date",
                "termination precedes hire");
    }
    return issues;
}

Issues validate(const SupplierInvoice& v) {
    Issues issues;
    require(issues, !v.id.empty(), "missing_id", "id", "an invoice needs a canonical id");
    require(issues, !v.invoice_number.empty(), "missing_invoice_number", "invoice_number",
            "an invoice needs a number");
    require(issues, !v.supplier_number.empty(), "missing_supplier", "supplier_number", "an invoice needs a supplier");
    require(issues, !v.total.currency().is_none(), "invalid_currency", "total", "an invoice needs a currency");
    require(issues, !v.lines.empty(), "no_lines", "lines", "an invoice needs at least one line");
    std::set<std::uint32_t> numbers;
    Money sum = Money::of_minor(0, v.total.currency());
    bool summable = true;
    for (std::size_t i = 0; i < v.lines.size(); ++i) {
        const InvoiceLine& l = v.lines[i];
        require(issues, l.line_number > 0 && numbers.insert(l.line_number).second, "duplicate_line_number",
                at("lines", i, "line_number"), "line numbers must be positive and unique");
        require(issues, l.amount.currency() == v.total.currency(), "currency_mismatch", at("lines", i, "amount"),
                "lines must be in the invoice currency");
        const std::optional<Money> next = sum.plus(l.amount);
        summable = summable && next.has_value();
        if (next) {
            sum = *next;
        }
    }
    require(issues, summable && sum == v.total, "total_mismatch", "total",
            "invoice total " + v.total.to_string() + " is not the sum of its lines " + sum.to_string());
    return issues;
}

Issues validate(const Entity& entity) {
    return std::visit([](const auto& e) { return validate(e); }, entity);
}

// --- Events -------------------------------------------------------------------------------

std::string Event::type() const {
    return "blackbox.cdm." + std::string(to_string(entity_type)) +
           (change == ChangeKind::upserted ? ".upserted" : ".deleted");
}

std::vector<std::byte> encode_event(const Event& e) {
    std::vector<std::byte> out(kEventHeader);
    ByteWriter w(out);
    w.u8(kEventVersion);
    w.u8(static_cast<std::uint8_t>(e.entity_type));
    w.u8(static_cast<std::uint8_t>(e.change));
    w.u8(e.entity ? 1 : 0);
    w.str(e.id);
    w.str(e.entity_id);
    w.u8(static_cast<std::uint8_t>(e.source.system));
    w.str(e.source.object);
    w.str(e.source.key);
    w.i64(e.occurred_at.unix_ms());
    if (e.entity) {
        std::visit([&](const auto& entity) { put_entity(w, entity); }, *e.entity);
    }
    const auto size = static_cast<std::uint32_t>(out.size());
    const std::uint32_t crc = wire::crc32c(std::span<const std::byte>(out).subspan(kEventHeader));
    const std::array<char, 4> magic{'B', 'B', 'X', 'E'};
    for (std::size_t i = 0; i < 4; ++i) {
        out[i] = static_cast<std::byte>(magic[i]);
        out[4 + i] = static_cast<std::byte>((size >> (8 * i)) & 0xFFu);
        out[8 + i] = static_cast<std::byte>((crc >> (8 * i)) & 0xFFu);
    }
    return out;
}

std::string compute_event_id(const Event& event) {
    Event anonymous = event;
    anonymous.id.clear();
    const std::vector<std::byte> bytes = encode_event(anonymous);
    return saga::to_hex(saga::sha256(bytes));
}

Event make_upsert_event(Entity entity, SourceRef source, Timestamp occurred_at) {
    Event e;
    e.entity_type = entity_type(entity);
    e.change = ChangeKind::upserted;
    e.entity_id = entity_id(entity);
    e.source = std::move(source);
    e.occurred_at = occurred_at;
    e.entity = std::move(entity);
    e.id = compute_event_id(e);
    return e;
}

Event make_delete_event(EntityType type, std::string id, SourceRef source, Timestamp occurred_at) {
    Event e;
    e.entity_type = type;
    e.change = ChangeKind::deleted;
    e.entity_id = std::move(id);
    e.source = std::move(source);
    e.occurred_at = occurred_at;
    e.id = compute_event_id(e);
    return e;
}

std::error_code decode_event(std::span<const std::byte> bytes, Event& out) {
    const std::error_code corrupt = AdapterErrc::corrupt_event;
    if (bytes.size() < kEventHeader || bytes[0] != std::byte{'B'} || bytes[1] != std::byte{'B'} ||
        bytes[2] != std::byte{'X'} || bytes[3] != std::byte{'E'}) {
        return corrupt;
    }
    ByteReader header(bytes.subspan(4, 8));
    const std::uint32_t size = header.u32();
    const std::uint32_t crc = header.u32();
    if (size != bytes.size() || wire::crc32c(bytes.subspan(kEventHeader)) != crc) {
        return corrupt;
    }
    ByteReader r(bytes.subspan(kEventHeader));
    Event e;
    std::uint8_t type = 0;
    std::uint8_t change = 0;
    std::uint8_t has_entity = 0;
    std::uint8_t system = 0;
    if (r.u8() != kEventVersion || !get_enum(r, kMaxEntityType, type) || type == 0 || !get_enum(r, 2, change) ||
        change == 0 || !get_enum(r, 1, has_entity)) {
        return corrupt;
    }
    e.entity_type = static_cast<EntityType>(type);
    e.change = static_cast<ChangeKind>(change);
    e.id = r.str();
    e.entity_id = r.str();
    if (!get_enum(r, kMaxSourceSystem, system)) {
        return corrupt;
    }
    e.source.system = static_cast<SourceSystem>(system);
    e.source.object = r.str();
    e.source.key = r.str();
    e.occurred_at = Timestamp::from_unix_ms(r.i64());
    if (!r.ok() || (has_entity == 1) != (e.change == ChangeKind::upserted)) {
        return corrupt;
    }
    if (has_entity == 1) {
        const auto read = [&](auto entity) {
            const bool ok = get_entity(r, entity);
            e.entity = std::move(entity);
            return ok;
        };
        bool ok = false;
        switch (e.entity_type) {
            case EntityType::customer: ok = read(Customer{}); break;
            case EntityType::sales_order: ok = read(SalesOrder{}); break;
            case EntityType::worker: ok = read(Worker{}); break;
            case EntityType::supplier_invoice: ok = read(SupplierInvoice{}); break;
        }
        if (!ok || entity_id(*e.entity) != e.entity_id) {
            return corrupt;
        }
    }
    if (!r.ok() || !r.at_end() || compute_event_id(e) != e.id) {
        return corrupt;
    }
    out = std::move(e);
    return {};
}

std::string to_cloudevent_json(const Event& e) {
    json::Value v = json::Value::object();
    v.set("specversion", json::Value::string("1.0"))
        .set("id", json::Value::string(e.id))
        .set("type", json::Value::string(e.type()))
        .set("source", json::Value::string(std::string(to_string(e.source.system)) + "/" + e.source.object))
        .set("subject", json::Value::string(e.entity_id))
        .set("time", json::Value::string(e.occurred_at.iso()))
        .set("datacontenttype", json::Value::string("application/json"))
        .set("blackboxsourcekey", json::Value::string(e.source.key));
    if (e.entity) {
        v.set("data", std::visit([](const auto& entity) { return entity_json(entity); }, *e.entity));
    }
    return v.dump();
}

}  // namespace blackbox::adapters
