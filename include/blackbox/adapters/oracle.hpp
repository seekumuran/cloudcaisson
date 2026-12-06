#pragma once

// Oracle Fusion Cloud anti-corruption adapter.
//
// REST (JSON, single resources or {"items": [...]} collections; child collections as arrays
// or {"items": [...]}):
//   crmRestApi accounts           PartyNumber, OrganizationName, PrimaryAddress, EmailAddress,
//                                 CurrencyCode, PartyStatus (A/I), LastUpdateDate <-> Customer
//   salesOrdersForOrderHub        OrderNumber, BuyingPartyNumber, TransactionalCurrencyCode,
//                                 TransactionOn, StatusCode, LastUpdateDate, lines <-> SalesOrder
// FBDI (File-Based Data Import) for Payables invoices: the header-less, positional CSVs of the
// ApInvoicesInterface / ApInvoiceLinesInterface templates <-> SupplierInvoice. Columns are
// pinned below (kFbdiInvoiceColumns, kFbdiLineColumns); they are the leading columns of the
// template, which must be the template version the target pod expects. Dates are YYYY/MM/DD.
//
// Translations that are easy to get wrong:
//   - Customers are identified by PartyNumber, which is also what orders reference as
//     BuyingPartyNumber, so an order resolves to the same canonical customer as the account.
//   - The order date is the date part of TransactionOn as Oracle wrote it (the seller's
//     calendar day), not that instant converted to UTC.
//   - Status codes: DOO_DRAFT/DRAFT -> draft, OPEN/DOO_OPEN/PROCESSING -> open,
//     CLOSED/DOO_CLOSED -> fulfilled, CANCELED/DOO_CANCELED -> cancelled.
//   - Units: Oracle UOM codes (Ea, KG, G, L, M, HR, BOX, PAL), case-insensitive.
//   - Accounts are organizations; a person customer is refused (persons are contacts).
//   - An FBDI invoice is keyed "<supplier number>:<invoice number>" (invoice numbers are only
//     unique per supplier); INVOICE_AMOUNT must equal the sum of its lines.

#include "blackbox/adapters/cdm.hpp"
#include "blackbox/adapters/identity.hpp"

#include <array>
#include <span>
#include <string>
#include <string_view>

namespace blackbox::adapters::oracle {

inline constexpr std::array<std::string_view, 12> kFbdiInvoiceColumns = {
    "INVOICE_ID",   "OPERATING_UNIT", "SOURCE",           "INVOICE_NUM",           "INVOICE_AMOUNT", "INVOICE_DATE",
    "VENDOR_NAME",  "VENDOR_NUM",     "VENDOR_SITE_CODE", "INVOICE_CURRENCY_CODE", "PAYMENT_CURRENCY_CODE",
    "DESCRIPTION"};
inline constexpr std::array<std::string_view, 9> kFbdiLineColumns = {
    "INVOICE_ID", "LINE_NUMBER",              "LINE_TYPE_LOOKUP_CODE", "AMOUNT", "QUANTITY_INVOICED", "UNIT_PRICE",
    "UOM_CODE",   "DESCRIPTION",              "DIST_CODE_CONCATENATED"};

[[nodiscard]] Inbound accounts_from_rest(std::string_view json, IdentityMap& ids, Timestamp received_at);
[[nodiscard]] Translated<std::string> account_to_rest(const Customer& customer, const IdentityMap& ids);

[[nodiscard]] Inbound sales_orders_from_rest(std::string_view json, IdentityMap& ids, Timestamp received_at);
[[nodiscard]] Translated<std::string> sales_order_to_rest(const SalesOrder& order, const IdentityMap& ids);

struct FbdiApInvoices {
    std::string invoices_csv;  ///< ApInvoicesInterface.csv
    std::string lines_csv;     ///< ApInvoiceLinesInterface.csv

    bool operator==(const FbdiApInvoices&) const = default;
};

/// FBDI files carry no change time: every event is stamped `received_at`.
[[nodiscard]] Inbound ap_invoices_from_fbdi(const FbdiApInvoices& files, IdentityMap& ids, Timestamp received_at);
/// Writes the invoices as one FBDI load; INVOICE_IDs are assigned 1..n in order.
[[nodiscard]] Translated<FbdiApInvoices> ap_invoices_to_fbdi(std::span<const SupplierInvoice> invoices,
                                                             std::string_view source = "BLACKBOX");

}  // namespace blackbox::adapters::oracle
