// bb-adapters vendor adapters on realistic payloads: what each system's documents translate
// to, the anti-corruption rules (keys, units, statuses, countries, totals, partial changes),
// and cross-system flows through the gateway.

#include "blackbox/adapters/gateway.hpp"
#include "blackbox/adapters/oracle.hpp"
#include "blackbox/adapters/salesforce.hpp"
#include "blackbox/adapters/sap.hpp"
#include "blackbox/adapters/workday.hpp"
#include "blackbox/contracts/document.hpp"

#include <gtest/gtest.h>

#include <algorithm>

namespace blackbox::adapters {
namespace {

const Timestamp kReceived = Timestamp::from_unix_ms(1'710'000'000'000);

CurrencyCode cur(std::string_view c) { return *CurrencyCode::parse(c); }
Money money(std::string_view amount, std::string_view c) { return *Money::of(*Decimal::parse(amount), cur(c)); }

const Issue* find_issue(const Issues& issues, std::string_view code) {
    const auto it = std::find_if(issues.begin(), issues.end(), [&](const Issue& i) { return i.code == code; });
    return it == issues.end() ? nullptr : &*it;
}

std::string dump(const Issues& issues) {
    std::string s;
    for (const Issue& i : issues) {
        s += to_string(i) + "\n";
    }
    return s;
}

template <typename T>
const T& entity(const Event& e) {
    return std::get<T>(*e.entity);
}

// --- SAP ----------------------------------------------------------------------------------

constexpr std::string_view kSapPartners = R"({"d":{"results":[
 {"BusinessPartner":"1000123","BusinessPartnerCategory":"2","OrganizationBPName1":"ACME","OrganizationBPName2":"GmbH",
  "BusinessPartnerIsBlocked":false,"LastChangeDate":"/Date(1704067200000)/",
  "to_BusinessPartnerAddress":{"results":[{"StreetName":"Alexanderplatz","HouseNumber":"1","CityName":"Berlin",
    "PostalCode":"10178","Region":"BE","Country":"DE","to_EmailAddress":{"results":[{"EmailAddress":"ap@ACME.DE"}]}}]}},
 {"BusinessPartner":"1000124","BusinessPartnerCategory":"1","FirstName":"Ada","LastName":"Lovelace",
  "BusinessPartnerIsBlocked":true},
 {"BusinessPartner":"1000125","BusinessPartnerCategory":"2","OrganizationBPName1":"Bad Co",
  "to_BusinessPartnerAddress":{"results":[{"Country":"XX"}]}}
]}})";

constexpr std::string_view kSapOrder = R"({"d":{"SalesOrder":"5000001","SalesOrderType":"OR","SoldToParty":"1000123",
 "SalesOrderDate":"/Date(1705276800000)/","TransactionCurrency":"EUR","TotalNetAmount":"160.25",
 "OverallSDProcessStatus":"A","OverallSDDocumentRejectionSts":"","LastChangeDateTime":"/Date(1705300000000+0000)/",
 "to_Item":{"results":[
  {"SalesOrderItem":"10","Material":"MAT-1","SalesOrderItemText":"Widget","RequestedQuantity":"3",
   "RequestedQuantityUnit":"PC","NetPriceAmount":"50.00","NetPriceQuantity":"1","NetAmount":"150.00"},
  {"SalesOrderItem":"20","Material":"MAT-2","SalesOrderItemText":"Bolt","RequestedQuantity":"2.500",
   "RequestedQuantityUnit":"KG","NetPriceAmount":"4.10","NetAmount":"10.25"}]}}})";

constexpr std::string_view kOrders05 = R"(<?xml version="1.0" encoding="UTF-8"?>
<ORDERS05>
 <IDOC BEGIN="1">
  <EDI_DC40 SEGMENT="1"><TABNAM>EDI_DC40</TABNAM><DOCNUM>0000000000123456</DOCNUM><IDOCTYP>ORDERS05</IDOCTYP>
   <MESTYP>ORDERS</MESTYP><SNDPRT>LS</SNDPRT><SNDPRN>S4HCLNT100</SNDPRN><CREDAT>20240115</CREDAT><CRETIM>120000</CRETIM></EDI_DC40>
  <E1EDK01 SEGMENT="1"><CURCY>EUR</CURCY><BELNR>0005000001</BELNR></E1EDK01>
  <E1EDK03 SEGMENT="1"><IDDAT>002</IDDAT><DATUM>20240201</DATUM></E1EDK03>
  <E1EDK03 SEGMENT="1"><IDDAT>012</IDDAT><DATUM>20240115</DATUM></E1EDK03>
  <E1EDKA1 SEGMENT="1"><PARVW>WE</PARVW><PARTN>0009999999</PARTN></E1EDKA1>
  <E1EDKA1 SEGMENT="1"><PARVW>AG</PARVW><PARTN>0001000123</PARTN></E1EDKA1>
  <E1EDP01 SEGMENT="1"><POSEX>000010</POSEX><MENGE>3.000</MENGE><MENEE>PCE</MENEE><VPREI>50.00</VPREI><PEINH>1</PEINH>
   <NETWR>150.00</NETWR><E1EDP19 SEGMENT="1"><QUALF>002</QUALF><IDTNR>MAT-1</IDTNR><KTEXT>Widget</KTEXT></E1EDP19></E1EDP01>
  <E1EDP01 SEGMENT="1"><POSEX>000020</POSEX><MENGE>2.500</MENGE><MENEE>KGM</MENEE><VPREI>4.10</VPREI>
   <NETWR>10.25</NETWR><E1EDP19 SEGMENT="1"><QUALF>002</QUALF><IDTNR>MAT-2</IDTNR><KTEXT>Bolt</KTEXT></E1EDP19></E1EDP01>
  <E1EDS01 SEGMENT="1"><SUMID>002</SUMID><SUMME>160.25</SUMME><SUNIT>EUR</SUNIT></E1EDS01>
 </IDOC>
 <IDOC BEGIN="1">
  <EDI_DC40 SEGMENT="1"><IDOCTYP>ORDERS05</IDOCTYP><MESTYP>ORDERS</MESTYP><CREDAT>20240115</CREDAT><CRETIM>120500</CRETIM></EDI_DC40>
  <E1EDK01 SEGMENT="1"><CURCY>EUR</CURCY><BELNR>5000002</BELNR></E1EDK01>
  <E1EDK03 SEGMENT="1"><IDDAT>012</IDDAT><DATUM>20240115</DATUM></E1EDK03>
 </IDOC>
