#pragma once

// bb-adapters / NSE: the National Stock Exchange of India Capital Market end-of-day bhavcopy.
//
// Two layouts are accepted, both identified from the header row (column positions are never
// assumed, so reordered or extra columns are fine; a file missing a required column is
// rejected as a whole with an unknown_layout issue that names what is missing):
//
//   udiff    BhavCopy_NSE_CM_0_0_0_<YYYYMMDD>_F_0000.csv, the Unified Distilled File Format
//            NSE has published since July 2024: TradDt (YYYY-MM-DD), TckrSymb, SctySrs, ISIN,
//            OpnPric, HghPric, LwPric, ClsPric, LastPric, PrvsClsgPric, TtlTradgVol,
//            TtlTrfVal, TtlNbOfTxsExctd, ...
//   legacy   cm<DD><MON><YYYY>bhav.csv: SYMBOL, SERIES, OPEN, HIGH, LOW, CLOSE, LAST,
//            PREVCLOSE, TOTTRDQTY, TOTTRDVAL, TIMESTAMP (DD-MON-YYYY), TOTALTRADES, ISIN
//
// Prices and traded value are exact INR Money (paise), never floating point; a value that is
// not exact at paise precision is an invalid_amount issue. Every row is validated (prices
// non-negative, high >= low, close within [low, high], non-negative volume, value and trade
// count, one trade date per file, no duplicate symbol+series). A bad row becomes an Issue at
// "<source>:<line>:<column>" and is left out; it never stops the rest of the file.
//
// Sectors come from an index constituents list (NIFTY 500 "ind_nifty500list.csv": Company
// Name, Industry, Symbol, Series, ISIN Code). A security not in the list is "Unclassified".
//
// NSE market data is licensed by NSE Data & Analytics; every surface that shows it carries
// kSourceNotice.

#include "blackbox/adapters/types.hpp"

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace blackbox::adapters::nse {

inline constexpr std::string_view kSourceNotice = "Source: NSE end-of-day bhavcopy";
inline constexpr std::string_view kUnclassified = "Unclassified";

enum class Layout : std::uint8_t { udiff, legacy };
[[nodiscard]] std::string_view to_string(Layout layout) noexcept;

/// One security's end-of-day record.
struct EquityBar {
    Date trade_date;
    std::string symbol;
    std::string series;      ///< EQ, BE, SM, GB, ...
    std::string isin;        ///< 12 characters, or empty when the file has none.
    std::string sector;      ///< From the constituents list, else kUnclassified.
    Money open;
    Money high;
    Money low;
    Money close;
    Money last;
    Money prev_close;
    std::int64_t volume{0};  ///< Shares traded.
    Money traded_value;
    std::int64_t trades{0};  ///< Number of trades.

    bool operator==(const EquityBar&) const = default;
};

/// symbol -> sector (Industry), plus ISIN -> sector for symbols renamed since the list was cut.
struct SectorMap {
    std::map<std::string, std::string, std::less<>> by_symbol;
    std::map<std::string, std::string, std::less<>> by_isin;

    [[nodiscard]] std::string_view sector_of(std::string_view symbol, std::string_view isin) const;
};

/// Parses a constituents CSV. Rows without a symbol or industry become issues.
[[nodiscard]] SectorMap parse_constituents(std::string_view csv_text, std::string_view source, Issues& issues);

struct Bhavcopy {
    std::optional<Layout> layout;     ///< Absent when the header matched neither layout.
    std::optional<Date> trade_date;   ///< The file's single trade date (absent if no valid row).
    std::vector<EquityBar> rows;      ///< Valid rows, sorted by (symbol, series).
    std::size_t rejected_rows{0};
    Issues issues;
};

/// Parses one bhavcopy file. `source` names it in issue paths.
[[nodiscard]] Bhavcopy parse_bhavcopy(std::string_view csv_text, std::string_view source, const SectorMap& sectors);

/// Daily change of `bar` against its previous close in units of 0.0001 % (so 1.5 % is 15000),
/// computed exactly from paise and rounded half away from zero; nullopt when the previous
/// close is zero.
[[nodiscard]] std::optional<std::int64_t> change_pct_e4(const EquityBar& bar) noexcept;

}  // namespace blackbox::adapters::nse
