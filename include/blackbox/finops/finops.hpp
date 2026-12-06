#pragma once

// bb-finops: unit economics on top of the metering core (meter.hpp).
//
//   * Exact pricing. A PriceSheet gives one decimal rate per metric and quantum:
//
//       cpu_second                  per 10^9 cpu_ns          (one vCPU-second)
//       io_read_gb / io_write_gb    per 10^9 bytes           (decimal GB)
//       net_rx_gb / net_tx_gb       per 10^9 bytes
//       io_read_million_ops /
//       io_write_million_ops /
//       io_million_syncs            per 10^6 operations
//       prompt_million_tokens /
//       completion_million_tokens   per 10^6 tokens
//
//     Every quantum is a power of ten, so units x rate is a terminating decimal: costs are
//     computed exactly as integers of 10^-21 currency units (Cost) and only ever rounded when
//     printed with an explicit number of places (half-even). Sums of costs equal the cost of
//     summed usage, to the last digit. Arithmetic overflow (beyond ~3.4 * 10^17 currency
//     units) is detected and reported, never wrapped.
//
//   * Metered I/O decorators for the storage and runtime byte paths: LogStorage (bb-storage redo
//     logs, the bb-hitl approval log, LSM files), FileSystem, PageStore (buffer pool) and
//     BlockReader (bb-runtime weight streaming). Each charges the bytes and operations it
//     actually moved to the calling thread's current transaction, or to the given collector's
//     unattributed account when the thread works for no transaction (a weight streamer's
//     loader thread, compaction).
//
//   * Unit economics: per (tenant, kind) rollups priced, cost per transaction, per-tenant
//     direct cost, unattributed (shared) cost allocated to tenants in proportion to their
//     direct CPU time (largest-remainder, exact), and CPU attribution coverage against the
//     process's own CPU clock.
//
//   * Exporters: one JSON line per finished transaction (for a real-time stream through
//     Collector::add_listener), a JSON report, a text report and Prometheus text exposition.

#include "blackbox/finops/meter.hpp"
#include "blackbox/runtime/async_reader.hpp"
#include "blackbox/storage/log_storage.hpp"
#include "blackbox/storage/lsm/file_system.hpp"
#include "blackbox/storage/page_store.hpp"

#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace blackbox::finops {

// ---------------------------------------------------------------------------------- money

/// An exact non-negative amount of money in units of 10^-21 of the currency.
class Cost {
public:
    static constexpr std::uint32_t kScale = 21;

    Cost() = default;
    /// Units of 10^-21.
    static Cost from_units(std::uint64_t hi, std::uint64_t lo) noexcept;
    /// "12.5", "0.000000150" (at most 21 fractional digits); nullopt otherwise.
    [[nodiscard]] static std::optional<Cost> parse(std::string_view decimal) noexcept;

    /// Adds; false (and unchanged) on overflow.
    bool add(const Cost& other) noexcept;
    /// floor(this * numerator / denominator) and the remainder of that division; denominator > 0.
    /// Exact for any 64-bit numerator <= denominator (allocation shares).
    [[nodiscard]] std::pair<Cost, std::uint64_t> scale(std::uint64_t numerator, std::uint64_t denominator) const noexcept;
    /// this / n rounded half-even to the unit.
    [[nodiscard]] Cost divide_rounded(std::uint64_t n) const noexcept;

    /// The exact decimal, trailing zeros trimmed to at least `min_places` fractional digits.
    [[nodiscard]] std::string exact(std::uint32_t min_places = 2) const;
    /// Rounded half-even to `places` (0..21) fractional digits.
    [[nodiscard]] std::string rounded(std::uint32_t places) const;

    [[nodiscard]] std::uint64_t hi() const noexcept { return hi_; }
    [[nodiscard]] std::uint64_t lo() const noexcept { return lo_; }
    [[nodiscard]] bool zero() const noexcept { return hi_ == 0 && lo_ == 0; }
    friend auto operator<=>(const Cost&, const Cost&) = default;

private:
    std::uint64_t hi_{0};
    std::uint64_t lo_{0};
};

struct Rate {
    std::uint64_t unscaled{0};
    std::uint32_t scale{0};
    [[nodiscard]] std::string to_string() const;
};

class PriceSheet {
public:
    /// Strict JSON:
    ///   {"version": "...", "currency": "USD",
    ///    "rates": {"cpu_second": "0.0000134", "prompt_million_tokens": "0.15", ...}}
    /// Unknown keys, negative or malformed rates, and rates with more fractional digits than
    /// the quantum allows (12 for per-10^9 rates, 15 for per-10^6) are errors. A metric without
    /// a rate is free.
    [[nodiscard]] static std::variant<PriceSheet, std::string> parse_json(std::string_view text);

    /// The JSON key and the power of ten of the quantum for a metric.
    [[nodiscard]] static std::string_view rate_key(Metric metric) noexcept;
    [[nodiscard]] static std::uint32_t quantum_exponent(Metric metric) noexcept;

    void set_rate(Metric metric, Rate rate);
    [[nodiscard]] const std::optional<Rate>& rate(Metric metric) const noexcept {
        return rates_[static_cast<std::size_t>(metric)];
    }

    std::string version;
    std::string currency{"USD"};

private:
    std::array<std::optional<Rate>, kMetricCount> rates_{};
};

struct CostLine {
    Metric metric{Metric::cpu_ns};
    std::uint64_t units{0};
    Cost cost;
};