</ORDERS05>)";

constexpr std::string_view kDebmas = R"(<DEBMAS07><IDOC BEGIN="1">
 <EDI_DC40 SEGMENT="1"><IDOCTYP>DEBMAS07</IDOCTYP><MESTYP>DEBMAS</MESTYP><CREDAT>20240101</CREDAT><CRETIM>000000</CRETIM></EDI_DC40>
 <E1KNA1M SEGMENT="1"><MSGFN>005</MSGFN><KUNNR>0001000123</KUNNR><LAND1>DE</LAND1><NAME1>ACME</NAME1><NAME2>GmbH</NAME2>
  <ORT01>Berlin</ORT01><PSTLZ>10178</PSTLZ><STRAS>Alexanderplatz 1</STRAS><REGIO>BE</REGIO><SPERR/></E1KNA1M>
</IDOC><IDOC BEGIN="1">
 <EDI_DC40 SEGMENT="1"><IDOCTYP>DEBMAS07</IDOCTYP><MESTYP>DEBMAS</MESTYP><CREDAT>20240102</CREDAT><CRETIM>000000</CRETIM></EDI_DC40>
 <E1KNA1M SEGMENT="1"><MSGFN>005</MSGFN><KUNNR>0001000126</KUNNR><LOEVM>X</LOEVM></E1KNA1M>
</IDOC></DEBMAS07>)";

TEST(SapAdapterTest, BusinessPartnersFromODataV2) {
    IdentityMap ids;
    const Inbound in = sap::business_partners_from_odata(kSapPartners, ids, kReceived);
    ASSERT_EQ(in.events.size(), 2u) << dump(in.issues);
    EXPECT_EQ(in.rejected, 1u);
    const Issue* bad = find_issue(in.issues, "invalid_country");
    ASSERT_NE(bad, nullptr);
    EXPECT_EQ(bad->path, "/d/results/2/to_BusinessPartnerAddress/results/0/Country");

    const Customer& acme = entity<Customer>(in.events[0]);
    EXPECT_EQ(acme.name, "ACME GmbH");
    EXPECT_EQ(acme.kind, PartyKind::organization);
    EXPECT_EQ(acme.address->line1, "Alexanderplatz 1");
    EXPECT_EQ(acme.address->country.code(), "DE");
    EXPECT_EQ(acme.email->value(), "ap@acme.de");
    EXPECT_EQ(in.events[0].occurred_at.iso(), "2024-01-01T00:00:00.000Z");
    EXPECT_EQ(in.events[0].source, (SourceRef{SourceSystem::sap_s4hana, "A_BusinessPartner", "1000123"}));

    const Customer& ada = entity<Customer>(in.events[1]);
    EXPECT_EQ(ada.kind, PartyKind::person);
    EXPECT_EQ(ada.name, "Ada Lovelace");
    EXPECT_TRUE(ada.blocked);
    EXPECT_EQ(in.events[1].occurred_at, kReceived);  // no change date: the receive time
}

TEST(SapAdapterTest, ODataOrderAndIdocOrderAreTheSameCanonicalRecord) {
    IdentityMap ids;
    const Inbound odata = sap::sales_orders_from_odata(kSapOrder, ids, kReceived);
    ASSERT_TRUE(odata.ok()) << dump(odata.issues);
    ASSERT_EQ(odata.events.size(), 1u);
    const SalesOrder& o = entity<SalesOrder>(odata.events[0]);
    EXPECT_EQ(o.order_number, "5000001");
    EXPECT_EQ(o.order_date.iso(), "2024-01-15");
    EXPECT_EQ(o.status, OrderStatus::open);
    EXPECT_EQ(o.total(), money("160.25", "EUR"));
    EXPECT_EQ(o.lines[0].quantity, (Quantity{*Decimal::parse("3"), UnitOfMeasure::each}));
    EXPECT_EQ(o.lines[1].quantity.unit, UnitOfMeasure::kilogram);

    // The same order as ORDERS05: leading zeros and ISO units differ, the CDM record does not.
    sap::IdocOptions cet;
    cet.sender_utc_offset_minutes = 60;
    const Inbound idoc = sap::from_idoc(kOrders05, ids, cet);
    ASSERT_EQ(idoc.events.size(), 1u) << dump(idoc.issues);
    EXPECT_EQ(idoc.rejected, 1u);  // the second IDOC has no sold-to party
    EXPECT_NE(find_issue(idoc.issues, "missing_field"), nullptr);
    EXPECT_EQ(entity<SalesOrder>(idoc.events[0]), o);
    EXPECT_EQ(idoc.events[0].occurred_at.iso(), "2024-01-15T11:00:00.000Z");  // 12:00 CET
    EXPECT_EQ(idoc.events[0].source.object, "ORDERS05");

    // And the customer master from DEBMAS (KUNNR with zeros) is the order's sold-to party.
    const Inbound debmas = sap::from_idoc(kDebmas, ids);
    ASSERT_EQ(debmas.events.size(), 2u) << dump(debmas.issues);
    EXPECT_EQ(debmas.events[0].entity_id, o.customer.value());
    EXPECT_EQ(entity<Customer>(debmas.events[0]).name, "ACME GmbH");
    EXPECT_EQ(debmas.events[1].change, ChangeKind::deleted);
    EXPECT_EQ(debmas.events[1].source.key, "1000126");
}

