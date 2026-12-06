#pragma once

// AdapterGateway: one entry point in front of the vendor adapters.
//
//   ingest(message)        vendor payload  -> unified CloudCaisson events (+ per-record issues)
//   render(event, format)  CloudCaisson event  -> vendor payload for that format
//
// The gateway owns no translation logic; it dispatches on PayloadFormat, shares one
// IdentityMap across all systems (so a Salesforce order can reference a customer that first
// arrived from SAP, once the two are linked), and keeps counts. It is not thread-safe: hosts
// serialize calls, as with the saga engine.

#include "blackbox/adapters/cdm.hpp"
#include "blackbox/adapters/identity.hpp"
#include "blackbox/adapters/oracle.hpp"
#include "blackbox/adapters/salesforce.hpp"
#include "blackbox/adapters/sap.hpp"

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

namespace blackbox::adapters {

enum class PayloadFormat : std::uint8_t {
    sap_odata_business_partner = 0,
    sap_odata_sales_order,
    sap_idoc,
    oracle_rest_account,
    oracle_rest_sales_order,
    oracle_fbdi_ap_invoice,
    workday_get_workers,
    salesforce_sobject,
    salesforce_change_event,
};
inline constexpr std::size_t kPayloadFormats = 9;
[[nodiscard]] std::string_view to_string(PayloadFormat format) noexcept;
[[nodiscard]] SourceSystem system_of(PayloadFormat format) noexcept;

struct InboundMessage {
    PayloadFormat format{PayloadFormat::salesforce_sobject};
    std::string_view payload;
    std::string_view attachment;  ///< FBDI: the lines CSV (payload is the invoices CSV).
    Timestamp received_at;
};

struct OutboundPayload {
    std::string body;
    std::string attachment;  ///< FBDI: the lines CSV.
    std::string content_type;
};

struct GatewayOptions {
    sap::IdocOptions idoc;
    sap::IdocControl idoc_control;
    salesforce::Options salesforce;
    std::string fbdi_source{"BLACKBOX"};
};

struct GatewayStats {
    std::uint64_t messages{0};
    std::uint64_t events{0};
    std::uint64_t rejected_records{0};
    std::uint64_t failed_messages{0};  ///< Messages with at least one error.
    std::uint64_t rendered{0};
    std::array<std::uint64_t, kPayloadFormats> by_format{};
};

class AdapterGateway {
public:
    explicit AdapterGateway(IdentityMap& ids, GatewayOptions options = {}) : ids_(ids), options_(std::move(options)) {}

    [[nodiscard]] Inbound ingest(const InboundMessage& message);
    /// The entity of an upserted event in `format`. unsupported_format if the format does not
    /// carry that entity type; deleted events cannot be rendered.
    [[nodiscard]] Translated<OutboundPayload> render(const Event& event, PayloadFormat format);

    [[nodiscard]] const GatewayStats& stats() const noexcept { return stats_; }
    [[nodiscard]] GatewayOptions& options() noexcept { return options_; }

private:
    IdentityMap& ids_;
    GatewayOptions options_;
    GatewayStats stats_;
};

}  // namespace blackbox::adapters
