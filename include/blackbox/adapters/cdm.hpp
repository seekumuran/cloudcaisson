#pragma once

// The Canonical Enterprise Data Model (CDM) and the unified CloudCaisson event.
//
// Entities are plain, strongly typed values. They name no vendor concept: an SAP business
// partner, an Oracle account and a Salesforce Account are all a Customer, and which system a
// record came from lives only in the Event's SourceRef and in the IdentityMap (identity.hpp).
//
// validate() checks business invariants that every adapter relies on (an order's lines are in
// the order's currency and add up, a terminated worker has a termination date, ...). Adapters
// run it on every entity they produce or consume.
//
// Events. Every inbound translation produces Events: a CloudEvents 1.0-shaped envelope with
//   type     "blackbox.cdm.<entity>.<upserted|deleted>"
//   source   the originating system and object ("sap_s4hana/A_SalesOrder")
//   subject  the canonical entity id
//   time     when the change happened in the source system (UTC)
//   id       SHA-256 (hex) of the canonical binary encoding of everything above plus the
//            entity: translating the same source record twice yields the same id, so
//            consumers can de-duplicate redeliveries.
// encode_event()/decode_event() are the binary form (CRC-32C framed); to_cloudevent_json() is
// the structured-mode JSON form.
//
// Binary layout (little-endian):
//   "BBXE" | u32 total size | u32 CRC-32C of bytes [12, size) | u8 version (1) | u8 entity type
//   | u8 change | u8 has entity | str id | str entity id | u8 system | str object | str key
//   | i64 occurred_at ms | [entity]
// where str is u32 length + bytes.

#include "blackbox/adapters/types.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <variant>
#include <vector>

namespace blackbox::adapters {

enum class SourceSystem : std::uint8_t {
    blackbox = 0,
    sap_s4hana = 1,
    oracle_fusion = 2,
    workday = 3,
    salesforce = 4,
};
inline constexpr std::uint8_t kMaxSourceSystem = 4;
[[nodiscard]] std::string_view to_string(SourceSystem system) noexcept;

/// Where a record lives in a source system.
struct SourceRef {
    SourceSystem system{SourceSystem::blackbox};
    std::string object;  ///< The vendor object or message type ("A_SalesOrder", "ORDERS05", "Account").
    std::string key;     ///< The record's key in that system, normalized by the adapter.

    bool operator==(const SourceRef&) const = default;
};

// --- Entities -----------------------------------------------------------------------------

struct PostalAddress {
    std::string line1;
    std::string line2;
    std::string city;
    std::string region;
    std::string postal_code;
    CountryCode country;

    bool operator==(const PostalAddress&) const = default;
};

enum class PartyKind : std::uint8_t { organization = 0, person = 1 };

struct Customer {
    CustomerId id;
    std::string name;
    PartyKind kind{PartyKind::organization};
    std::optional<PostalAddress> address;
    std::optional<EmailAddress> email;
    std::optional<CurrencyCode> currency;  ///< Preferred billing currency.
    bool blocked{false};                   ///< Not to be transacted with.

    bool operator==(const Customer&) const = default;
};

enum class OrderStatus : std::uint8_t { draft = 0, open = 1, fulfilled = 2, cancelled = 3 };
[[nodiscard]] std::string_view to_string(OrderStatus status) noexcept;

struct OrderLine {
    std::uint32_t line_number{0};
    ProductId product;
    std::string description;
    Quantity quantity;
    Money unit_price;
    Money net_amount;  ///< unit_price x quantity, exactly.

    bool operator==(const OrderLine&) const = default;
};

struct SalesOrder {
    SalesOrderId id;
    std::string order_number;  ///< The number people quote (SAP document number, Salesforce OrderNumber).
    CustomerId customer;
    Date order_date;
    OrderStatus status{OrderStatus::open};
    CurrencyCode currency;
    std::vector<OrderLine> lines;