TEST(SapAdapterTest, RefusesWhatItCannotTranslateFaithfully) {
    const auto issues_for = [](std::string_view from, std::string_view to) {
        std::string json(kSapOrder);
        const std::size_t at = json.find(from);
        EXPECT_NE(at, std::string::npos) << from;
        json.replace(at, from.size(), to);
        IdentityMap ids;
        const Inbound in = sap::sales_orders_from_odata(json, ids, kReceived);
        EXPECT_TRUE(in.events.empty());
        EXPECT_EQ(in.rejected, 1u);
        return in.issues;
    };
    EXPECT_NE(find_issue(issues_for(R"("TotalNetAmount":"160.25")", R"("TotalNetAmount":"160.26")"), "total_mismatch"),
              nullptr);
    EXPECT_NE(find_issue(issues_for(R"("NetPriceQuantity":"1")", R"("NetPriceQuantity":"100")"), "unsupported_price_unit"),
              nullptr);
    EXPECT_NE(find_issue(issues_for(R"("RequestedQuantityUnit":"PC")", R"("RequestedQuantityUnit":"DZN")"), "unknown_unit"),
              nullptr);
    EXPECT_NE(find_issue(issues_for(R"("NetPriceAmount":"50.00")", R"("NetPriceAmount":"50.001")"), "invalid_amount"),
              nullptr);
    EXPECT_NE(find_issue(issues_for(R"("TransactionCurrency":"EUR")", R"("TransactionCurrency":"EURO")"), "invalid_currency"),
              nullptr);
    // A line whose net amount is not unit price x quantity (the stated total still adds up).
    EXPECT_NE(find_issue(issues_for(R"("NetPriceAmount":"50.00")", R"("NetPriceAmount":"50.10")"), "net_amount_mismatch"),
              nullptr);
    EXPECT_NE(find_issue(issues_for(R"("OverallSDProcessStatus":"A")", R"("OverallSDProcessStatus":"Q")"), "invalid_value"),
              nullptr);
    IdentityMap ids;
    EXPECT_NE(find_issue(sap::from_idoc("<!DOCTYPE x []><ORDERS05/>", ids).issues, "malformed_document"), nullptr);
    EXPECT_NE(find_issue(sap::sales_orders_from_odata("{not json", ids, kReceived).issues, "malformed_document"), nullptr);
}

TEST(SapAdapterTest, KeysAndOutboundIdocs) {
    EXPECT_EQ(sap::normalize_key("0001000123"), "1000123");
    EXPECT_EQ(sap::normalize_key("0000"), "0");
    EXPECT_EQ(sap::normalize_key("A-001"), "A-001");
    EXPECT_EQ(sap::pad_key("1000123", 10), "0001000123");
    EXPECT_EQ(sap::pad_key("CUST-1", 10), "CUST-1");

    IdentityMap ids;
    const Inbound in = sap::sales_orders_from_odata(kSapOrder, ids, kReceived);
    ASSERT_TRUE(in.ok());
    SalesOrder o = entity<SalesOrder>(in.events[0]);
    sap::IdocControl control;
    control.docnum = "42";
    control.created = Timestamp::from_unix_ms(1'705'320'000'000);
    const Translated<std::string> idoc = sap::sales_order_to_orders05(o, ids, control);
    ASSERT_TRUE(idoc.ok()) << dump(idoc.issues);
    EXPECT_NE(idoc.value->find("<DOCNUM>0000000000000042</DOCNUM>"), std::string::npos);
    EXPECT_NE(idoc.value->find("<PARTN>0001000123</PARTN>"), std::string::npos);
    EXPECT_NE(idoc.value->find("<MENEE>KGM</MENEE>"), std::string::npos);
    const Inbound back = sap::from_idoc(*idoc.value, ids);
    ASSERT_TRUE(back.ok()) << dump(back.issues);
    EXPECT_EQ(entity<SalesOrder>(back.events[0]), o);

    o.status = OrderStatus::draft;
    EXPECT_NE(find_issue(sap::sales_order_to_odata(o, ids).issues, "unsupported_value"), nullptr);
    control.docnum = "12345678901234567";
    o.status = OrderStatus::open;
    EXPECT_NE(find_issue(sap::sales_order_to_orders05(o, ids, control).issues, "invalid_argument"), nullptr);
}

