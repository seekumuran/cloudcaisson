#pragma once

// bb-adapters / source: the one thing that is genuinely generic across every ingestion path
// in CloudCaisson.
//
// What "generic" can honestly mean here: CloudCaisson ingests two shapes of external data that
// do not belong in one semantic model.
//
//   - Enterprise master/transactional data (SAP, Oracle, Workday, Salesforce) has an obvious
//     common target: the Canonical Data Model (cdm.hpp) - Customer, SalesOrder, Worker,
//     SupplierInvoice, Product, .... Translating all of them into one typed CDM is honest
//     generality.
//   - Tabular / time-series data (NSE end-of-day bhavcopy, sensor telemetry, ...) has no such
//     common target. Forcing an equity bar or a sensor reading into Customer/SalesOrder shaped
//     fields would be a category error, not generalization.
//
// So the Adapter interface below is deliberately shallow: it standardizes the *shape* of
// ingestion (bytes + a source name go in; a flat set of named fields per row, plus Issues,
// come out) without inventing a shared business meaning for what those fields are. Record is
// intentionally not a new canonical model: it carries no business semantics, only values and
// their names.
//
// What stays domain-specific (see docs/ARCHITECTURE.md, "Generic ingestion"): the CDM itself,
// every vendor translator's field mapping, NSE's EquityBar/SQL/NL2SQL stack, and the meaning of
// any one Record's fields.

#include "blackbox/adapters/types.hpp"

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace blackbox::adapters {

/// One field's value in a generic record. No business meaning is attached to any variant.
using FieldValue = std::variant<std::monostate, std::int64_t, double, std::string>;

[[nodiscard]] std::string to_string(const FieldValue& value);

/// A flat, ordered bag of named fields: one row of whatever the source adapter ingested.
/// `std::less<>` keeps iteration order sorted and allows heterogeneous (string_view) lookup.
using Record = std::map<std::string, FieldValue, std::less<>>;

/// The result of ingesting one unit of raw input (a file, a message, a batch).
struct IngestResult {
    std::vector<Record> records;
    Issues issues;  ///< Row-level and file-level problems; a bad row is dropped, not fatal.

    [[nodiscard]] bool ok() const noexcept { return !has_errors(issues); }
};

/// The seam every ingestion path can be driven through, independent of its domain. An Adapter
/// does not interpret its Records; it only parses, validates, and hands back what it could
/// read plus what it could not (as Issues).
class Adapter {
public:
    virtual ~Adapter() = default;

    /// A short, stable identifier ("nse.bhavcopy", "sensor.csv").
    [[nodiscard]] virtual std::string_view name() const = 0;

    /// Parses `raw` (the full contents of one input unit) into Records. `source` names it in
    /// Issue paths ("<source>:<line>:<column>", a file name, a message id, ...).
    [[nodiscard]] virtual IngestResult ingest(std::string_view raw, std::string_view source) const = 0;
};

}  // namespace blackbox::adapters
