#include "blackbox/adapters/gateway.hpp"

#include "blackbox/adapters/workday.hpp"

#include <span>
#include <type_traits>
#include <utility>

namespace blackbox::adapters {

namespace {

template <typename T>
Translated<OutboundPayload> wrap(Translated<T> in, std::string_view content_type) {
    Translated<OutboundPayload> out;
    out.issues = std::move(in.issues);
    if (in.value) {
        OutboundPayload p;
        if constexpr (std::is_same_v<T, std::string>) {
            p.body = std::move(*in.value);
        } else {
            p.body = std::move(in.value->invoices_csv);
            p.attachment = std::move(in.value->lines_csv);
        }
        p.content_type = std::string(content_type);
        out.value = std::move(p);
    }
    return out;
}

}  // namespace

std::string_view to_string(PayloadFormat format) noexcept {
    switch (format) {
        case PayloadFormat::sap_odata_business_partner: return "sap_odata_business_partner";
        case PayloadFormat::sap_odata_sales_order: return "sap_odata_sales_order";
        case PayloadFormat::sap_idoc: return "sap_idoc";
        case PayloadFormat::oracle_rest_account: return "oracle_rest_account";
        case PayloadFormat::oracle_rest_sales_order: return "oracle_rest_sales_order";
        case PayloadFormat::oracle_fbdi_ap_invoice: return "oracle_fbdi_ap_invoice";
        case PayloadFormat::workday_get_workers: return "workday_get_workers";
        case PayloadFormat::salesforce_sobject: return "salesforce_sobject";
        case PayloadFormat::salesforce_change_event: return "salesforce_change_event";
    }
    return "unknown";
}

SourceSystem system_of(PayloadFormat format) noexcept {
    switch (format) {
        case PayloadFormat::sap_odata_business_partner:
        case PayloadFormat::sap_odata_sales_order:
        case PayloadFormat::sap_idoc: return SourceSystem::sap_s4hana;
        case PayloadFormat::oracle_rest_account:
        case PayloadFormat::oracle_rest_sales_order:
        case PayloadFormat::oracle_fbdi_ap_invoice: return SourceSystem::oracle_fusion;
        case PayloadFormat::workday_get_workers: return SourceSystem::workday;
        case PayloadFormat::salesforce_sobject:
        case PayloadFormat::salesforce_change_event: return SourceSystem::salesforce;
    }
    return SourceSystem::blackbox;
}

Inbound AdapterGateway::ingest(const InboundMessage& m) {
    Inbound out;
    switch (m.format) {
        case PayloadFormat::sap_odata_business_partner:
            out = sap::business_partners_from_odata(m.payload, ids_, m.received_at);
            break;
        case PayloadFormat::sap_odata_sales_order: out = sap::sales_orders_from_odata(m.payload, ids_, m.received_at); break;
        case PayloadFormat::sap_idoc: out = sap::from_idoc(m.payload, ids_, options_.idoc); break;
        case PayloadFormat::oracle_rest_account: out = oracle::accounts_from_rest(m.payload, ids_, m.received_at); break;
        case PayloadFormat::oracle_rest_sales_order:
            out = oracle::sales_orders_from_rest(m.payload, ids_, m.received_at);
            break;
        case PayloadFormat::oracle_fbdi_ap_invoice:
            out = oracle::ap_invoices_from_fbdi(oracle::FbdiApInvoices{std::string(m.payload), std::string(m.attachment)},
                                                ids_, m.received_at);
            break;
        case PayloadFormat::workday_get_workers:
            out = workday::workers_from_get_workers(m.payload, ids_, m.received_at);
            break;
        case PayloadFormat::salesforce_sobject:
            out = salesforce::from_sobjects(m.payload, ids_, m.received_at, options_.salesforce);
            break;
        case PayloadFormat::salesforce_change_event:
            out = salesforce::from_change_event(m.payload, ids_, m.received_at, options_.salesforce);
            break;
        default:
            add_error(out.issues, "unsupported_format", "", "unknown payload format");
            break;
    }
    ++stats_.messages;
    stats_.events += out.events.size();
    stats_.rejected_records += out.rejected;
    if (!(out.ok())) {
        ++stats_.failed_messages;
    }
    const auto index = static_cast<std::size_t>(m.format);
    if (index < kPayloadFormats) {
        ++stats_.by_format[index];
    }
    return out;
}

Translated<OutboundPayload> AdapterGateway::render(const Event& event, PayloadFormat format) {
    Translated<OutboundPayload> out;
    if (event.change != ChangeKind::upserted || !event.entity) {
        add_error(out.issues, "unsupported_format", "", "only upserted entities can be rendered");
        return out;
    }
    const Entity& entity = *event.entity;
    const auto unsupported = [&] {
        Translated<OutboundPayload> r;
        add_error(r.issues, "unsupported_format", "",
                  std::string(to_string(format)) + " does not carry a " + std::string(to_string(event.entity_type)));
        return r;
    };
    const auto* customer = std::get_if<Customer>(&entity);
    const auto* order = std::get_if<SalesOrder>(&entity);
    const auto* worker = std::get_if<Worker>(&entity);
    const auto* invoice = std::get_if<SupplierInvoice>(&entity);
    switch (format) {
        case PayloadFormat::sap_odata_business_partner:
            out = customer ? wrap(sap::business_partner_to_odata(*customer, ids_), "application/json") : unsupported();
            break;
        case PayloadFormat::sap_odata_sales_order:
            out = order ? wrap(sap::sales_order_to_odata(*order, ids_), "application/json") : unsupported();
            break;
        case PayloadFormat::sap_idoc:
            if (customer) {
                out = wrap(sap::customer_to_debmas(*customer, ids_, options_.idoc_control), "application/xml");
            } else if (order) {
                out = wrap(sap::sales_order_to_orders05(*order, ids_, options_.idoc_control), "application/xml");
            } else {
                out = unsupported();
            }
            break;
        case PayloadFormat::oracle_rest_account:
            out = customer ? wrap(oracle::account_to_rest(*customer, ids_), "application/json") : unsupported();
            break;
        case PayloadFormat::oracle_rest_sales_order:
            out = order ? wrap(oracle::sales_order_to_rest(*order, ids_), "application/json") : unsupported();
            break;
        case PayloadFormat::oracle_fbdi_ap_invoice:
            out = invoice ? wrap(oracle::ap_invoices_to_fbdi(std::span<const SupplierInvoice>(invoice, 1),
                                                             options_.fbdi_source),
                                 "text/csv")
                          : unsupported();
            break;
        case PayloadFormat::workday_get_workers:
            out = worker ? wrap(workday::worker_to_get_workers(*worker, ids_), "application/xml") : unsupported();
            break;
        case PayloadFormat::salesforce_sobject:
            if (customer) {
                out = wrap(salesforce::account_to_sobject(*customer, ids_, options_.salesforce), "application/json");
            } else if (order) {
                out = wrap(salesforce::order_to_sobject_tree(*order, ids_, options_.salesforce), "application/json");
            } else {
                out = unsupported();
            }
            break;
        case PayloadFormat::salesforce_change_event:
            add_error(out.issues, "unsupported_format", "", "change events are produced by Salesforce, not sent to it");
            break;
        default: out = unsupported(); break;
    }
    if (out.ok()) {
        ++stats_.rendered;
    }
    return out;
}

}  // namespace blackbox::adapters
