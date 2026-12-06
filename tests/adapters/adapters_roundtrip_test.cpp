// Bi-directional property tests: for every vendor format, random CDM entities (within what
// that format can carry) are written outbound, read back inbound, and must come back equal —
// through the same identity map, so canonical ids survive the trip. Every resulting event
// must also survive the binary codec and render as valid CloudEvents JSON.
//
// The text pool deliberately includes XML/JSON/CSV metacharacters and non-ASCII text.

#include "blackbox/adapters/gateway.hpp"
#include "blackbox/adapters/oracle.hpp"
#include "blackbox/adapters/salesforce.hpp"
#include "blackbox/adapters/sap.hpp"
#include "blackbox/adapters/workday.hpp"
#include "blackbox/contracts/document.hpp"

#include <gtest/gtest.h>

#include <array>
#include <random>
#include <set>

namespace blackbox::adapters {
namespace {

constexpr int kSeeds = 120;
const Timestamp kNow = Timestamp::from_unix_ms(1'720'000'000'000);

std::string dump(const Issues& issues) {
    std::string s;
    for (const Issue& i : issues) {
        s += to_string(i) + "\n";
    }
    return s;
}

class Gen {
public:
    explicit Gen(std::uint64_t seed) : rng_(seed) {}

    std::uint64_t below(std::uint64_t n) { return rng_() % n; }
    bool coin() { return below(2) == 1; }

    std::string word() {
        static constexpr std::array<std::string_view, 16> kWords = {
            "Acme",   "Widget", "M\xC3\xBCller", "\xE6\x9D\xB1\xE4\xBA\xAC", "Fish&Chips", "<Tag>", "Quote\"d", "comma,sep",
            "O'Neil", "x",      "Zeta",          "100%",                     "a;b",        "Caf\xC3\xA9", "R&D",    "[x]"};
        return std::string(kWords[below(kWords.size())]);
    }
    std::string words(std::size_t max_words, std::size_t max_bytes) {
        for (;;) {
            std::string s = word();
            const std::size_t n = 1 + below(max_words);
            for (std::size_t i = 1; i < n; ++i) {
                s += " " + word();
            }
            if (s.size() <= max_bytes) {
                return s;
            }
        }
    }
    std::string digits(std::size_t n) {
        std::string s(1, static_cast<char>('1' + below(9)));
        while (s.size() < n) {
            s.push_back(static_cast<char>('0' + below(10)));
        }
        return s;
    }
    std::string sf_id() {
        static constexpr std::string_view kAlnum = "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ";
        std::string s = "a0X";
        while (s.size() < 15) {
            s.push_back(kAlnum[below(kAlnum.size())]);
        }
        return *salesforce::normalize_id(s);
    }
    CurrencyCode currency() {
        static constexpr std::array<std::string_view, 5> kCodes = {"USD", "EUR", "JPY", "BHD", "GBP"};
        return *CurrencyCode::parse(kCodes[below(kCodes.size())]);
    }
    CountryCode country() {
        static constexpr std::array<std::string_view, 6> kCodes = {"DE", "US", "JP", "BR", "GB", "IN"};
        return *CountryCode::parse(kCodes[below(kCodes.size())]);
    }
    Date date() { return Date::from_days(10'000 + static_cast<std::int64_t>(below(12'000))); }
    PostalAddress address(bool line2) {
        PostalAddress a;
        a.line1 = words(3, 40);
        a.line2 = line2 && coin() ? words(2, 30) : std::string();
        a.city = words(2, 30);
        a.region = coin() ? std::string("BY") : std::string();
        a.postal_code = digits(5);
        a.country = country();
        return a;
    }
    std::optional<EmailAddress> email() { return EmailAddress::parse("user" + digits(3) + "@Example.COM"); }

