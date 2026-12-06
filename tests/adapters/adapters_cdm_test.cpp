// bb-adapters CDM: business invariants, the event envelope (binary codec, deterministic ids,
// tamper detection, CloudEvents JSON) and the identity map.

#include "blackbox/adapters/cdm.hpp"
#include "blackbox/adapters/identity.hpp"
#include "blackbox/contracts/document.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <random>

namespace blackbox::adapters {
namespace {

CurrencyCode cur(std::string_view c) { return *CurrencyCode::parse(c); }
Money money(std::string_view amount, std::string_view c) { return *Money::of(*Decimal::parse(amount), cur(c)); }

SalesOrder sample_order() {
    SalesOrder o;
    o.id = *SalesOrderId::make("so_1");
    o.order_number = "5000001";
    o.customer = *CustomerId::make("cus_1");
    o.order_date = *Date::make(2024, 1, 15);
    o.status = OrderStatus::open;
    o.currency = cur("EUR");
    o.lines.push_back(OrderLine{10, *ProductId::make("MAT-1"), "Widget", Quantity{*Decimal::parse("3"), UnitOfMeasure::each},
                                money("50.00", "EUR"), money("150.00", "EUR")});
    o.lines.push_back(OrderLine{20, *ProductId::make("MAT-2"), "Bolt", Quantity{*Decimal::parse("2.5"), UnitOfMeasure::kilogram},
                                money("4.10", "EUR"), money("10.25", "EUR")});
    return o;
}

Customer sample_customer() {
    Customer c;
    c.id = *CustomerId::make("cus_1");
    c.name = "ACME GmbH";
    c.address = PostalAddress{"Alexanderplatz 1", "", "Berlin", "BE", "10178", *CountryCode::parse("DE")};
    c.email = EmailAddress::parse("ap@acme.de");
    c.currency = cur("EUR");
    return c;
}

Worker sample_worker() {
    Worker w;
    w.id = *WorkerId::make("wkr_1");
    w.employee_number = "21001";
    w.given_name = "Logan";
    w.family_name = "McNeil";
    w.work_email = EmailAddress::parse("logan@example.com");
    w.hire_date = *Date::make(2020, 1, 15);
    w.job_title = "Engineer";
    w.work_country = *CountryCode::parse("US");
    w.cost_center = "CC100";
    return w;
}

SupplierInvoice sample_invoice() {
    SupplierInvoice v;
    v.id = *SupplierInvoiceId::make("inv_1");
    v.invoice_number = "INV-77";
    v.supplier_number = "1252";
    v.supplier_name = "Staffing Services";
    v.business_unit = "US1 Business Unit";
    v.invoice_date = *Date::make(2024, 3, 1);
    v.total = money("1000.50", "USD");
    v.lines = {InvoiceLine{1, "Consulting", money("1000.00", "USD"), "101.10.60100.000"},
               InvoiceLine{2, "Expenses", money("0.50", "USD"), "101.10.60200.000"}};
    return v;
}

bool has_code(const Issues& issues, std::string_view code) {
    return std::any_of(issues.begin(), issues.end(), [&](const Issue& i) { return i.code == code; });
}

TEST(CdmValidationTest, SamplesAreValid) {
    EXPECT_TRUE(validate(sample_order()).empty());
    EXPECT_TRUE(validate(sample_customer()).empty());
    EXPECT_TRUE(validate(sample_worker()).empty());
    EXPECT_TRUE(validate(sample_invoice()).empty());
    EXPECT_EQ(sample_order().total(), money("160.25", "EUR"));
}

TEST(CdmValidationTest, OrderInvariants) {
    SalesOrder o = sample_order();
    o.lines[0].net_amount = money("150.01", "EUR");
    EXPECT_TRUE(has_code(validate(o), "net_amount_mismatch"));
    o = sample_order();
    o.lines[1].unit_price = money("4.10", "USD");
    EXPECT_TRUE(has_code(validate(o), "currency_mismatch"));
    o = sample_order();
    o.lines[1].line_number = 10;
    EXPECT_TRUE(has_code(validate(o), "duplicate_line_number"));
    o = sample_order();
    o.lines.clear();
    EXPECT_TRUE(has_code(validate(o), "no_lines"));
    o = sample_order();
    o.lines[0].quantity.value = Decimal{};
    EXPECT_TRUE(has_code(validate(o), "invalid_quantity"));
    o = sample_order();
    o.currency = CurrencyCode{};
    EXPECT_TRUE(has_code(validate(o), "invalid_currency"));
}

TEST(CdmValidationTest, WorkerInvoiceAndCustomerInvariants) {
    Worker w = sample_worker();
    w.status = EmploymentStatus::terminated;
    EXPECT_TRUE(has_code(validate(w), "termination_inconsistent"));
    w.termination_date = *Date::make(2019, 1, 1);
    EXPECT_TRUE(has_code(validate(w), "termination_before_hire"));
    w.termination_date = *Date::make(2024, 1, 1);
    EXPECT_TRUE(validate(w).empty());
    SupplierInvoice v = sample_invoice();
    v.total = money("1000.00", "USD");
    EXPECT_TRUE(has_code(validate(v), "total_mismatch"));
    Customer c = sample_customer();
    c.address->country = CountryCode{};
    EXPECT_TRUE(has_code(validate(c), "missing_country"));
}

TEST(EventTest, BinaryRoundTripForEveryEntity) {
    const SourceRef src{SourceSystem::sap_s4hana, "A_SalesOrder", "5000001"};
    const Timestamp t = Timestamp::from_unix_ms(1'704'164'645'123);
    const std::vector<Event> events{
        make_upsert_event(sample_order(), src, t),
        make_upsert_event(sample_customer(), src, t),
        make_upsert_event(sample_worker(), src, t),
        make_upsert_event(sample_invoice(), src, t),
        make_delete_event(EntityType::customer, "cus_1", src, t),
    };
    for (const Event& e : events) {
        EXPECT_EQ(e.id.size(), 64u);
        EXPECT_EQ(e.id, compute_event_id(e));
        Event back;
        ASSERT_FALSE(decode_event(encode_event(e), back)) << e.type();
        EXPECT_EQ(back, e);
    }
    EXPECT_EQ(events[0].type(), "blackbox.cdm.sales_order.upserted");
    EXPECT_EQ(events[4].type(), "blackbox.cdm.customer.deleted");
}

TEST(EventTest, IdsAreDeterministicAndContentAddressed) {
    const SourceRef src{SourceSystem::salesforce, "Order", "8015g000000AbCdAAK"};
    const Timestamp t = Timestamp::from_unix_ms(1);
    const Event a = make_upsert_event(sample_order(), src, t);
    EXPECT_EQ(a.id, make_upsert_event(sample_order(), src, t).id);  // redelivery: same id
    SalesOrder changed = sample_order();
    changed.lines[0].description = "Widget v2";
    EXPECT_NE(a.id, make_upsert_event(changed, src, t).id);
    EXPECT_NE(a.id, make_upsert_event(sample_order(), src, Timestamp::from_unix_ms(2)).id);
    EXPECT_NE(a.id, make_upsert_event(sample_order(), SourceRef{SourceSystem::sap_s4hana, "Order", src.key}, t).id);
}

TEST(EventTest, EveryCorruptionIsDetected) {
    const Event e = make_upsert_event(sample_order(), SourceRef{SourceSystem::oracle_fusion, "x", "y"},
                                      Timestamp::from_unix_ms(5));
    const std::vector<std::byte> bytes = encode_event(e);
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        std::vector<std::byte> bad = bytes;
        bad[i] ^= std::byte{0x01};
        Event out;
        EXPECT_EQ(decode_event(bad, out), AdapterErrc::corrupt_event) << i;
    }
    for (std::size_t n = 0; n < bytes.size(); n += 7) {
        Event out;
        EXPECT_TRUE(decode_event(std::span(bytes).first(n), out)) << n;
    }
    // A consistent frame whose content no longer matches its id is refused too.
    Event forged = e;
    forged.id = std::string(64, 'a');
    Event out;
    EXPECT_EQ(decode_event(encode_event(forged), out), AdapterErrc::corrupt_event);
}

TEST(EventTest, CloudEventJsonIsValidAndComplete) {
    const Event e = make_upsert_event(sample_order(), SourceRef{SourceSystem::sap_s4hana, "ORDERS05", "5000001"},
                                      Timestamp::from_unix_ms(1'704'164'645'000));
    const contracts::DocumentResult doc = contracts::parse_json(to_cloudevent_json(e));
    ASSERT_TRUE(doc.root);
    const contracts::Node& j = *doc.root;
    EXPECT_EQ(j.find("specversion")->as_string(), "1.0");
    EXPECT_EQ(j.find("id")->as_string(), e.id);
    EXPECT_EQ(j.find("type")->as_string(), "blackbox.cdm.sales_order.upserted");
    EXPECT_EQ(j.find("source")->as_string(), "sap_s4hana/ORDERS05");
    EXPECT_EQ(j.find("subject")->as_string(), "so_1");
    EXPECT_EQ(j.find("time")->as_string(), "2024-01-02T03:04:05.000Z");
    const contracts::Node* data = j.find("data");
    ASSERT_NE(data, nullptr);
    EXPECT_EQ(data->find("total")->find("amount")->as_string(), "160.25");
    EXPECT_EQ(data->find("lines")->items()[1].find("quantity")->find("unit")->as_string(), "KGM");
    const Event d = make_delete_event(EntityType::worker, "wkr_9", SourceRef{SourceSystem::workday, "w", "9"}, {});
    EXPECT_EQ(contracts::parse_json(to_cloudevent_json(d)).root->find("data"), nullptr);
}

TEST(IdentityMapTest, ResolveMintsDeterministically) {
    IdentityMap a;
    IdentityMap b;
    const std::string id = a.resolve(EntityType::customer, SourceSystem::sap_s4hana, "1000123");
    EXPECT_TRUE(id.starts_with("cus_"));
    EXPECT_EQ(id.size(), 4u + 24u);
    EXPECT_EQ(id, b.resolve(EntityType::customer, SourceSystem::sap_s4hana, "1000123"));  // no coordination needed
    EXPECT_EQ(id, a.resolve(EntityType::customer, SourceSystem::sap_s4hana, "1000123"));
    EXPECT_NE(id, a.resolve(EntityType::customer, SourceSystem::salesforce, "1000123"));
    EXPECT_NE(id, a.resolve(EntityType::sales_order, SourceSystem::sap_s4hana, "1000123"));
    EXPECT_EQ(a.external_key(EntityType::customer, id, SourceSystem::sap_s4hana), "1000123");
    EXPECT_FALSE(a.external_key(EntityType::customer, id, SourceSystem::workday).has_value());
}

TEST(IdentityMapTest, LinkingIsOneToOnePerSystem) {
    IdentityMap ids;
    const std::string id = ids.resolve(EntityType::customer, SourceSystem::sap_s4hana, "1000123");
    ASSERT_FALSE(ids.link(EntityType::customer, id, SourceSystem::salesforce, "0015g00000ABCDeAAP"));
    EXPECT_EQ(ids.resolve(EntityType::customer, SourceSystem::salesforce, "0015g00000ABCDeAAP"), id);
    EXPECT_FALSE(ids.link(EntityType::customer, id, SourceSystem::salesforce, "0015g00000ABCDeAAP"));  // idempotent
    EXPECT_EQ(ids.link(EntityType::customer, id, SourceSystem::salesforce, "0015g00000XXXXXAAA"),
              AdapterErrc::identity_conflict);  // the record already has a Salesforce key
    EXPECT_EQ(ids.link(EntityType::customer, "cus_other", SourceSystem::sap_s4hana, "1000123"),
              AdapterErrc::identity_conflict);  // the key belongs to another record
    EXPECT_EQ(ids.link(EntityType::customer, "", SourceSystem::sap_s4hana, "1"), AdapterErrc::invalid_argument);
}

TEST(IdentityMapTest, SnapshotRoundTripsAndDetectsCorruption) {
    IdentityMap ids;
    std::mt19937_64 rng(9);
    for (int i = 0; i < 200; ++i) {
        const auto type = static_cast<EntityType>(1 + rng() % 4);
        const auto system = static_cast<SourceSystem>(1 + rng() % 4);
        ids.resolve(type, system, "k" + std::to_string(rng() % 150));
    }
    const std::vector<std::byte> bytes = ids.encode();
    IdentityMap back;
    ASSERT_FALSE(back.decode(bytes));
    EXPECT_EQ(back, ids);
    for (std::size_t i = 0; i < bytes.size(); i += 13) {
        std::vector<std::byte> bad = bytes;
        bad[i] ^= std::byte{0x10};
        IdentityMap target = back;
        EXPECT_EQ(target.decode(bad), AdapterErrc::corrupt_event) << i;
        EXPECT_EQ(target, back);  // unchanged on failure
    }
}

}  // namespace
}  // namespace blackbox::adapters