// --- Oracle -------------------------------------------------------------------------------

constexpr std::string_view kOracleAccounts = R"({"items":[
 {"PartyNumber":"CDRM_1001","PartyType":"ORGANIZATION","OrganizationName":"Pinnacle Corp","PartyStatus":"A",
  "EmailAddress":"billing@pinnacle.example","CurrencyCode":"USD","LastUpdateDate":"2024-02-01T10:00:00.123+00:00",
  "PrimaryAddress":[{"AddressLine1":"1 Main St","AddressLine2":"Suite 5","City":"Austin","State":"TX",
                     "PostalCode":"73301","Country":"US"}]},
 {"PartyNumber":"CDRM_1002","OrganizationName":"Dormant LLC","PartyStatus":"I"},
 {"PartyNumber":"CDRM_1003","PartyType":"PERSON","OrganizationName":"Jane Doe"}
],"count":3,"hasMore":false})";

constexpr std::string_view kOracleOrder = R"({"OrderNumber":200345,"BuyingPartyNumber":"CDRM_1001",
 "TransactionalCurrencyCode":"USD","TransactionOn":"2024-02-01T23:30:00-08:00","StatusCode":"OPEN",
 "LastUpdateDate":"2024-02-02T08:00:00+00:00",
 "lines":{"items":[{"LineNumber":1,"ProductNumber":"AS54888","ProductDescription":"Server","OrderedQuantity":2,
   "OrderedUOMCode":"Ea","UnitSellingPrice":1299.99,"ExtendedAmount":2599.98},
  {"LineNumber":2,"ProductNumber":"CBL-1","ProductDescription":"Cable","OrderedQuantity":12.5,"OrderedUOMCode":"m",
   "UnitSellingPrice":0.8,"ExtendedAmount":10}]}})";

TEST(OracleAdapterTest, AccountsAndOrdersFromRest) {
    IdentityMap ids;
    const Inbound accounts = oracle::accounts_from_rest(kOracleAccounts, ids, kReceived);
    ASSERT_EQ(accounts.events.size(), 2u) << dump(accounts.issues);
    EXPECT_EQ(accounts.rejected, 1u);
    EXPECT_NE(find_issue(accounts.issues, "unsupported_value"), nullptr);  // the PERSON party
    const Customer& p = entity<Customer>(accounts.events[0]);
    EXPECT_EQ(p.address->line2, "Suite 5");
    EXPECT_EQ(p.currency, cur("USD"));
    EXPECT_EQ(accounts.events[0].occurred_at.iso(), "2024-02-01T10:00:00.123Z");
    EXPECT_TRUE(entity<Customer>(accounts.events[1]).blocked);

    const Inbound orders = oracle::sales_orders_from_rest(kOracleOrder, ids, kReceived);
    ASSERT_TRUE(orders.ok()) << dump(orders.issues);
    const SalesOrder& o = entity<SalesOrder>(orders.events[0]);
    EXPECT_EQ(o.order_number, "200345");
    EXPECT_EQ(o.customer.value(), accounts.events[0].entity_id);  // BuyingPartyNumber = PartyNumber
    EXPECT_EQ(o.order_date.iso(), "2024-02-01");                  // the seller's day, not UTC's (Feb 2)
    EXPECT_EQ(o.lines[0].unit_price, money("1299.99", "USD"));    // from a JSON float, exactly
    EXPECT_EQ(o.lines[1].quantity, (Quantity{*Decimal::parse("12.5"), UnitOfMeasure::metre}));
    EXPECT_EQ(o.total(), money("2609.98", "USD"));
}

TEST(OracleAdapterTest, FbdiInvoicesBothWays) {
    const std::string invoices =
        "1,US1 Business Unit,EXTERNAL,INV-77,1000.50,2024/03/01,Staffing Services,1252,HQ,USD,USD,March services\n"
        "2,US1 Business Unit,EXTERNAL,INV-78,10.00,2024/03/02,\"Parts, Inc.\",1300,,USD,,\n"
        "3,US1 Business Unit,EXTERNAL,INV-79,5.00,2024/02/30,Bad Dates Co,1400,,USD,,\n";
    const std::string lines =
        "1,1,ITEM,1000.00,,,,Consulting,101.10.60100.000\n"
        "1,2,ITEM,0.50,,,,\"Expenses \"\"misc\"\"\",101.10.60200.000\n"
        "2,1,ITEM,10.00,4,2.50,Ea,Parts,101.10.60300.000\n"
        "3,1,ITEM,5.00,,,,X,1\n"
        "9,1,ITEM,1.00,,,,Orphan,1\n";
    IdentityMap ids;
    const Inbound in = oracle::ap_invoices_from_fbdi({invoices, lines}, ids, kReceived);
    ASSERT_EQ(in.events.size(), 2u) << dump(in.issues);
    EXPECT_EQ(in.rejected, 1u);
    EXPECT_EQ(find_issue(in.issues, "invalid_date")->path, "ApInvoicesInterface.csv:3:INVOICE_DATE");
    EXPECT_EQ(find_issue(in.issues, "unknown_reference")->path, "ApInvoiceLinesInterface.csv:5:INVOICE_ID");
    EXPECT_EQ(find_issue(in.issues, "field_not_supported")->severity, Severity::warning);  // quantities on line 3
    const SupplierInvoice& v = entity<SupplierInvoice>(in.events[0]);
    EXPECT_EQ(v.total, money("1000.50", "USD"));
    EXPECT_EQ(v.lines[1].description, "Expenses \"misc\"");
    EXPECT_EQ(in.events[0].source.key, "1252:INV-77");
    EXPECT_EQ(entity<SupplierInvoice>(in.events[1]).supplier_name, "Parts, Inc.");

    std::vector<SupplierInvoice> both{v, entity<SupplierInvoice>(in.events[1])};
    const Translated<oracle::FbdiApInvoices> out = oracle::ap_invoices_to_fbdi(both);
    ASSERT_TRUE(out.ok()) << dump(out.issues);
    IdentityMap again = ids;
    const Inbound back = oracle::ap_invoices_from_fbdi(*out.value, again, kReceived);
    ASSERT_TRUE(back.ok()) << dump(back.issues);
    ASSERT_EQ(back.events.size(), 2u);
    EXPECT_EQ(entity<SupplierInvoice>(back.events[0]), v);
    EXPECT_EQ(back.events[0].entity_id, in.events[0].entity_id);

    SupplierInvoice broken = v;
    broken.lines[0].amount = money("1.00", "USD");
    EXPECT_NE(find_issue(oracle::ap_invoices_to_fbdi(std::span(&broken, 1)).issues, "total_mismatch"), nullptr);
}

