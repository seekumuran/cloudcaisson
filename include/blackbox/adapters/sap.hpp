#pragma once

// SAP S/4HANA anti-corruption adapter.
//
// OData (JSON, V2 "d" envelopes and V4 "value" collections):
//   API_BUSINESS_PARTNER  A_BusinessPartner (+ to_BusinessPartnerAddress, to_EmailAddress)
//                         <-> Customer
//   API_SALES_ORDER_SRV   A_SalesOrder (+ to_Item) <-> SalesOrder
// IDoc (IDoc-XML, possibly several IDOCs per document):
//   DEBMAS06/07 (MESTYP DEBMAS), segment E1KNA1M <-> Customer
//   ORDERS05 (MESTYP ORDERS), E1EDK01/E1EDK03/E1EDKA1/E1EDP01/E1EDP19/E1EDS01 <-> SalesOrder
//
// Translations that are easy to get wrong:
//   - Keys: SAP numeric keys travel with leading zeros in IDocs (KUNNR "0001000123") and
//     without them in OData ("1000123"). Keys are normalized without leading zeros, so both
//     resolve to one canonical record, and padded again (10 digits) when writing IDocs.
//   - Units: OData carries SAP's commercial (language-dependent, English) units ("PC"), IDocs
//     carry ISO units ("PCE"). Both map to the CDM's UN/ECE codes.
//   - Prices: a price per N units (NetPriceQuantity / PEINH != 1) is refused rather than
//     divided, and totals stated by SAP (TotalNetAmount, E1EDS01 SUMID 002) must match the lines.
//   - Status: OverallSDProcessStatus A/B -> open, C -> fulfilled; a rejection status of C (or
//     E1EDK01 ACTION 003) -> cancelled. SAP has no draft sales orders: writing one is refused.
//   - IDoc control dates (CREDAT/CRETIM) are in the sender's local time; IdocOptions states
//     its UTC offset, because local times are never guessed.
//   - Deletions: DEBMAS with MSGFN 003 or LOEVM "X" becomes a deleted event.
// Fields SAP cannot hold (e.g. a customer's currency or email on DEBMAS) are reported as
// field_not_supported warnings when writing, never dropped silently.

#include "blackbox/adapters/cdm.hpp"
#include "blackbox/adapters/identity.hpp"

#include <cstddef>
#include <string>
#include <string_view>

namespace blackbox::adapters::sap {

/// Strips the leading zeros of an all-digit key ("0001000123" -> "1000123"); others unchanged.
[[nodiscard]] std::string normalize_key(std::string_view key);
/// Left-pads an all-digit key with zeros to `width`; others unchanged.
[[nodiscard]] std::string pad_key(std::string_view key, std::size_t width);

[[nodiscard]] Inbound business_partners_from_odata(std::string_view json, IdentityMap& ids, Timestamp received_at);
[[nodiscard]] Translated<std::string> business_partner_to_odata(const Customer& customer, const IdentityMap& ids);

[[nodiscard]] Inbound sales_orders_from_odata(std::string_view json, IdentityMap& ids, Timestamp received_at);
[[nodiscard]] Translated<std::string> sales_order_to_odata(const SalesOrder& order, const IdentityMap& ids);

struct IdocOptions {
    int sender_utc_offset_minutes{0};  ///< The sending system's offset from UTC (CREDAT/CRETIM).
};

/// EDI_DC40 values for IDocs CloudCaisson sends into SAP.
struct IdocControl {
    std::string docnum;            ///< Up to 16 digits.
    std::string sender_port{"BLACKBOX"};
    std::string sender_partner{"BLACKBOX"};
    std::string receiver_port{"SAPS4H"};
    std::string receiver_partner{"S4HCLNT100"};
    Timestamp created;
    int receiver_utc_offset_minutes{0};  ///< CREDAT/CRETIM are written in the receiver's local time.
};

/// Every IDOC in an IDoc-XML document (DEBMAS -> Customer, ORDERS -> SalesOrder).
[[nodiscard]] Inbound from_idoc(std::string_view xml, IdentityMap& ids, const IdocOptions& options = {});
[[nodiscard]] Translated<std::string> customer_to_debmas(const Customer& customer, const IdentityMap& ids,
                                                         const IdocControl& control);
[[nodiscard]] Translated<std::string> sales_order_to_orders05(const SalesOrder& order, const IdentityMap& ids,
                                                              const IdocControl& control);

}  // namespace blackbox::adapters::sap
