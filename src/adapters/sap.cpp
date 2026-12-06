#include "blackbox/adapters/sap.hpp"

#include "read.hpp"

#include <array>
#include <cstdio>

namespace blackbox::adapters::sap {

namespace {

using detail::CodeMap;
using detail::JsonFields;
using detail::Need;
using detail::Node;
using detail::XmlFields;

using UnitEntry = std::pair<std::string_view, UnitOfMeasure>;

// OData: SAP commercial units (English external form first; internal ST/KAR accepted).
constexpr std::array<UnitEntry, 13> kCommercialUnits = {{
    {"PC", UnitOfMeasure::each},
    {"ST", UnitOfMeasure::each},
    {"EA", UnitOfMeasure::each},
    {"KG", UnitOfMeasure::kilogram},
    {"G", UnitOfMeasure::gram},
    {"L", UnitOfMeasure::litre},
    {"M", UnitOfMeasure::metre},
    {"H", UnitOfMeasure::hour},
    {"HR", UnitOfMeasure::hour},
    {"BOX", UnitOfMeasure::box},
    {"KAR", UnitOfMeasure::box},
    {"CAR", UnitOfMeasure::box},
    {"PAL", UnitOfMeasure::pallet},
}};
// IDoc: ISO units (MENEE).
constexpr std::array<UnitEntry, 13> kIsoUnits = {{
    {"PCE", UnitOfMeasure::each},
    {"EA", UnitOfMeasure::each},
    {"C62", UnitOfMeasure::each},
    {"KGM", UnitOfMeasure::kilogram},
    {"GRM", UnitOfMeasure::gram},
    {"LTR", UnitOfMeasure::litre},
    {"MTR", UnitOfMeasure::metre},
    {"HUR", UnitOfMeasure::hour},
    {"BX", UnitOfMeasure::box},
    {"CT", UnitOfMeasure::box},
    {"XBX", UnitOfMeasure::box},
    {"PF", UnitOfMeasure::pallet},
    {"XPX", UnitOfMeasure::pallet},
}};
const CodeMap<UnitOfMeasure> kCommercial{kCommercialUnits, true};
const CodeMap<UnitOfMeasure> kIso{kIsoUnits, true};

constexpr std::size_t kSapNameWidth = 40;   // OrganizationBPName1/2
constexpr std::size_t kKna1NameWidth = 35;  // KNA1-NAME1/NAME2

bool all_digits(std::string_view s) noexcept {
    return !s.empty() && s.find_first_not_of("0123456789") == std::string_view::npos;
}

std::string odata_date(const Date& d) {
    return "/Date(" + std::to_string(d.days_since_epoch() * 86'400'000) + ")/";
}

Timestamp at_midnight(const Date& d) { return Timestamp::from_unix_ms(d.days_since_epoch() * 86'400'000); }

/// A record that is free of errors becomes an event; otherwise it is counted as rejected.
void finish(Inbound& out, Issues& record_issues, std::optional<Event> event) {
    const bool failed = has_errors(record_issues) || !event;
    detail::merge_issues(out.issues, record_issues);
    if (failed) {
        ++out.rejected;
    } else {
        out.events.push_back(std::move(*event));
    }
}

// --- OData: business partner --------------------------------------------------------------

std::optional<Event> business_partner(const JsonFields& f, IdentityMap& ids, Timestamp received_at) {
    Issues& issues = f.issues();
    const std::optional<std::string> key = f.text("BusinessPartner", Need::required);
    const std::optional<std::string> category = f.text("BusinessPartnerCategory", Need::required);
    Customer c;
    if (category == "1") {
        c.kind = PartyKind::person;
        c.name = detail::join_words(f.text_or_empty("FirstName"), f.text_or_empty("LastName"));
    } else if (category == "2") {
        c.kind = PartyKind::organization;
        c.name = detail::join_words(f.text_or_empty("OrganizationBPName1"), f.text_or_empty("OrganizationBPName2"));
    } else if (category) {
        f.error("invalid_value", "BusinessPartnerCategory", "'" + *category + "' is neither 1 (person) nor 2 (organization)");
    }
    if (c.name.empty()) {
        c.name = f.text_or_empty("BusinessPartnerFullName");
    }
    c.blocked = f.flag("BusinessPartnerIsBlocked", Need::optional).value_or(false);
    if (const auto addresses = f.collection("to_BusinessPartnerAddress", Need::optional);
        addresses && !addresses->first->items().empty()) {
        const JsonFields a(addresses->first->items().front(), detail::pointer(addresses->second, 0), issues);
        PostalAddress pa;
        pa.line1 = detail::join_words(a.text_or_empty("StreetName"), a.text_or_empty("HouseNumber"));
        pa.line2 = a.text_or_empty("StreetSuffixName");
        pa.city = a.text_or_empty("CityName");
        pa.region = a.text_or_empty("Region");
        pa.postal_code = a.text_or_empty("PostalCode");
        if (const std::optional<CountryCode> country = a.country("Country", Need::required)) {
            pa.country = *country;
        }
        c.address = pa;
        if (const auto emails = a.collection("to_EmailAddress", Need::optional);
            emails && !emails->first->items().empty()) {
            const JsonFields e(emails->first->items().front(), detail::pointer(emails->second, 0), issues);
            c.email = e.email("EmailAddress", Need::required);
        }
    }
    Timestamp occurred = received_at;
    if (f.raw("LastChangeDateTime") != nullptr) {
        occurred = f.timestamp("LastChangeDateTime", Need::required).value_or(received_at);
    } else if (f.raw("LastChangeDate") != nullptr) {
        if (const std::optional<Date> d = f.date("LastChangeDate", Need::required)) {
            occurred = at_midnight(*d);
        }
    }
    if (!key || has_errors(issues)) {
        return std::nullopt;
    }
    const std::string normalized = normalize_key(*key);
    const auto id =
        detail::canonical_id<CustomerId>(ids, EntityType::customer, SourceSystem::sap_s4hana, normalized, issues, f.path());
    if (!id) {
        return std::nullopt;
    }
    c.id = *id;
    detail::validate_into(c, f.path(), issues);
    if (has_errors(issues)) {
        return std::nullopt;
    }
    return make_upsert_event(c, SourceRef{SourceSystem::sap_s4hana, "A_BusinessPartner", normalized}, occurred);
}

// --- OData: sales order -------------------------------------------------------------------

std::optional<Event> sales_order(const JsonFields& f, IdentityMap& ids, Timestamp received_at) {
    Issues& issues = f.issues();
    const std::optional<std::string> key = f.text("SalesOrder", Need::required);
    const std::optional<std::string> sold_to = f.text("SoldToParty", Need::required);
    SalesOrder o;
    if (const std::optional<Date> d = f.date("SalesOrderDate", Need::required)) {
        o.order_date = *d;
    }
    const std::optional<CurrencyCode> currency = f.currency("TransactionCurrency", Need::required);
    const std::string process = f.text_or_empty("OverallSDProcessStatus");
    if (f.text_or_empty("OverallSDDocumentRejectionSts") == "C") {
        o.status = OrderStatus::cancelled;
    } else if (process.empty() || process == "A" || process == "B") {
        o.status = OrderStatus::open;
    } else if (process == "C") {
        o.status = OrderStatus::fulfilled;
    } else {
        f.error("invalid_value", "OverallSDProcessStatus", "unknown processing status '" + process + "'");
    }
    const auto items = f.collection("to_Item", Need::required);
    if (currency) {
        o.currency = *currency;
        if (items) {
            for (std::size_t i = 0; i < items->first->items().size(); ++i) {
                const JsonFields it(items->first->items()[i], detail::pointer(items->second, i), issues);
                OrderLine line;
                if (const std::optional<std::string> n = it.text("SalesOrderItem", Need::required)) {
                    if (const std::optional<std::uint32_t> number = detail::parse_line_number(*n)) {
                        line.line_number = *number;
                    } else {
                        it.error("invalid_value", "SalesOrderItem", "'" + *n + "' is not an item number");
                    }
                }
                if (const std::optional<std::string> material = it.text("Material", Need::required)) {
                    if (const std::optional<ProductId> p = ProductId::make(*material)) {
                        line.product = *p;
                    } else {
                        it.error("invalid_value", "Material", "'" + *material + "' is not a product id");
                    }
                }
                line.description = it.text_or_empty("SalesOrderItemText");
                if (const std::optional<Decimal> q = it.decimal("RequestedQuantity", 6, Need::required)) {
                    line.quantity.value = *q;
                }
                if (const std::optional<std::string> unit = it.text("RequestedQuantityUnit", Need::required)) {
                    if (const std::optional<UnitOfMeasure> u = kCommercial.decode(*unit)) {
                        line.quantity.unit = *u;
                    } else {
                        it.error("unknown_unit", "RequestedQuantityUnit", "no CDM unit for SAP unit '" + *unit + "'");
                    }
                }
                if (const std::optional<Decimal> per = it.decimal("NetPriceQuantity", 6, Need::optional);
                    per && !(*per == Decimal::from_integer(1))) {
                    it.error("unsupported_price_unit", "NetPriceQuantity",
                             "prices per " + per->to_string() + " units are not accepted; the CDM prices per unit");
                }
                if (const std::optional<Money> price = it.money("NetPriceAmount", *currency, Need::required)) {
                    line.unit_price = *price;
                }
                if (const std::optional<Money> net = it.money("NetAmount", *currency, Need::required)) {
                    line.net_amount = *net;
                }
                o.lines.push_back(std::move(line));
            }
        }
        if (const std::optional<Money> stated = f.money("TotalNetAmount", *currency, Need::optional)) {
            const std::optional<Money> total = o.total();
            if (!total || !(*total == *stated)) {
                f.error("total_mismatch", "TotalNetAmount",
                        "SAP states " + stated->to_string() + " but the items add up to " +
                            (total ? total->to_string() : std::string("an unrepresentable amount")));
            }
        }
    }
    Timestamp occurred = received_at;
    if (f.raw("LastChangeDateTime") != nullptr) {
        occurred = f.timestamp("LastChangeDateTime", Need::required).value_or(received_at);
    }
    if (!key || !sold_to || has_errors(issues)) {
        return std::nullopt;
    }
    const std::string normalized = normalize_key(*key);
    const auto id = detail::canonical_id<SalesOrderId>(ids, EntityType::sales_order, SourceSystem::sap_s4hana,
                                                       normalized, issues, f.path());
    const auto customer = detail::canonical_id<CustomerId>(ids, EntityType::customer, SourceSystem::sap_s4hana,
                                                           normalize_key(*sold_to), issues, f.path("SoldToParty"));
    if (!id || !customer) {
        return std::nullopt;
    }
    o.id = *id;
    o.customer = *customer;
    o.order_number = normalized;
    detail::validate_into(o, f.path(), issues);
    if (has_errors(issues)) {
        return std::nullopt;
    }
    return make_upsert_event(o, SourceRef{SourceSystem::sap_s4hana, "A_SalesOrder", normalized}, occurred);
}

// --- IDoc ---------------------------------------------------------------------------------

const xml::Element* segment_where(const xml::Element& parent, std::string_view segment, std::string_view field,
                                  std::string_view value) {
    for (const xml::Element* s : parent.children_named(segment)) {
        const xml::Element* f = s->child(field);
        if (f != nullptr && f->trimmed_text() == value) {
            return s;
        }
    }
    return nullptr;
}

std::optional<Timestamp> idoc_created(const XmlFields& dc, const IdocOptions& options) {
    const std::optional<Date> date = dc.compact_date("CREDAT", Need::required);
    const std::optional<std::string> time = dc.text("CRETIM", Need::required);
    if (!date || !time) {
        return std::nullopt;
    }
    int hh = 0;
    int mm = 0;
    int ss = 0;
    if (time->size() != 6 || time->find_first_not_of("0123456789") != std::string::npos ||
        (hh = std::stoi(time->substr(0, 2))) > 23 || (mm = std::stoi(time->substr(2, 2))) > 59 ||
        (ss = std::stoi(time->substr(4, 2))) > 59) {
        dc.error("invalid_timestamp", "CRETIM", "'" + *time + "' is not an HHMMSS time");
        return std::nullopt;
    }
    const std::int64_t local_seconds = date->days_since_epoch() * 86'400 + hh * 3'600 + mm * 60 + ss;
    return Timestamp::from_unix_ms((local_seconds - options.sender_utc_offset_minutes * 60LL) * 1'000);
}

std::optional<Event> debmas(const xml::Element& idoc, const std::string& path, const std::string& idoctyp,
                            Timestamp created, IdentityMap& ids, Issues& issues) {
    const xml::Element* seg = idoc.child("E1KNA1M");
    if (seg == nullptr) {
        add_error(issues, "missing_field", path + "/E1KNA1M", "a DEBMAS IDoc needs an E1KNA1M segment");
        return std::nullopt;
    }
    const XmlFields k(seg, path + "/E1KNA1M", issues);
    const std::optional<std::string> kunnr = k.text("KUNNR", Need::required);
    if (!kunnr) {
        return std::nullopt;
    }
    const std::string key = normalize_key(*kunnr);
    const SourceRef source{SourceSystem::sap_s4hana, idoctyp, key};
    if (k.text_or_empty("MSGFN") == "003" || k.text_or_empty("LOEVM") == "X") {
        return make_delete_event(EntityType::customer, ids.resolve(EntityType::customer, SourceSystem::sap_s4hana, key),
                                 source, created);
    }
    Customer c;
    c.name = detail::join_words(k.text_or_empty("NAME1"), k.text_or_empty("NAME2"));
    c.kind = k.text_or_empty("STKZN") == "X" ? PartyKind::person : PartyKind::organization;
    c.blocked = k.text_or_empty("SPERR") == "X";
    PostalAddress a;
    a.line1 = k.text_or_empty("STRAS");
    a.city = k.text_or_empty("ORT01");
    a.region = k.text_or_empty("REGIO");
    a.postal_code = k.text_or_empty("PSTLZ");
    if (const std::optional<CountryCode> country = k.country("LAND1", Need::required)) {
        a.country = *country;
    }
    c.address = a;
    if (has_errors(issues)) {
        return std::nullopt;
    }
    const auto id =
        detail::canonical_id<CustomerId>(ids, EntityType::customer, SourceSystem::sap_s4hana, key, issues, k.path());
    if (!id) {
        return std::nullopt;
    }
    c.id = *id;
    detail::validate_into(c, k.path(), issues);
    if (has_errors(issues)) {
        return std::nullopt;
    }
    return make_upsert_event(c, source, created);
}

std::optional<Event> orders05(const xml::Element& idoc, const std::string& path, const std::string& idoctyp,
                              Timestamp created, IdentityMap& ids, Issues& issues) {
    const xml::Element* k01 = idoc.child("E1EDK01");
    if (k01 == nullptr) {
        add_error(issues, "missing_field", path + "/E1EDK01", "an ORDERS IDoc needs an E1EDK01 segment");
        return std::nullopt;
    }
    const XmlFields head(k01, path + "/E1EDK01", issues);
    const std::optional<CurrencyCode> currency = head.currency("CURCY", Need::required);
    const std::optional<std::string> belnr = head.text("BELNR", Need::required);
    SalesOrder o;
    o.status = head.text_or_empty("ACTION") == "003" ? OrderStatus::cancelled : OrderStatus::open;

    if (const xml::Element* k03 = segment_where(idoc, "E1EDK03", "IDDAT", "012")) {
        if (const std::optional<Date> d = XmlFields(k03, path + "/E1EDK03", issues).compact_date("DATUM", Need::required)) {
            o.order_date = *d;
        }
    } else {
        add_error(issues, "missing_field", path + "/E1EDK03", "no E1EDK03 with IDDAT 012 (document date)");
    }
    std::optional<std::string> sold_to;
    if (const xml::Element* ka1 = segment_where(idoc, "E1EDKA1", "PARVW", "AG")) {
        sold_to = XmlFields(ka1, path + "/E1EDKA1", issues).text("PARTN", Need::required);
    } else {
        add_error(issues, "missing_field", path + "/E1EDKA1", "no E1EDKA1 with PARVW AG (sold-to party)");
    }
    const std::vector<const xml::Element*> items = idoc.children_named("E1EDP01");
    if (currency) {
        o.currency = *currency;
        for (std::size_t i = 0; i < items.size(); ++i) {
            const std::string ipath = path + "/E1EDP01[" + std::to_string(i) + "]";
            const XmlFields p(items[i], ipath, issues);
            OrderLine line;
            if (const std::optional<std::string> posex = p.text("POSEX", Need::required)) {
                if (const std::optional<std::uint32_t> n = detail::parse_line_number(*posex)) {
                    line.line_number = *n;
                } else {
                    p.error("invalid_value", "POSEX", "'" + *posex + "' is not an item number");
                }
            }
            if (const std::optional<Decimal> q = p.decimal("MENGE", 6, Need::required)) {
                line.quantity.value = *q;
            }
            if (const std::optional<std::string> unit = p.text("MENEE", Need::required)) {
                if (const std::optional<UnitOfMeasure> u = kIso.decode(*unit)) {
                    line.quantity.unit = *u;
                } else {
                    p.error("unknown_unit", "MENEE", "no CDM unit for ISO unit '" + *unit + "'");
                }
            }
            if (const std::optional<Decimal> per = p.decimal("PEINH", 6, Need::optional);
                per && !(*per == Decimal::from_integer(1))) {
                p.error("unsupported_price_unit", "PEINH", "prices per " + per->to_string() + " units are not accepted");
            }
            if (const std::optional<Money> price = p.money("VPREI", *currency, Need::required)) {
                line.unit_price = *price;
            }
            if (const std::optional<Money> net = p.money("NETWR", *currency, Need::required)) {
                line.net_amount = *net;
            }
            if (const xml::Element* p19 = segment_where(*items[i], "E1EDP19", "QUALF", "002")) {
                const XmlFields m(p19, ipath + "/E1EDP19", issues);
                if (const std::optional<std::string> material = m.text("IDTNR", Need::required)) {
                    if (const std::optional<ProductId> id = ProductId::make(*material)) {
                        line.product = *id;
                    } else {
                        m.error("invalid_value", "IDTNR", "'" + *material + "' is not a product id");
                    }
                }
                line.description = m.text_or_empty("KTEXT");
            } else {
                add_error(issues, "missing_field", ipath + "/E1EDP19", "no E1EDP19 with QUALF 002 (material)");
            }
            o.lines.push_back(std::move(line));
        }
        if (const xml::Element* s01 = segment_where(idoc, "E1EDS01", "SUMID", "002")) {
            const XmlFields s(s01, path + "/E1EDS01", issues);
            if (const std::optional<Money> stated = s.money("SUMME", *currency, Need::required)) {
                const std::optional<Money> total = o.total();
                if (!total || !(*total == *stated)) {
                    s.error("total_mismatch", "SUMME", "the IDoc states " + stated->to_string() +
                                                           " but the items add up to " +
                                                           (total ? total->to_string() : std::string("too much")));
                }
            }
        }
    }
    if (!belnr || !sold_to || has_errors(issues)) {
        return std::nullopt;
    }
    const std::string key = normalize_key(*belnr);
    const auto id = detail::canonical_id<SalesOrderId>(ids, EntityType::sales_order, SourceSystem::sap_s4hana, key,
                                                       issues, path);
    const auto customer = detail::canonical_id<CustomerId>(ids, EntityType::customer, SourceSystem::sap_s4hana,
                                                           normalize_key(*sold_to), issues, path + "/E1EDKA1");
    if (!id || !customer) {
        return std::nullopt;
    }
    o.id = *id;
    o.customer = *customer;
    o.order_number = key;
    detail::validate_into(o, path, issues);
    if (has_errors(issues)) {
        return std::nullopt;
    }
    return make_upsert_event(o, SourceRef{SourceSystem::sap_s4hana, idoctyp, key}, created);
}

xml::Element control_record(const IdocControl& control, std::string_view idoctyp, std::string_view mestyp,
                            Issues& issues) {
    if (control.docnum.empty() || control.docnum.size() > 16 || !all_digits(control.docnum)) {
        add_error(issues, "invalid_argument", "EDI_DC40/DOCNUM", "an IDoc number is 1-16 digits");
    }
    const std::int64_t local_ms = control.created.unix_ms() + control.receiver_utc_offset_minutes * 60'000LL;
    const Timestamp local = Timestamp::from_unix_ms(local_ms);
    const std::string iso = local.iso();  // YYYY-MM-DDTHH:MM:SS.mmmZ
    const std::string cretim = iso.substr(11, 2) + iso.substr(14, 2) + iso.substr(17, 2);
    xml::Element dc;
    dc.name = "EDI_DC40";
    dc.set("SEGMENT", "1");
    dc.add("TABNAM", "EDI_DC40");
    dc.add("DOCNUM", pad_key(control.docnum, 16));
    dc.add("DIRECT", "2");
    dc.add("IDOCTYP", std::string(idoctyp));
    dc.add("MESTYP", std::string(mestyp));
    dc.add("SNDPOR", control.sender_port);
    dc.add("SNDPRT", "LS");
    dc.add("SNDPRN", control.sender_partner);
    dc.add("RCVPOR", control.receiver_port);
    dc.add("RCVPRT", "LS");
    dc.add("RCVPRN", control.receiver_partner);
    dc.add("CREDAT", local.utc_date().compact());
    dc.add("CRETIM", cretim);
    return dc;
}

xml::Element idoc_document(std::string_view root_name, xml::Element control, std::vector<xml::Element> segments) {
    xml::Element root;
    root.name = std::string(root_name);
    xml::Element& idoc = root.add("IDOC");
    idoc.set("BEGIN", "1");
    idoc.children.push_back(std::move(control));
    for (xml::Element& s : segments) {
        s.set("SEGMENT", "1");
        idoc.children.push_back(std::move(s));
    }
    return root;
}

}  // namespace

std::string normalize_key(std::string_view key) {
    if (!all_digits(key)) {
        return std::string(key);
    }
    const std::size_t first = key.find_first_not_of('0');
    return first == std::string_view::npos ? std::string("0") : std::string(key.substr(first));
}

std::string pad_key(std::string_view key, std::size_t width) {
    if (!all_digits(key) || key.size() >= width) {
        return std::string(key);
    }
    return std::string(width - key.size(), '0') + std::string(key);
}

Inbound business_partners_from_odata(std::string_view json, IdentityMap& ids, Timestamp received_at) {
    Inbound out;
    const std::optional<Node> root = detail::parse_json_document(json, out.issues);
    if (!root) {
        return out;
    }
    for (const auto& [node, path] : detail::records(*root)) {
        Issues record;
        std::optional<Event> event;
        if (!node->is(contracts::NodeKind::mapping)) {
            add_error(record, "invalid_type", path, "a business partner must be an object");
        } else {
            event = business_partner(JsonFields(*node, path, record), ids, received_at);
        }
        finish(out, record, std::move(event));
    }
    return out;
}

Inbound sales_orders_from_odata(std::string_view json, IdentityMap& ids, Timestamp received_at) {
    Inbound out;
    const std::optional<Node> root = detail::parse_json_document(json, out.issues);
    if (!root) {
        return out;
    }
    for (const auto& [node, path] : detail::records(*root)) {
        Issues record;
        std::optional<Event> event;
        if (!node->is(contracts::NodeKind::mapping)) {
            add_error(record, "invalid_type", path, "a sales order must be an object");
        } else {
            event = sales_order(JsonFields(*node, path, record), ids, received_at);
        }
        finish(out, record, std::move(event));
    }
    return out;
}

Inbound from_idoc(std::string_view text, IdentityMap& ids, const IdocOptions& options) {
    Inbound out;
    const std::optional<xml::Element> root = detail::parse_xml_document(text, out.issues);
    if (!root) {
        return out;
    }
    const std::vector<const xml::Element*> idocs = root->children_named("IDOC");
    if (idocs.empty()) {
        add_error(out.issues, "malformed_document", "/" + root->name, "no IDOC elements");
        return out;
    }
    for (std::size_t i = 0; i < idocs.size(); ++i) {
        Issues record;
        std::optional<Event> event;
        const std::string path = "/" + root->name + "/IDOC[" + std::to_string(i) + "]";
        const xml::Element* dc40 = idocs[i]->child("EDI_DC40");
        if (dc40 == nullptr) {
            add_error(record, "missing_field", path + "/EDI_DC40", "an IDoc needs a control record");
        } else {
            const XmlFields dc(dc40, path + "/EDI_DC40", record);
            const std::optional<std::string> mestyp = dc.text("MESTYP", Need::required);
            const std::optional<std::string> idoctyp = dc.text("IDOCTYP", Need::required);
            const std::optional<Timestamp> created = idoc_created(dc, options);
            if (mestyp && idoctyp && created) {
                if (*mestyp == "DEBMAS") {
                    event = debmas(*idocs[i], path, *idoctyp, *created, ids, record);
                } else if (*mestyp == "ORDERS") {
                    event = orders05(*idocs[i], path, *idoctyp, *created, ids, record);
                } else {
                    dc.error("unsupported_message", "MESTYP", "no CDM translation for message type '" + *mestyp + "'");
                }
            }
        }
        finish(out, record, std::move(event));
    }
    return out;
}

// --- Outbound -----------------------------------------------------------------------------

Translated<std::string> business_partner_to_odata(const Customer& c, const IdentityMap& ids) {
    Translated<std::string> out;
    out.issues = validate(c);
    json::Value v = json::Value::object();
    if (const std::optional<std::string> key = ids.external_key(EntityType::customer, c.id.value(), SourceSystem::sap_s4hana)) {
        v.set("BusinessPartner", json::Value::string(*key));
    }
    if (c.kind == PartyKind::person) {
        const std::size_t space = c.name.find(' ');
        if (space == std::string::npos || space == 0 || space + 1 == c.name.size()) {
            add_error(out.issues, "unsupported_value", "name", "a person needs a first and a last name for SAP");
        } else {
            v.set("BusinessPartnerCategory", json::Value::string("1"))
                .set("FirstName", json::Value::string(c.name.substr(0, space)))
                .set("LastName", json::Value::string(c.name.substr(space + 1)));
        }
    } else {
        const auto parts = detail::split_words(c.name, kSapNameWidth);
        if (!parts) {
            add_error(out.issues, "value_too_long", "name", "the name does not fit OrganizationBPName1/2 (40 + 40)");
        } else {
            v.set("BusinessPartnerCategory", json::Value::string("2"))
                .set("OrganizationBPName1", json::Value::string(parts->first));
            if (!parts->second.empty()) {
                v.set("OrganizationBPName2", json::Value::string(parts->second));
            }
        }
    }
    v.set("BusinessPartnerIsBlocked", json::Value::boolean(c.blocked));
    if (c.address) {
        json::Value address = json::Value::object();
        address.set("StreetName", json::Value::string(c.address->line1))
            .set("CityName", json::Value::string(c.address->city))
            .set("PostalCode", json::Value::string(c.address->postal_code))
            .set("Region", json::Value::string(c.address->region))
            .set("Country", json::Value::string(c.address->country.code()));
        if (!c.address->line2.empty()) {
            address.set("StreetSuffixName", json::Value::string(c.address->line2));
        }
        if (c.email) {
            address.set("to_EmailAddress",
                        json::Value::object().set(
                            "results", json::Value::array().push(
                                           json::Value::object().set("EmailAddress", json::Value::string(c.email->value())))));
        }
        v.set("to_BusinessPartnerAddress", json::Value::object().set("results", json::Value::array().push(std::move(address))));
    } else if (c.email) {
        add_error(out.issues, "unsupported_value", "email", "SAP keeps email addresses on an address; the customer has none");
    }
    if (c.currency) {
        add_warning(out.issues, "field_not_supported", "currency", "A_BusinessPartner has no currency; it is not sent");
    }
    if (!has_errors(out.issues)) {
        out.value = v.dump();
    }
    return out;
}

Translated<std::string> sales_order_to_odata(const SalesOrder& o, const IdentityMap& ids) {
    Translated<std::string> out;
    out.issues = validate(o);
    if (o.status == OrderStatus::draft) {
        add_error(out.issues, "unsupported_value", "status", "SAP has no draft sales orders");
    }
    const std::optional<std::string> sold_to =
        detail::reference_key(ids, EntityType::customer, o.customer.value(), SourceSystem::sap_s4hana, out.issues, "customer");
    if (has_errors(out.issues)) {
        return out;
    }
    json::Value v = json::Value::object();
    const std::optional<std::string> key = ids.external_key(EntityType::sales_order, o.id.value(), SourceSystem::sap_s4hana);
    if (key) {
        v.set("SalesOrder", json::Value::string(*key));
    } else {
        v.set("PurchaseOrderByCustomer", json::Value::string(o.order_number));
    }
    v.set("SalesOrderType", json::Value::string("OR"))
        .set("SoldToParty", json::Value::string(*sold_to))
        .set("SalesOrderDate", json::Value::string(odata_date(o.order_date)))
        .set("TransactionCurrency", json::Value::string(o.currency.code()))
        .set("TotalNetAmount", json::Value::string(o.total()->amount().to_string()))
        .set("OverallSDProcessStatus", json::Value::string(o.status == OrderStatus::fulfilled ? "C" : "A"))
        .set("OverallSDDocumentRejectionSts", json::Value::string(o.status == OrderStatus::cancelled ? "C" : ""));
    json::Value items = json::Value::array();
    for (const OrderLine& l : o.lines) {
        items.push(json::Value::object()
                       .set("SalesOrderItem", json::Value::string(std::to_string(l.line_number)))
                       .set("Material", json::Value::string(l.product.value()))
                       .set("SalesOrderItemText", json::Value::string(l.description))
                       .set("RequestedQuantity", json::Value::string(l.quantity.value.to_string()))
                       .set("RequestedQuantityUnit", json::Value::string(*kCommercial.encode(l.quantity.unit)))
                       .set("NetPriceAmount", json::Value::string(l.unit_price.amount().to_string()))
                       .set("NetPriceQuantity", json::Value::string("1"))
                       .set("NetAmount", json::Value::string(l.net_amount.amount().to_string())));
    }
    v.set("to_Item", json::Value::object().set("results", std::move(items)));
    out.value = v.dump();
    return out;
}

Translated<std::string> customer_to_debmas(const Customer& c, const IdentityMap& ids, const IdocControl& control) {
    Translated<std::string> out;
    out.issues = validate(c);
    xml::Element dc = control_record(control, "DEBMAS07", "DEBMAS", out.issues);
    xml::Element seg;
    seg.name = "E1KNA1M";
    seg.add("MSGFN", "005");
    const std::optional<std::string> key = ids.external_key(EntityType::customer, c.id.value(), SourceSystem::sap_s4hana);
    if (!key) {
        add_warning(out.issues, "new_record", "id", "no SAP customer number yet: KUNNR is left for SAP to assign");
    }
    seg.add("KUNNR", key ? pad_key(*key, 10) : std::string());
    const auto parts = detail::split_words(c.name, kKna1NameWidth);
    if (!parts) {
        add_error(out.issues, "value_too_long", "name", "the name does not fit NAME1/NAME2 (35 + 35)");
    } else {
        seg.add("NAME1", parts->first);
        if (!parts->second.empty()) {
            seg.add("NAME2", parts->second);
        }
    }
    if (!c.address) {
        add_error(out.issues, "missing_field", "address", "SAP customers need a country (LAND1)");
    } else {
        seg.add("LAND1", std::string(c.address->country.code()));
        seg.add("ORT01", c.address->city);
        seg.add("PSTLZ", c.address->postal_code);
        seg.add("STRAS", c.address->line1);
        seg.add("REGIO", c.address->region);
        if (!c.address->line2.empty()) {
            add_warning(out.issues, "field_not_supported", "address.line2", "E1KNA1M has no second street line; not sent");
        }
    }
    seg.add("SPERR", c.blocked ? "X" : "");
    seg.add("STKZN", c.kind == PartyKind::person ? "X" : "");
    if (c.email) {
        add_warning(out.issues, "field_not_supported", "email", "E1KNA1M carries no email address; not sent");
    }
    if (c.currency) {
        add_warning(out.issues, "field_not_supported", "currency", "E1KNA1M carries no currency; not sent");
    }
    if (!has_errors(out.issues)) {
        std::vector<xml::Element> segments;
        segments.push_back(std::move(seg));
        out.value = xml::write(idoc_document("DEBMAS07", std::move(dc), std::move(segments)));
    }
    return out;
}

Translated<std::string> sales_order_to_orders05(const SalesOrder& o, const IdentityMap& ids,
                                                const IdocControl& control) {
    Translated<std::string> out;
    out.issues = validate(o);
    if (o.status == OrderStatus::draft || o.status == OrderStatus::fulfilled) {
        add_error(out.issues, "unsupported_value", "status",
                  "an ORDERS IDoc creates or cancels an order; it cannot carry status " + std::string(to_string(o.status)));
    }
    const std::optional<std::string> sold_to =
        detail::reference_key(ids, EntityType::customer, o.customer.value(), SourceSystem::sap_s4hana, out.issues, "customer");
    xml::Element dc = control_record(control, "ORDERS05", "ORDERS", out.issues);
    if (has_errors(out.issues)) {
        return out;
    }
    const std::optional<std::string> key = ids.external_key(EntityType::sales_order, o.id.value(), SourceSystem::sap_s4hana);
    std::vector<xml::Element> segments;
    xml::Element k01;
    k01.name = "E1EDK01";
    if (o.status == OrderStatus::cancelled) {
        k01.add("ACTION", "003");
    }
    k01.add("CURCY", std::string(o.currency.code()));
    k01.add("BELNR", key ? pad_key(*key, 10) : o.order_number);
    segments.push_back(std::move(k01));
    xml::Element k03;
    k03.name = "E1EDK03";
    k03.add("IDDAT", "012");
    k03.add("DATUM", o.order_date.compact());
    segments.push_back(std::move(k03));
    xml::Element ka1;
    ka1.name = "E1EDKA1";
    ka1.add("PARVW", "AG");
    ka1.add("PARTN", pad_key(*sold_to, 10));
    segments.push_back(std::move(ka1));
    for (const OrderLine& l : o.lines) {
        xml::Element p01;
        p01.name = "E1EDP01";
        p01.add("POSEX", pad_key(std::to_string(l.line_number), 6));
        p01.add("MENGE", l.quantity.value.to_string());
        p01.add("MENEE", std::string(*kIso.encode(l.quantity.unit)));
        p01.add("VPREI", l.unit_price.amount().to_string());
        p01.add("PEINH", "1");
        p01.add("NETWR", l.net_amount.amount().to_string());
        xml::Element& p19 = p01.add("E1EDP19");
        p19.set("SEGMENT", "1");
        p19.add("QUALF", "002");
        p19.add("IDTNR", l.product.value());
        p19.add("KTEXT", l.description);
        segments.push_back(std::move(p01));
    }
    xml::Element s01;
    s01.name = "E1EDS01";
    s01.add("SUMID", "002");
    s01.add("SUMME", o.total()->amount().to_string());
    s01.add("SUNIT", std::string(o.currency.code()));
    segments.push_back(std::move(s01));
    out.value = xml::write(idoc_document("ORDERS05", std::move(dc), std::move(segments)));
    return out;
}

}  // namespace blackbox::adapters::sap