// --- Workday ------------------------------------------------------------------------------

constexpr std::string_view kGetWorkers = R"(<?xml version="1.0" encoding="UTF-8"?>
<env:Envelope xmlns:env="http://schemas.xmlsoap.org/soap/envelope/"><env:Body>
<wd:Get_Workers_Response xmlns:wd="urn:com.workday/bsvc" wd:version="v42.0">
 <wd:Response_Filter><wd:As_Of_Entry_DateTime>2024-03-01T09:30:00.000-08:00</wd:As_Of_Entry_DateTime></wd:Response_Filter>
 <wd:Response_Data>
  <wd:Worker>
   <wd:Worker_Reference><wd:ID wd:type="WID">3aa5550b7fe348b98d7b5741afc65534</wd:ID><wd:ID wd:type="Employee_ID">21001</wd:ID></wd:Worker_Reference>
   <wd:Worker_Data>
    <wd:Worker_ID>21001</wd:Worker_ID>
    <wd:Personal_Data>
     <wd:Name_Data><wd:Legal_Name_Data><wd:Name_Detail_Data><wd:First_Name>Logan</wd:First_Name><wd:Last_Name>McNeil</wd:Last_Name></wd:Name_Detail_Data></wd:Legal_Name_Data></wd:Name_Data>
     <wd:Contact_Data>
      <wd:Email_Address_Data><wd:Email_Address>logan@home.example</wd:Email_Address><wd:Usage_Data><wd:Type_Data><wd:Type_Reference><wd:ID wd:type="Communication_Usage_Type_ID">HOME</wd:ID></wd:Type_Reference></wd:Type_Data></wd:Usage_Data></wd:Email_Address_Data>
      <wd:Email_Address_Data><wd:Email_Address>lmcneil@workday.example</wd:Email_Address><wd:Usage_Data wd:Public="1"><wd:Type_Data wd:Primary="1"><wd:Type_Reference><wd:ID wd:type="Communication_Usage_Type_ID">WORK</wd:ID></wd:Type_Reference></wd:Type_Data></wd:Usage_Data></wd:Email_Address_Data>
     </wd:Contact_Data>
    </wd:Personal_Data>
    <wd:Employment_Data>
     <wd:Worker_Job_Data wd:Primary_Job="0"><wd:Position_Data><wd:Position_Title>Advisor</wd:Position_Title></wd:Position_Data></wd:Worker_Job_Data>
     <wd:Worker_Job_Data wd:Primary_Job="1"><wd:Position_Data><wd:Position_Title>Vice President, HR</wd:Position_Title>
      <wd:Business_Site_Summary_Data><wd:Address_Data><wd:Country_Reference><wd:ID wd:type="WID">bc33aa</wd:ID><wd:ID wd:type="ISO_3166-1_Alpha-2_Code">US</wd:ID></wd:Country_Reference></wd:Address_Data></wd:Business_Site_Summary_Data>
     </wd:Position_Data></wd:Worker_Job_Data>
     <wd:Worker_Status_Data><wd:Active>1</wd:Active><wd:Hire_Date>2000-01-01-08:00</wd:Hire_Date><wd:Terminated>0</wd:Terminated><wd:On_Leave>0</wd:On_Leave></wd:Worker_Status_Data>
    </wd:Employment_Data>
    <wd:Organization_Data>
     <wd:Worker_Organization_Data><wd:Organization_Data><wd:Organization_Code>SUP-1</wd:Organization_Code><wd:Organization_Type_Reference><wd:ID wd:type="Organization_Type_ID">SUPERVISORY</wd:ID></wd:Organization_Type_Reference></wd:Organization_Data></wd:Worker_Organization_Data>
     <wd:Worker_Organization_Data><wd:Organization_Data><wd:Organization_Code>CC-41000</wd:Organization_Code><wd:Organization_Type_Reference><wd:ID wd:type="Organization_Type_ID">COST_CENTER</wd:ID></wd:Organization_Type_Reference></wd:Organization_Data></wd:Worker_Organization_Data>
    </wd:Organization_Data>
   </wd:Worker_Data>
  </wd:Worker>
  <wd:Worker>
   <wd:Worker_Reference><wd:ID wd:type="Employee_ID">21002</wd:ID></wd:Worker_Reference>
   <wd:Worker_Data>
    <wd:Personal_Data><wd:Name_Data><wd:Legal_Name_Data><wd:Name_Detail_Data><wd:First_Name>Teresa</wd:First_Name><wd:Last_Name>Serrano</wd:Last_Name></wd:Name_Detail_Data></wd:Legal_Name_Data></wd:Name_Data></wd:Personal_Data>
    <wd:Employment_Data>
     <wd:Worker_Job_Data><wd:Position_Data><wd:Position_Title>Analyst</wd:Position_Title><wd:Business_Site_Summary_Data><wd:Address_Data><wd:Country_Reference><wd:ID wd:type="ISO_3166-1_Alpha-2_Code">GB</wd:ID></wd:Country_Reference></wd:Address_Data></wd:Business_Site_Summary_Data></wd:Position_Data></wd:Worker_Job_Data>
     <wd:Worker_Status_Data><wd:Active>0</wd:Active><wd:Hire_Date>2015-06-01Z</wd:Hire_Date><wd:Terminated>1</wd:Terminated><wd:Termination_Date>2023-12-31Z</wd:Termination_Date></wd:Worker_Status_Data>
    </wd:Employment_Data>
   </wd:Worker_Data>
  </wd:Worker>
 </wd:Response_Data>
