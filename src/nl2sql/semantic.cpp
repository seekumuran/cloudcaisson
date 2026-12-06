#include "semantic.hpp"

#include "text.hpp"

#include <algorithm>

namespace blackbox::nl2sql {

namespace sql = storage::sql;

Result<std::shared_ptr<const SemanticModel>> SemanticModel::build(const sql::Catalog& catalog,
                                                                   const Annotations& annotations) {
    auto model = std::shared_ptr<SemanticModel>(new SemanticModel());
    // Version first: a concurrent DDL between the two reads makes the cache miss next time
    // rather than serve a lexicon newer than its version stamp claims.
    model->version_ = catalog.version();
    const auto add_table = [&](const std::string& phrase, sql::TableId id) {
        if (phrase.empty()) {
            return;
        }
        model->tables_[phrase].insert(id);
        model->max_words_ = std::max(model->max_words_, detail::words(phrase).size());
    };
    const auto add_column = [&](const std::string& phrase, ColumnKey key) {
        if (phrase.empty()) {
            return;
        }
        model->columns_[phrase].insert(key);
        model->max_words_ = std::max(model->max_words_, detail::words(phrase).size());
    };

    for (const auto& table : catalog.tables()) {
        model->schemas_[table->id] = table;
        const std::string name = detail::normalize_phrase(table->name);
        const std::string one = detail::singular(name);
        for (const std::string& form : {name, one, detail::plural(one)}) {
            add_table(form, table->id);
        }
        for (std::uint32_t c = 0; c < table->columns.size(); ++c) {
            const std::string column = detail::normalize_phrase(table->columns[c].name);
            const ColumnKey key{table->id, c};
            for (const std::string& form : {column, detail::plural(column), detail::singular(column)}) {
                add_column(form, key);
                add_column(one + " " + form, key);
                add_column(name + " " + form, key);
            }
            add_column(detail::lower(table->name) + "." + detail::lower(table->columns[c].name), key);
        }
        std::uint32_t temporal = 0;
        std::optional<std::uint32_t> only;
        for (std::uint32_t c = 0; c < table->columns.size(); ++c) {
            if (sql::is_temporal(table->columns[c].type.id)) {
                ++temporal;
                only = c;
            }
        }
        if (temporal == 1) {
            model->time_columns_[table->id] = *only;
        }
    }

    for (const auto& [table_name, synonyms] : annotations.table_synonyms) {
        const auto table = catalog.find_table(table_name);
        if (!table) {
            return Diagnostic{Errc::invalid_policy, "annotation names unknown table '" + table_name + "'", {}};
        }
        for (const std::string& synonym : synonyms) {
            const std::string phrase = detail::normalize_phrase(synonym);
            add_table(phrase, table->id);
            add_table(detail::plural(phrase), table->id);
        }
    }
    for (const auto& [qualified, synonyms] : annotations.column_synonyms) {
        const std::size_t dot = qualified.find('.');
        const auto table = dot == std::string::npos ? nullptr : catalog.find_table(qualified.substr(0, dot));
        const auto column = table ? table->find_column(qualified.substr(dot + 1)) : std::nullopt;
        if (!column) {
            return Diagnostic{Errc::invalid_policy, "annotation names unknown column '" + qualified + "'", {}};
        }
        for (const std::string& synonym : synonyms) {
            const std::string phrase = detail::normalize_phrase(synonym);
            add_column(phrase, ColumnKey{table->id, *column});
            add_column(detail::plural(phrase), ColumnKey{table->id, *column});
        }
    }
    for (const auto& [table_name, column_name] : annotations.time_columns) {
        const auto table = catalog.find_table(table_name);
        const auto column = table ? table->find_column(column_name) : std::nullopt;
        if (!column || !sql::is_temporal(table->columns[*column].type.id)) {
            return Diagnostic{Errc::invalid_policy,
                              "time column '" + table_name + "." + column_name + "' is not a DATE / TIMESTAMP column", {}};
        }
        model->time_columns_[table->id] = *column;
    }
    return std::shared_ptr<const SemanticModel>(std::move(model));
}

std::vector<sql::TableId> SemanticModel::tables_for(const std::string& phrase) const {
    const auto it = tables_.find(phrase);
    return it == tables_.end() ? std::vector<sql::TableId>{}
                               : std::vector<sql::TableId>(it->second.begin(), it->second.end());
}

std::vector<ColumnKey> SemanticModel::columns_for(const std::string& phrase) const {
    const auto it = columns_.find(phrase);
    return it == columns_.end() ? std::vector<ColumnKey>{} : std::vector<ColumnKey>(it->second.begin(), it->second.end());
}

std::size_t SemanticModel::longest_phrase(const std::vector<std::string>& words, std::size_t i) const {
    for (std::size_t n = std::min(max_words_, words.size() - i); n > 0; --n) {
        std::string phrase = words[i];
        for (std::size_t k = 1; k < n; ++k) {
            phrase += " " + words[i + k];
        }
        if (tables_.count(phrase) != 0 || columns_.count(phrase) != 0) {
            return n;
        }
    }
    return 0;
}

std::shared_ptr<const sql::TableSchema> SemanticModel::table(sql::TableId id) const {
    const auto it = schemas_.find(id);
    return it == schemas_.end() ? nullptr : it->second;
}

std::vector<sql::TableId> SemanticModel::table_ids() const {
    std::vector<sql::TableId> out;
    for (const auto& [id, schema] : schemas_) {
        out.push_back(id);
    }
    return out;
}

std::optional<std::uint32_t> SemanticModel::time_column(sql::TableId id) const {
    const auto it = time_columns_.find(id);
    return it == time_columns_.end() ? std::nullopt : std::optional<std::uint32_t>(it->second);
}

std::string SemanticModel::describe(const ColumnKey& key) const {
    const auto t = table(key.table);
    return t ? t->name + "." + t->columns[key.column].name : "?";
}

}  // namespace blackbox::nl2sql