    /// The sum of the lines' net amounts (nullopt on overflow or a currency mismatch).
    [[nodiscard]] std::optional<Money> total() const noexcept;
    bool operator==(const SalesOrder&) const = default;
};

enum class EmploymentStatus : std::uint8_t { active = 0, on_leave = 1, terminated = 2 };
[[nodiscard]] std::string_view to_string(EmploymentStatus status) noexcept;

struct Worker {
    WorkerId id;
    std::string employee_number;  ///< The number HR and payroll quote.
    std::string given_name;
    std::string family_name;
    std::optional<EmailAddress> work_email;
    Date hire_date;
    std::optional<Date> termination_date;
    EmploymentStatus status{EmploymentStatus::active};
    std::string job_title;
    CountryCode work_country;
    std::string cost_center;

    bool operator==(const Worker&) const = default;
};

struct InvoiceLine {
    std::uint32_t line_number{0};
    std::string description;
    Money amount;
    std::string distribution_account;  ///< GL combination, e.g. "101.10.60100.000".

    bool operator==(const InvoiceLine&) const = default;
};

struct SupplierInvoice {
    SupplierInvoiceId id;
    std::string invoice_number;
    std::string supplier_number;
    std::string supplier_name;
    std::string business_unit;
    Date invoice_date;
    Money total;  ///< Must equal the sum of the lines.
    std::string description;
    std::vector<InvoiceLine> lines;

    bool operator==(const SupplierInvoice&) const = default;
};

enum class EntityType : std::uint8_t { customer = 1, sales_order = 2, worker = 3, supplier_invoice = 4 };
inline constexpr std::uint8_t kMaxEntityType = 4;
[[nodiscard]] std::string_view to_string(EntityType type) noexcept;

using Entity = std::variant<Customer, SalesOrder, Worker, SupplierInvoice>;
[[nodiscard]] EntityType entity_type(const Entity& entity) noexcept;
[[nodiscard]] const std::string& entity_id(const Entity& entity) noexcept;

/// Business invariants. Paths are CDM field paths ("lines[1].net_amount").
[[nodiscard]] Issues validate(const Customer& customer);
[[nodiscard]] Issues validate(const SalesOrder& order);
[[nodiscard]] Issues validate(const Worker& worker);
[[nodiscard]] Issues validate(const SupplierInvoice& invoice);
[[nodiscard]] Issues validate(const Entity& entity);

// --- Events -------------------------------------------------------------------------------

enum class ChangeKind : std::uint8_t { upserted = 1, deleted = 2 };

struct Event {
    std::string id;  ///< SHA-256 hex of the canonical encoding (make_event fills it).
    EntityType entity_type{EntityType::customer};
    ChangeKind change{ChangeKind::upserted};
    std::string entity_id;  ///< Canonical id.
    SourceRef source;
    Timestamp occurred_at;
    std::optional<Entity> entity;  ///< Present for upserted, absent for deleted.

    /// "blackbox.cdm.<entity>.<change>".
    [[nodiscard]] std::string type() const;
    bool operator==(const Event&) const = default;
};

[[nodiscard]] Event make_upsert_event(Entity entity, SourceRef source, Timestamp occurred_at);
[[nodiscard]] Event make_delete_event(EntityType type, std::string entity_id, SourceRef source, Timestamp occurred_at);
/// The id an event must carry (its content hash).
[[nodiscard]] std::string compute_event_id(const Event& event);

[[nodiscard]] std::vector<std::byte> encode_event(const Event& event);
/// corrupt_event on a bad frame, checksum, layout, value, or an id that does not match.
std::error_code decode_event(std::span<const std::byte> bytes, Event& out);

/// CloudEvents 1.0 structured-mode JSON, with the entity as "data".
[[nodiscard]] std::string to_cloudevent_json(const Event& event);

/// The result of translating one inbound vendor document. A document may hold many records;
/// each record that translates and validates becomes an event, each one that does not is
/// reported in `issues` (by path) and produces nothing. There is no partial record.
struct Inbound {
    std::vector<Event> events;
    Issues issues;
    std::size_t rejected{0};  ///< Records that produced no event.

    [[nodiscard]] bool ok() const noexcept { return !has_errors(issues); }
};

}  // namespace blackbox::adapters