</wd:Get_Workers_Response></env:Body></env:Envelope>)";

TEST(WorkdayAdapterTest, GetWorkersResponse) {
    IdentityMap ids;
    const Inbound in = workday::workers_from_get_workers(kGetWorkers, ids, kReceived);
    ASSERT_TRUE(in.ok()) << dump(in.issues);
    ASSERT_EQ(in.events.size(), 2u);
    const Worker& logan = entity<Worker>(in.events[0]);
    EXPECT_EQ(logan.employee_number, "21001");
    EXPECT_EQ(logan.given_name, "Logan");
    EXPECT_EQ(logan.work_email->value(), "lmcneil@workday.example");  // WORK usage, not HOME
    EXPECT_EQ(logan.job_title, "Vice President, HR");                 // the primary job
    EXPECT_EQ(logan.work_country.code(), "US");
    EXPECT_EQ(logan.cost_center, "CC-41000");                         // the COST_CENTER organization
    EXPECT_EQ(logan.hire_date.iso(), "2000-01-01");
    EXPECT_EQ(logan.status, EmploymentStatus::active);
    EXPECT_EQ(in.events[0].occurred_at.iso(), "2024-03-01T17:30:00.000Z");
    const Worker& teresa = entity<Worker>(in.events[1]);
    EXPECT_EQ(teresa.status, EmploymentStatus::terminated);
    EXPECT_EQ(teresa.termination_date->iso(), "2023-12-31");
    EXPECT_FALSE(teresa.work_email.has_value());

    const Translated<std::string> out = workday::worker_to_get_workers(logan, ids);
    ASSERT_TRUE(out.ok()) << dump(out.issues);
    IdentityMap same = ids;
    const Inbound back = workday::workers_from_get_workers(*out.value, same, kReceived);
    ASSERT_TRUE(back.ok()) << dump(back.issues);
    EXPECT_EQ(entity<Worker>(back.events[0]), logan);
}

TEST(WorkdayAdapterTest, FaultsAndBrokenWorkers) {
    IdentityMap ids;
    const Inbound fault = workday::workers_from_get_workers(
        R"(<soapenv:Envelope xmlns:soapenv="http://schemas.xmlsoap.org/soap/envelope/"><soapenv:Body><soapenv:Fault>
           <faultcode>SOAP-ENV:Client.validationError</faultcode><faultstring>Invalid ID value</faultstring>
           </soapenv:Fault></soapenv:Body></soapenv:Envelope>)",
        ids, kReceived);
    ASSERT_NE(find_issue(fault.issues, "soap_fault"), nullptr);
    EXPECT_EQ(find_issue(fault.issues, "soap_fault")->message, "Invalid ID value");

    std::string bad(kGetWorkers);
    bad.replace(bad.find("<wd:Termination_Date>2023-12-31Z</wd:Termination_Date>"),
                std::string_view("<wd:Termination_Date>2023-12-31Z</wd:Termination_Date>").size(), "");
    const Inbound in = workday::workers_from_get_workers(bad, ids, kReceived);
    EXPECT_EQ(in.events.size(), 1u);
    EXPECT_EQ(in.rejected, 1u);
    EXPECT_NE(find_issue(in.issues, "missing_field"), nullptr);
}

// --- Salesforce ---------------------------------------------------------------------------

constexpr std::string_view kSfAccounts = R"({"totalSize":3,"done":true,"records":[
 {"attributes":{"type":"Account","url":"/services/data/v60.0/sobjects/Account/0015g00000ABCDeAAP"},
  "Id":"0015g00000ABCDe","Name":"Edge Communications","BillingStreet":"312 Constitution Place\nAustin, TX 78767",
  "BillingCity":"Austin","BillingState":"TX","BillingPostalCode":"78767","BillingCountryCode":"US",
  "CurrencyIsoCode":"USD","LastModifiedDate":"2024-01-02T03:04:05.000+0000"},
 {"attributes":{"type":"Account"},"Id":"0015g00000PERSoAAP","IsPersonAccount":true,"FirstName":"Jane","LastName":"Doe",
  "PersonEmail":"jane@example.com","BillingAddress":{"street":"1 Elm","city":"Leeds","state":"","postalCode":"LS1",
  "country":"United Kingdom","countryCode":"GB"}},
 {"attributes":{"type":"Account"},"Id":"0015g00000GERMaAAP","Name":"Name Only GmbH","BillingCountry":"Germany"}
]})";

