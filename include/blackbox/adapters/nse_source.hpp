#pragma once

// Adapter conformance for NSE bhavcopy: projects nse::parse_bhavcopy's EquityBar rows into
// generic Records, without changing NSE's own parsing, validation or SectorMap lookup at all.
// NSE keeps its own domain-shaped EquityBar / Bhavcopy / SQL / NL2SQL stack; NseBhavcopyAdapter
// only adds the generic seam on top of it.

#include "blackbox/adapters/nse.hpp"
#include "blackbox/adapters/source.hpp"

namespace blackbox::adapters::nse {

/// Adapter over parse_bhavcopy(): one Record per EquityBar, prices in minor units (paise) so
/// no precision is lost projecting Money into FieldValue.
class NseBhavcopyAdapter final : public Adapter {
public:
    /// `sectors` must outlive the adapter (or outlive every ingest() call on it).
    explicit NseBhavcopyAdapter(const SectorMap& sectors) : sectors_(sectors) {}

    [[nodiscard]] std::string_view name() const override { return "nse.bhavcopy"; }

    [[nodiscard]] IngestResult ingest(std::string_view raw, std::string_view source) const override;

private:
    const SectorMap& sectors_;
};

}  // namespace blackbox::adapters::nse
