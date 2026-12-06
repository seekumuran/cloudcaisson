#pragma once

// Internal: the lexicon for one catalog version.
//
// Phrases come from the catalog itself and from Annotations:
//   tables   "payments", "payment", "sales order(s)" for sales_orders, plus synonyms
//   columns  "amount", "amounts", "customer id", plus "<table> <column>" in singular and
//            plural ("payment amount", "customer name"), "table.column", plus synonyms
// Lookups return every candidate, sorted, so the caller can report ambiguity instead of
// picking one. Built in table-id and column order into ordered maps: fully deterministic.

#include "blackbox/nl2sql/compiler.hpp"

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace blackbox::nl2sql {

struct ColumnKey {
    storage::sql::TableId table{0};
    std::uint32_t column{0};

    auto operator<=>(const ColumnKey&) const = default;
};

class SemanticModel {
public:
    [[nodiscard]] static Result<std::shared_ptr<const SemanticModel>> build(const storage::sql::Catalog& catalog,
                                                                             const Annotations& annotations);

    [[nodiscard]] std::uint64_t version() const noexcept { return version_; }

    [[nodiscard]] std::vector<storage::sql::TableId> tables_for(const std::string& phrase) const;
    [[nodiscard]] std::vector<ColumnKey> columns_for(const std::string& phrase) const;
    /// Number of words (>= 1) of the longest table or column phrase starting at words[i], or 0.
    [[nodiscard]] std::size_t longest_phrase(const std::vector<std::string>& words, std::size_t i) const;
    [[nodiscard]] bool is_table_phrase(const std::string& phrase) const { return tables_.count(phrase) != 0; }
    [[nodiscard]] bool is_column_phrase(const std::string& phrase) const { return columns_.count(phrase) != 0; }

    [[nodiscard]] std::shared_ptr<const storage::sql::TableSchema> table(storage::sql::TableId id) const;
    /// Every table id, ascending.
    [[nodiscard]] std::vector<storage::sql::TableId> table_ids() const;
    /// The annotated time column, or the table's only DATE / TIMESTAMP column.
    [[nodiscard]] std::optional<std::uint32_t> time_column(storage::sql::TableId id) const;
    /// Ambiguity diagnostics name tables the way a user would.
    [[nodiscard]] std::string describe(const ColumnKey& key) const;

private:
    std::uint64_t version_{0};
    std::map<storage::sql::TableId, std::shared_ptr<const storage::sql::TableSchema>> schemas_;
    std::map<std::string, std::set<storage::sql::TableId>> tables_;
    std::map<std::string, std::set<ColumnKey>> columns_;
    std::map<storage::sql::TableId, std::uint32_t> time_columns_;
    std::size_t max_words_{1};
};

}  // namespace blackbox::nl2sql