constexpr std::string_view kSfOrder = R"({"attributes":{"type":"Order"},"Id":"8015g000000AbCd","OrderNumber":"00000100",
 "AccountId":"0015g00000ABCDeAAP","EffectiveDate":"2024-01-15","Status":"Activated","CurrencyIsoCode":"USD",
 "TotalAmount":160.25,"LastModifiedDate":"2024-01-15T10:00:00.000+0000",
 "OrderItems":{"totalSize":2,"done":true,"records":[
  {"attributes":{"type":"OrderItem"},"OrderItemNumber":"0000000001","Product2":{"ProductCode":"MAT-1","Name":"Widget"},
   "Description":"Widget","Quantity":3.0,"UnitPrice":50.0,"TotalPrice":150.0},
  {"attributes":{"type":"OrderItem"},"OrderItemNumber":"0000000002","Product2":{"ProductCode":"MAT-2"},
   "Description":"Bolt","Quantity":2.5,"UnitPrice":4.1}]}})";

TEST(SalesforceAdapterTest, IdNormalization) {
    EXPECT_EQ(salesforce::normalize_id("0015000000Gv7qJ"), "0015000000Gv7qJAAR");
    EXPECT_EQ(salesforce::normalize_id("0015000000Gv7qJAAR"), "0015000000Gv7qJAAR");
    EXPECT_FALSE(salesforce::normalize_id("0015000000Gv7qJAAA").has_value());  // wrong checksum
    EXPECT_FALSE(salesforce::normalize_id("0015000000gv7qJAAR").has_value());  // case changed: another record
    EXPECT_FALSE(salesforce::normalize_id("001500000").has_value());
    EXPECT_FALSE(salesforce::normalize_id("0015000000Gv7q-").has_value());
}

TEST(SalesforceAdapterTest, AccountsAndOrders) {
    IdentityMap ids;
    const Inbound accounts = salesforce::from_sobjects(kSfAccounts, ids, kReceived);
    ASSERT_EQ(accounts.events.size(), 2u) << dump(accounts.issues);
    EXPECT_EQ(accounts.rejected, 1u);
    EXPECT_NE(find_issue(accounts.issues, "country_code_required"), nullptr);  // "Germany" is not guessed
    const Customer& edge = entity<Customer>(accounts.events[0]);
    EXPECT_EQ(accounts.events[0].source.key, "0015g00000ABCDeAAP");  // 15 -> 18 characters
    EXPECT_EQ(edge.address->line1, "312 Constitution Place");
    EXPECT_EQ(edge.address->line2, "Austin, TX 78767");
    EXPECT_EQ(accounts.events[0].occurred_at.iso(), "2024-01-02T03:04:05.000Z");
    const Customer& jane = entity<Customer>(accounts.events[1]);
    EXPECT_EQ(jane.kind, PartyKind::person);
    EXPECT_EQ(jane.name, "Jane Doe");
    EXPECT_EQ(jane.address->country.code(), "GB");

    const Inbound orders = salesforce::from_sobjects(kSfOrder, ids, kReceived);
    ASSERT_TRUE(orders.ok()) << dump(orders.issues);
    const SalesOrder& o = entity<SalesOrder>(orders.events[0]);
    EXPECT_EQ(o.customer.value(), accounts.events[0].entity_id);  // 18-char AccountId = 15-char Id
    EXPECT_EQ(o.status, OrderStatus::open);
    EXPECT_EQ(o.lines[1].net_amount, money("10.25", "USD"));  // read-only TotalPrice absent: computed
    EXPECT_EQ(o.lines[1].line_number, 2u);

    std::string unknown_status(kSfOrder);
    unknown_status.replace(unknown_status.find("Activated"), 9, "Shipped");
    EXPECT_NE(find_issue(salesforce::from_sobjects(unknown_status, ids, kReceived).issues, "invalid_value"), nullptr);
    salesforce::Options custom;
    custom.order_status.emplace_back("Shipped", OrderStatus::fulfilled);
    EXPECT_TRUE(salesforce::from_sobjects(unknown_status, ids, kReceived, custom).ok());
}