struct Bill {
    std::vector<CostLine> lines;  ///< One per metric with a rate and non-zero usage.
    Cost total;
    bool overflow{false};
};

[[nodiscard]] Bill price(const Usage& usage, const PriceSheet& sheet);

// ---------------------------------------------------------------------------------- unit economics

struct EconomicsRow {
    RollupKey key;
    Rollup rollup;
    Cost self_cost;         ///< Cost of the usage charged to transactions of this kind.
    Cost per_transaction;   ///< self_cost / transactions, half-even to the unit.
    Cost root_cost;         ///< Cost of the inclusive usage of the roots of this kind.
    Cost per_root;          ///< root_cost / roots.
};

struct TenantEconomics {
    std::string tenant;
    std::uint64_t roots{0};
    Usage direct;           ///< Self usage summed over every kind.
    Cost direct_cost;
    Cost allocated_cost;    ///< Share of the unattributed cost.
    Cost fully_loaded;      ///< direct + allocated.
    Cost per_root;          ///< fully_loaded / roots.
};

struct EconomicsReport {
    std::string currency;
    std::string price_version;
    std::vector<EconomicsRow> rows;        ///< By (tenant, kind).
    std::vector<TenantEconomics> tenants;  ///< By tenant.
    std::map<std::string, Usage, std::less<>> unattributed;
    Cost unattributed_cost;
    Cost unallocated_cost;                 ///< Unattributed cost no tenant drove (no CPU anywhere).
    Usage live;                            ///< In-flight usage (not yet priced into rows).
    Cost total_cost;                       ///< Sum of direct and unattributed cost.
    std::uint64_t attributed_cpu_ns{0};
    std::uint64_t process_cpu_ns{0};
    bool overflow{false};

    /// attributed_cpu_ns / process_cpu_ns as a percentage, 2 places ("n/a" without process CPU).
    [[nodiscard]] std::string coverage() const;
};

[[nodiscard]] EconomicsReport economics(const Collector& collector, const PriceSheet& sheet);

// ---------------------------------------------------------------------------------- exporters

/// One canonical JSON object (no newline) for a finished transaction, priced.
[[nodiscard]] std::string to_json(const TransactionRecord& record, const PriceSheet& sheet);
[[nodiscard]] std::string to_json(const EconomicsReport& report);
[[nodiscard]] std::string to_text(const EconomicsReport& report);
/// Prometheus text exposition (version 0.0.4) of the rollups, unattributed accounts and costs.
[[nodiscard]] std::string prometheus(const Collector& collector, const PriceSheet& sheet);

// ---------------------------------------------------------------------------------- I/O decorators

/// Charges bytes moved through a LogStorage. read: io_read_bytes (bytes actually read) +
/// io_read_ops; write_at: io_write_bytes + io_write_ops (successful writes only); sync: io_syncs.
class MeteredLogStorage final : public storage::LogStorage {
public:
    MeteredLogStorage(std::shared_ptr<storage::LogStorage> inner, Collector* fallback, std::string account);

    std::error_code read_at(std::uint64_t offset, std::span<std::byte> out, std::size_t& read) override;
    std::error_code write_at(std::uint64_t offset, std::span<const std::byte> data) override;
    std::error_code size(std::uint64_t& out) override;
    std::error_code truncate(std::uint64_t size) override;
    std::error_code sync() override;

    [[nodiscard]] storage::LogStorage& inner() noexcept { return *inner_; }

private:
    std::shared_ptr<storage::LogStorage> inner_;
    Collector* fallback_;
    std::string account_;
};

/// Every file opened through it is a MeteredLogStorage. Rename / remove / list are metadata,
/// not charged.
class MeteredFileSystem final : public storage::lsm::FileSystem {
public:
    MeteredFileSystem(storage::lsm::FileSystem& inner, Collector* fallback, std::string account);

    std::error_code open(const std::string& name, bool create, std::shared_ptr<storage::LogStorage>& out) override;
    std::error_code remove(const std::string& name) override;
    std::error_code rename(const std::string& from, const std::string& to) override;
    std::error_code list(std::vector<std::string>& names) override;
    [[nodiscard]] bool exists(const std::string& name) override;

private:
    storage::lsm::FileSystem& inner_;
    Collector* fallback_;
    std::string account_;
};

/// Page reads and writes (kPageSize bytes each) and syncs of a PageStore.
class MeteredPageStore final : public storage::PageStore {
public:
    MeteredPageStore(storage::PageStore& inner, Collector* fallback, std::string account);

    std::error_code allocate_page(storage::PageId& out) override;
    std::error_code deallocate_page(storage::PageId page) override;
    std::error_code read_page(storage::PageId page, storage::PageSpan out) override;
    std::error_code write_page(storage::PageId page, storage::ConstPageSpan data) override;
    std::error_code sync() override;

private:
    storage::PageStore& inner_;
    Collector* fallback_;
    std::string account_;
};

/// Bytes requested from the device (each request's full length, which is what direct I/O
/// transfers) and one read op per request.
class MeteredBlockReader final : public runtime::BlockReader {
public:
    MeteredBlockReader(runtime::BlockReader& inner, Collector* fallback, std::string account);

    [[nodiscard]] std::error_code read(std::span<const runtime::ReadRequest> requests) noexcept override;
    [[nodiscard]] std::uint64_t alignment() const noexcept override { return inner_.alignment(); }

private:
    runtime::BlockReader& inner_;
    Collector* fallback_;
    std::string account_;
};

}  // namespace blackbox::finops