    /// Lines whose net amounts are exact: price = k * 10^s minor units, quantity = q / 10^s.
    std::vector<OrderLine> lines(CurrencyCode currency, bool sequential, bool each_only) {
        std::vector<OrderLine> out;
        const std::size_t n = 1 + below(4);
        std::set<std::uint32_t> used;
        for (std::size_t i = 0; i < n; ++i) {
            OrderLine l;
            if (sequential) {
                l.line_number = static_cast<std::uint32_t>(i + 1);
            } else {
                do {
                    l.line_number = static_cast<std::uint32_t>(10 * (1 + below(99)));
                } while (!used.insert(l.line_number).second);
            }
            l.product = *ProductId::make("MAT-" + digits(4));
            l.description = coin() ? words(3, 40) : std::string();
            const auto scale = static_cast<std::uint8_t>(below(4));
            std::int64_t pow = 1;
            for (std::uint8_t s = 0; s < scale; ++s) {
                pow *= 10;
            }
            l.quantity.value = *Decimal::of(static_cast<std::int64_t>(1 + below(5'000)), scale);
            l.quantity.unit = each_only ? UnitOfMeasure::each : static_cast<UnitOfMeasure>(below(kMaxUnitOfMeasure + 1));
            const std::int64_t k = static_cast<std::int64_t>(1 + below(200'000));
            l.unit_price = Money::of_minor(k * pow, currency);
            l.net_amount = *Money::of(*l.unit_price.amount().times(l.quantity.value), currency);
            out.push_back(std::move(l));
        }
        return out;
    }

private:
    std::mt19937_64 rng_;
};

/// The event must survive the binary codec and render valid CloudEvents JSON.
void check_event(const Event& e) {
    Event back;
    ASSERT_FALSE(decode_event(encode_event(e), back));
    EXPECT_EQ(back, e);
    EXPECT_TRUE(contracts::parse_json(to_cloudevent_json(e)).root.has_value());
}

template <typename T>
void expect_round_trip(const T& original, const Translated<std::string>& out, const Inbound& in) {
    ASSERT_TRUE(out.ok()) << dump(out.issues);
    ASSERT_TRUE(in.ok()) << dump(in.issues) << *out.value;
    ASSERT_EQ(in.events.size(), 1u);
    EXPECT_EQ(std::get<T>(*in.events[0].entity), original) << *out.value;
    check_event(in.events[0]);
}

Customer customer_with_id(IdentityMap& ids, SourceSystem system, const std::string& key) {
    Customer c;
    c.id = *CustomerId::make(ids.resolve(EntityType::customer, system, key));
    return c;
}

TEST(AdapterRoundTripTest, SapBusinessPartnerOData) {
    for (int seed = 0; seed < kSeeds; ++seed) {
        Gen g(static_cast<std::uint64_t>(seed));
        IdentityMap ids;
        Customer c = customer_with_id(ids, SourceSystem::sap_s4hana, g.digits(7));
        c.kind = g.coin() ? PartyKind::person : PartyKind::organization;
        c.name = c.kind == PartyKind::person ? g.word() + " " + g.words(2, 30) : g.words(6, 60);
        if (g.coin()) {
            c.address = g.address(true);
            if (g.coin()) {
                c.email = g.email();
            }
        }
        c.blocked = g.coin();
        const Translated<std::string> out = sap::business_partner_to_odata(c, ids);
        expect_round_trip(c, out, sap::business_partners_from_odata(out.value.value_or(""), ids, kNow));
    }
}

TEST(AdapterRoundTripTest, SapDebmasIdoc) {
    for (int seed = 0; seed < kSeeds; ++seed) {
        Gen g(static_cast<std::uint64_t>(seed));
        IdentityMap ids;
        Customer c = customer_with_id(ids, SourceSystem::sap_s4hana, g.digits(7));
        c.kind = g.coin() ? PartyKind::person : PartyKind::organization;
        c.name = g.words(4, 50);
        c.address = g.address(false);
        c.blocked = g.coin();
        sap::IdocControl control;
        control.docnum = g.digits(8);
        control.created = kNow;
        const Translated<std::string> out = sap::customer_to_debmas(c, ids, control);
        expect_round_trip(c, out, sap::from_idoc(out.value.value_or(""), ids));
    }
}

SalesOrder order_for(Gen& g, IdentityMap& ids, SourceSystem system, std::string order_key, std::string customer_key,
                     bool sequential, bool each_only) {
    SalesOrder o;
    o.id = *SalesOrderId::make(ids.resolve(EntityType::sales_order, system, order_key));
    o.customer = *CustomerId::make(ids.resolve(EntityType::customer, system, customer_key));
    o.order_number = std::move(order_key);
    o.order_date = g.date();
    o.currency = g.currency();
    o.lines = g.lines(o.currency, sequential, each_only);
    return o;
}

TEST(AdapterRoundTripTest, SapSalesOrderODataAndOrders05) {
    for (int seed = 0; seed < kSeeds; ++seed) {
        Gen g(static_cast<std::uint64_t>(seed));
        IdentityMap ids;
        SalesOrder o = order_for(g, ids, SourceSystem::sap_s4hana, g.digits(7), g.digits(7), false, false);
        constexpr std::array<OrderStatus, 3> kOdata = {OrderStatus::open, OrderStatus::fulfilled, OrderStatus::cancelled};
        o.status = kOdata[g.below(3)];
        const Translated<std::string> odata = sap::sales_order_to_odata(o, ids);
        expect_round_trip(o, odata, sap::sales_orders_from_odata(odata.value.value_or(""), ids, kNow));

        o.status = g.coin() ? OrderStatus::open : OrderStatus::cancelled;
        sap::IdocControl control;
        control.docnum = g.digits(10);
        control.created = kNow;
        const Translated<std::string> idoc = sap::sales_order_to_orders05(o, ids, control);
        expect_round_trip(o, idoc, sap::from_idoc(idoc.value.value_or(""), ids));
    }
}

TEST(AdapterRoundTripTest, OracleAccountsAndSalesOrders) {
    for (int seed = 0; seed < kSeeds; ++seed) {
        Gen g(static_cast<std::uint64_t>(seed));
        IdentityMap ids;
        Customer c = customer_with_id(ids, SourceSystem::oracle_fusion, "CDRM_" + g.digits(5));
        c.name = g.words(5, 100);
        if (g.coin()) {
            c.address = g.address(true);
        }
        if (g.coin()) {
            c.email = g.email();
        }
        if (g.coin()) {
            c.currency = g.currency();
        }
        c.blocked = g.coin();
        const Translated<std::string> account = oracle::account_to_rest(c, ids);
        expect_round_trip(c, account, oracle::accounts_from_rest(account.value.value_or(""), ids, kNow));

        SalesOrder o = order_for(g, ids, SourceSystem::oracle_fusion, g.digits(6), "CDRM_" + g.digits(5), false, false);
        o.status = static_cast<OrderStatus>(g.below(4));
        const Translated<std::string> order = oracle::sales_order_to_rest(o, ids);
        expect_round_trip(o, order, oracle::sales_orders_from_rest(order.value.value_or(""), ids, kNow));
    }
}

TEST(AdapterRoundTripTest, OracleFbdiInvoices) {
    for (int seed = 0; seed < kSeeds; ++seed) {
        Gen g(static_cast<std::uint64_t>(seed));
        IdentityMap ids;
        std::vector<SupplierInvoice> invoices(1 + g.below(3));
        for (std::size_t i = 0; i < invoices.size(); ++i) {
            SupplierInvoice& v = invoices[i];
            v.supplier_number = g.digits(4);
            v.invoice_number = "INV-" + std::to_string(i) + "-" + g.digits(5);
            v.id = *SupplierInvoiceId::make(ids.resolve(EntityType::supplier_invoice, SourceSystem::oracle_fusion,
                                                        v.supplier_number + ":" + v.invoice_number));
            v.supplier_name = g.words(3, 60);
            v.business_unit = g.words(2, 40);
            v.description = g.coin() ? g.words(4, 80) : std::string();
            v.invoice_date = g.date();
            const CurrencyCode currency = g.currency();
            v.total = Money::of_minor(0, currency);
            const std::size_t n = 1 + g.below(4);
            for (std::size_t l = 0; l < n; ++l) {
                InvoiceLine line{static_cast<std::uint32_t>(l + 1), g.words(3, 50),
                                 Money::of_minor(static_cast<std::int64_t>(g.below(10'000'000)), currency),
                                 "101.10." + g.digits(5) + ".000"};
                v.total = *v.total.plus(line.amount);
                v.lines.push_back(std::move(line));
            }
        }
        const Translated<oracle::FbdiApInvoices> out = oracle::ap_invoices_to_fbdi(invoices);
        ASSERT_TRUE(out.ok()) << dump(out.issues);
        const Inbound in = oracle::ap_invoices_from_fbdi(*out.value, ids, kNow);
        ASSERT_TRUE(in.ok()) << dump(in.issues) << out.value->invoices_csv << out.value->lines_csv;
        ASSERT_EQ(in.events.size(), invoices.size());
        for (std::size_t i = 0; i < invoices.size(); ++i) {
            EXPECT_EQ(std::get<SupplierInvoice>(*in.events[i].entity), invoices[i]);
            check_event(in.events[i]);
        }
    }
}

TEST(AdapterRoundTripTest, WorkdayWorkers) {
    for (int seed = 0; seed < kSeeds; ++seed) {
        Gen g(static_cast<std::uint64_t>(seed));
        IdentityMap ids;
        Worker w;
        w.employee_number = g.digits(5);
        w.id = *WorkerId::make(ids.resolve(EntityType::worker, SourceSystem::workday, w.employee_number));
        w.given_name = g.words(2, 30);
        w.family_name = g.words(2, 30);
        if (g.coin()) {
            w.work_email = g.email();
        }
        w.hire_date = g.date();
        w.status = static_cast<EmploymentStatus>(g.below(3));
        if (w.status == EmploymentStatus::terminated) {
            w.termination_date = Date::from_days(w.hire_date.days_since_epoch() + static_cast<std::int64_t>(g.below(3'000)));
        }
        w.job_title = g.coin() ? g.words(4, 60) : std::string();
        w.work_country = g.country();
        w.cost_center = g.coin() ? "CC-" + g.digits(5) : std::string();
        const Translated<std::string> out = workday::worker_to_get_workers(w, ids);
        expect_round_trip(w, out, workday::workers_from_get_workers(out.value.value_or(""), ids, kNow));
    }
}

TEST(AdapterRoundTripTest, SalesforceAccountsAndOrders) {
    salesforce::Options options;
    options.person_account_record_type_id = "0125g000000PERSAA4";
    for (int seed = 0; seed < kSeeds; ++seed) {
        Gen g(static_cast<std::uint64_t>(seed));
        IdentityMap ids;
        Customer c = customer_with_id(ids, SourceSystem::salesforce, g.sf_id());
        c.kind = g.coin() ? PartyKind::person : PartyKind::organization;
        if (c.kind == PartyKind::person) {
            c.name = g.word() + " " + g.words(2, 30);
            if (g.coin()) {
                c.email = g.email();
            }
        } else {
            c.name = g.words(5, 80);
        }
        if (g.coin()) {
            c.address = g.address(true);
        }
        if (g.coin()) {
            c.currency = g.currency();
        }
        const Translated<std::string> account = salesforce::account_to_sobject(c, ids, options);
        expect_round_trip(c, account, salesforce::from_sobjects(account.value.value_or(""), ids, kNow, options));

        const std::string account_key = *ids.external_key(EntityType::customer, c.id.value(), SourceSystem::salesforce);
        SalesOrder o = order_for(g, ids, SourceSystem::salesforce, g.sf_id(), account_key, true, true);
        o.order_number = g.digits(8);
        o.status = static_cast<OrderStatus>(g.below(4));
        const Translated<std::string> order = salesforce::order_to_sobject_tree(o, ids, options);
        expect_round_trip(o, order, salesforce::from_sobjects(order.value.value_or(""), ids, kNow, options));
    }
}

TEST(AdapterRoundTripTest, CrossSystemCustomerKeepsItsCanonicalIdentity) {
    // One customer, linked in all three CRM/ERP systems, rendered to each and read back:
    // every system's payload resolves to the same canonical id and the same entity.
    for (int seed = 0; seed < 40; ++seed) {
        Gen g(static_cast<std::uint64_t>(seed));
        IdentityMap ids;
        Customer c = customer_with_id(ids, SourceSystem::sap_s4hana, g.digits(7));
        ASSERT_FALSE(ids.link(EntityType::customer, c.id.value(), SourceSystem::oracle_fusion, "CDRM_" + g.digits(5)));
        ASSERT_FALSE(ids.link(EntityType::customer, c.id.value(), SourceSystem::salesforce, g.sf_id()));
        c.name = g.words(3, 40);
        c.address = g.address(false);
        AdapterGateway gateway(ids);
        const Event event = make_upsert_event(c, SourceRef{SourceSystem::blackbox, "Customer", c.id.value()}, kNow);
        for (const PayloadFormat format : {PayloadFormat::sap_odata_business_partner, PayloadFormat::oracle_rest_account,
                                           PayloadFormat::salesforce_sobject}) {
            const Translated<OutboundPayload> out = gateway.render(event, format);
            ASSERT_TRUE(out.ok()) << to_string(format) << dump(out.issues);
            const Inbound in = gateway.ingest({format, out.value->body, {}, kNow});
            ASSERT_TRUE(in.ok()) << to_string(format) << dump(in.issues);
            ASSERT_EQ(in.events.size(), 1u);
            EXPECT_EQ(in.events[0].entity_id, c.id.value()) << to_string(format);
            EXPECT_EQ(std::get<Customer>(*in.events[0].entity), c) << to_string(format);
            EXPECT_EQ(in.events[0].source.system, system_of(format));
        }
        EXPECT_EQ(ids.size(), 3u);  // nothing new was minted
    }
}

}  // namespace
}  // namespace blackbox::adapters