TEST(SalesforceAdapterTest, ChangeDataCapture) {
    IdentityMap ids;
    const Inbound del = salesforce::from_change_event(
        R"({"data":{"schema":"x","payload":{"ChangeEventHeader":{"entityName":"Account","changeType":"DELETE",
           "recordIds":["0015g00000ABCDeAAP","0015g00000PERSoAAP"],"commitTimestamp":1704164645000}},"event":{"replayId":7}},
           "channel":"/data/AccountChangeEvent"})",
        ids, kReceived);
    ASSERT_TRUE(del.ok()) << dump(del.issues);
    ASSERT_EQ(del.events.size(), 2u);
    EXPECT_EQ(del.events[0].change, ChangeKind::deleted);
    EXPECT_EQ(del.events[0].occurred_at.iso(), "2024-01-02T03:04:05.000Z");
    EXPECT_EQ(del.events[0].entity_id, ids.find(EntityType::customer, SourceSystem::salesforce, "0015g00000ABCDeAAP"));

    const Inbound created = salesforce::from_change_event(
        R"({"ChangeEventHeader":{"entityName":"Account","changeType":"CREATE","recordIds":["0015g00000NEWaaAAH"],
           "commitTimestamp":1704164645000},"Name":"Fresh Co","BillingAddress":{"Street":"9 Pine","City":"Lyon",
           "PostalCode":"69001","CountryCode":"FR"},"CurrencyIsoCode":"EUR"})",
        ids, kReceived);
    ASSERT_TRUE(created.ok()) << dump(created.issues);
    EXPECT_EQ(entity<Customer>(created.events[0]).address->city, "Lyon");
    EXPECT_EQ(created.events[0].occurred_at.iso(), "2024-01-02T03:04:05.000Z");

    const Inbound updated = salesforce::from_change_event(
        R"({"ChangeEventHeader":{"entityName":"Account","changeType":"UPDATE","recordIds":["0015g00000NEWaaAAH"],
           "commitTimestamp":1704164645000,"changedFields":["Name"]},"Name":"Renamed Co"})",
        ids, kReceived);
    EXPECT_TRUE(updated.events.empty());
    EXPECT_NE(find_issue(updated.issues, "partial_change_requires_fetch"), nullptr);
}

TEST(SalesforceAdapterTest, OutboundRefusesWhatSalesforceCannotHold) {
    IdentityMap ids;
    const Inbound orders = salesforce::from_sobjects(kSfOrder, ids, kReceived);
    ASSERT_TRUE(orders.ok());
    SalesOrder o = entity<SalesOrder>(orders.events[0]);
    const Translated<std::string> tree = salesforce::order_to_sobject_tree(o, ids);
    ASSERT_TRUE(tree.ok()) << dump(tree.issues);
    EXPECT_EQ(tree.value->find("TotalAmount"), std::string::npos);  // read-only fields are not written
    EXPECT_EQ(tree.value->find("OrderItemNumber"), std::string::npos);
    o.lines[0].quantity.unit = UnitOfMeasure::kilogram;
    EXPECT_NE(find_issue(salesforce::order_to_sobject_tree(o, ids).issues, "unsupported_unit"), nullptr);
    Customer person = entity<Customer>(salesforce::from_sobjects(kSfAccounts, ids, kReceived).events[1]);
    EXPECT_NE(find_issue(salesforce::account_to_sobject(person, ids).issues, "person_accounts_not_configured"), nullptr);
}

// --- Gateway: one identity space across systems --------------------------------------------

TEST(GatewayTest, SalesforceOrderFlowsToSapOnceTheCustomerIsLinked) {
    IdentityMap ids;
    GatewayOptions options;
    options.idoc_control.docnum = "7";
    options.idoc_control.created = kReceived;
    AdapterGateway gateway(ids, options);

    const Inbound customer = gateway.ingest({PayloadFormat::sap_odata_business_partner, kSapPartners, {}, kReceived});
    ASSERT_EQ(customer.events.size(), 2u);
    const Inbound order = gateway.ingest({PayloadFormat::salesforce_sobject, kSfOrder, {}, kReceived});
    ASSERT_TRUE(order.ok()) << dump(order.issues);

    // The Salesforce account is not yet known to be SAP business partner 1000123.
    const Translated<OutboundPayload> unlinked = gateway.render(order.events[0], PayloadFormat::sap_idoc);
    ASSERT_NE(find_issue(unlinked.issues, "unmapped_reference"), nullptr);

    // MDM match: the Salesforce account IS the SAP partner. Link SAP's key to the canonical
    // customer that Salesforce's account resolved to.
    const std::string sf_customer = entity<SalesOrder>(order.events[0]).customer.value();
    ASSERT_FALSE(ids.link(EntityType::customer, sf_customer, SourceSystem::sap_s4hana, "1000999"));
    const Translated<OutboundPayload> idoc = gateway.render(order.events[0], PayloadFormat::sap_idoc);
    ASSERT_TRUE(idoc.ok()) << dump(idoc.issues);
    EXPECT_NE(idoc.value->body.find("<PARTN>0001000999</PARTN>"), std::string::npos);
    EXPECT_EQ(idoc.value->content_type, "application/xml");
    const Translated<OutboundPayload> odata = gateway.render(order.events[0], PayloadFormat::sap_odata_sales_order);
    ASSERT_TRUE(odata.ok()) << dump(odata.issues);
    EXPECT_NE(odata.value->body.find(R"("SoldToParty":"1000999")"), std::string::npos);
    EXPECT_NE(odata.value->body.find(R"("PurchaseOrderByCustomer":"00000100")"), std::string::npos);

    EXPECT_NE(find_issue(gateway.render(order.events[0], PayloadFormat::workday_get_workers).issues, "unsupported_format"),
              nullptr);
    EXPECT_EQ(gateway.stats().messages, 2u);
    EXPECT_EQ(gateway.stats().events, 3u);
    EXPECT_EQ(gateway.stats().rejected_records, 1u);
    EXPECT_EQ(gateway.stats().rendered, 2u);
}

}  // namespace
}  // namespace blackbox::adapters
