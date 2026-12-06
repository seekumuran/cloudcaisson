#include "blackbox/storage/sql/statistics.hpp"

#include <mutex>
#include <set>
#include <string>
#include <utility>

namespace blackbox::storage::sql {
namespace {

double value_width(const Value& value) {
    if (const auto* s = std::get_if<std::string>(&value)) {
        return static_cast<double>(s->size());
    }
    if (const auto* bytes = std::get_if<std::vector<std::uint8_t>>(&value)) {
        return static_cast<double>(bytes->size());
    }
    if (std::holds_alternative<bool>(value)) {
        return 1.0;
    }
    if (std::holds_alternative<Date>(value)) {
        return 4.0;
    }
    return 8.0;
}

}  // namespace

void StatisticsCatalog::set(TableId table, TableStatistics statistics) {
    const std::unique_lock lock(mutex_);
    tables_[table] = std::move(statistics);
}

void StatisticsCatalog::erase(TableId table) {
    const std::unique_lock lock(mutex_);
    tables_.erase(table);
}

std::optional<TableStatistics> StatisticsCatalog::get(TableId table) const {
    const std::shared_lock lock(mutex_);
    const auto it = tables_.find(table);
    if (it == tables_.end()) {
        return std::nullopt;
    }
    return it->second;
}

TableStatistics analyze_rows(const TableSchema& table, std::span<const std::vector<Value>> rows) {
    TableStatistics stats;
    stats.row_count = static_cast<double>(rows.size());
    stats.columns.resize(table.columns.size());
    for (std::size_t c = 0; c < table.columns.size(); ++c) {
        ColumnStatistics& column = stats.columns[c];
        std::set<std::string> distinct;  // Literal text is unique per value of one type.
        std::size_t nulls = 0;
        double width = 0.0;
        for (const std::vector<Value>& row : rows) {
            if (c >= row.size() || is_null(row[c])) {
                ++nulls;
                continue;
            }
            const Value& value = row[c];
            distinct.insert(format_value(value));
            width += value_width(value);
            if (!column.min || compare_values(value, *column.min).value_or(0) < 0) {
                column.min = value;
            }
            if (!column.max || compare_values(value, *column.max).value_or(0) > 0) {
                column.max = value;
            }
        }
        const std::size_t present = rows.size() - nulls;
        column.distinct_count = static_cast<double>(distinct.size());
        column.null_fraction = rows.empty() ? 0.0 : static_cast<double>(nulls) / static_cast<double>(rows.size());
        column.average_width = present == 0 ? 0.0 : width / static_cast<double>(present);
    }
    return stats;
}

}  // namespace blackbox::storage::sql
