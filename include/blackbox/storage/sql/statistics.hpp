#pragma once

// Table statistics for cost-based optimization.
//
// A StatisticsCatalog maps table ids to TableStatistics: the row count plus, per column, the
// number of distinct values, the fraction of NULLs, the minimum and maximum, and the average
// width in bytes. analyze_rows() computes them exactly from a set of rows (a full scan or a
// uniform sample; scale row_count afterwards for a sample).
//
// The optimizer works without statistics, falling back to:
//   * kDefaultRowCount rows per table;
//   * kDefaultDistinct distinct values per column (capped at the row count), except that a
//     single-column PRIMARY KEY / UNIQUE column has as many distinct values as rows;
//   * no NULLs and no known range (range predicates then select kDefaultRangeSelectivity).

#include "blackbox/storage/sql/catalog.hpp"
#include "blackbox/storage/sql/types.hpp"

#include <map>
#include <optional>
#include <shared_mutex>
#include <span>
#include <vector>

namespace blackbox::storage::sql {

inline constexpr double kDefaultRowCount = 1000.0;
inline constexpr double kDefaultDistinct = 200.0;
inline constexpr double kDefaultRangeSelectivity = 1.0 / 3.0;

struct ColumnStatistics {
    double distinct_count{0.0};  ///< Distinct non-NULL values; 0 means unknown.
    double null_fraction{0.0};   ///< In [0, 1].
    std::optional<Value> min;    ///< Smallest non-NULL value, if known.
    std::optional<Value> max;    ///< Largest non-NULL value, if known.
    double average_width{0.0};   ///< Bytes per value; 0 means unknown.
};

struct TableStatistics {
    double row_count{0.0};
    std::vector<ColumnStatistics> columns;  ///< One per table column, in table order.
};

/// Thread-safe store of statistics by table id.
class StatisticsCatalog {
public:
    void set(TableId table, TableStatistics statistics);
    void erase(TableId table);
    [[nodiscard]] std::optional<TableStatistics> get(TableId table) const;

private:
    mutable std::shared_mutex mutex_;
    std::map<TableId, TableStatistics> tables_;
};

/// Exact statistics of `rows`, each holding one value per table column in table order.
[[nodiscard]] TableStatistics analyze_rows(const TableSchema& table, std::span<const std::vector<Value>> rows);

}  // namespace blackbox::storage::sql
