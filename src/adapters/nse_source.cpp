#include "blackbox/adapters/nse_source.hpp"

namespace blackbox::adapters::nse {

IngestResult NseBhavcopyAdapter::ingest(std::string_view raw, std::string_view source) const {
    const Bhavcopy parsed = parse_bhavcopy(raw, source, sectors_);

    IngestResult out;
    out.issues = parsed.issues;
    out.records.reserve(parsed.rows.size());
    for (const EquityBar& bar : parsed.rows) {
        Record record;
        record["trade_date"] = bar.trade_date.iso();
        record["symbol"] = bar.symbol;
        record["series"] = bar.series;
        record["isin"] = bar.isin;
        record["sector"] = bar.sector;
        record["open_minor"] = bar.open.minor_units();
        record["high_minor"] = bar.high.minor_units();
        record["low_minor"] = bar.low.minor_units();
        record["close_minor"] = bar.close.minor_units();
        record["last_minor"] = bar.last.minor_units();
        record["prev_close_minor"] = bar.prev_close.minor_units();
        record["volume"] = bar.volume;
        record["traded_value_minor"] = bar.traded_value.minor_units();
        record["trades"] = bar.trades;
        out.records.push_back(std::move(record));
    }
    return out;
}

}  // namespace blackbox::adapters::nse
