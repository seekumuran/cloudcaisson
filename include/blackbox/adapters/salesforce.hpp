#pragma once

// Salesforce anti-corruption adapter.
//
// sObject REST JSON: a single record, a query result ({"records": [...]}) or an sObject Tree;
// each record is dispatched on attributes.type:
//   Account  <-> Customer   (business accounts; person accounts via IsPersonAccount or the
//                            configured person-account RecordTypeId)
//   Order    <-> SalesOrder (with OrderItems; Product2 is matched by a configurable code field)
// Change Data Capture events (the payload with its ChangeEventHeader, bare or wrapped as
// {"data": {"payload": ...}} / {"payload": ...}):
//   DELETE   -> a deleted event per record id
//   CREATE   -> translated like an sObject (all fields are present on create)
//   UPDATE, UNDELETE, GAP_*  -> partial_change_requires_fetch: they carry only changed fields,
//               so the full record must be fetched and ingested as an sObject; a partial record
//               is never turned into a CDM entity.
//
// Translations that are easy to get wrong:
//   - Ids are case-sensitive 15-character ids or 18-character ids with a checksum suffix;
//     both are normalized to the 18-character form (normalize_id), so the two spellings of
//     one record are one identity. A wrong checksum is rejected.
//   - Countries: only BillingCountryCode / countryCode is accepted. A free-text BillingCountry
//     ("Germany") is refused rather than guessed (country_code_required).
//   - BillingStreet is multi-line: its first line is line1, the rest line2.
//   - Currency: CurrencyIsoCode, or Options::default_currency for single-currency orgs; with
//     neither, an order is refused.
//   - Order line numbers: OrderItemNumber when present (it is read-only); otherwise lines are
//     numbered by position, so outbound orders must be numbered 1..n.
//   - Read-only fields (OrderNumber, TotalAmount, TotalPrice, OrderItemNumber) are never
//     written. The CDM order number travels as OrderReferenceNumber.
//   - Salesforce has no units of measure: inbound quantities are "each", and outbound lines
//     in any other unit are refused.

#include "blackbox/adapters/cdm.hpp"
#include "blackbox/adapters/identity.hpp"

#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace blackbox::adapters::salesforce {

/// The 18-character form of a 15- or 18-character Salesforce id; nullopt if malformed or if
/// an 18-character id's checksum does not match.
[[nodiscard]] std::optional<std::string> normalize_id(std::string_view id);

struct Options {
    /// Order Status picklist values. The first entry for a status is the one written.
    std::vector<std::pair<std::string, OrderStatus>> order_status{{"Draft", OrderStatus::draft},
                                                                  {"Activated", OrderStatus::open},
                                                                  {"Fulfilled", OrderStatus::fulfilled},
                                                                  {"Cancelled", OrderStatus::cancelled}};
    std::string product_code_field{"ProductCode"};  ///< Product2 field holding the CDM product id.
    std::optional<CurrencyCode> default_currency;   ///< For orgs without multi-currency.
    std::optional<std::string> person_account_record_type_id;
};

[[nodiscard]] Inbound from_sobjects(std::string_view json, IdentityMap& ids, Timestamp received_at,
                                    const Options& options = {});
[[nodiscard]] Inbound from_change_event(std::string_view json, IdentityMap& ids, Timestamp received_at,
                                        const Options& options = {});

/// An Account sObject body (with its Id when the account exists in Salesforce).
[[nodiscard]] Translated<std::string> account_to_sobject(const Customer& customer, const IdentityMap& ids,
                                                         const Options& options = {});
/// An Order sObject Tree body with its OrderItems.
[[nodiscard]] Translated<std::string> order_to_sobject_tree(const SalesOrder& order, const IdentityMap& ids,
                                                            const Options& options = {});

}  // namespace blackbox::adapters::salesforce
