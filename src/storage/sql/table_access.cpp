#include "codec.hpp"
#include "execution.hpp"

#include "blackbox/storage/storage_error.hpp"

#include <algorithm>
#include <string>
#include <utility>

namespace blackbox::storage::sql::detail {
namespace {

void check(std::error_code ec) {
    if (!ec) {
        return;
    }
    if (ec == StorageErrc::write_conflict || ec == StorageErrc::serialization_failure) {
        raise(SqlErrc::transaction_conflict,
              "could not serialize access due to concurrent update (" + ec.message() + ")");
    }
    raise(SqlErrc::storage_failure, "storage error: " + ec.message());
}

std::string describe_key(const TableSchema& table, const std::vector<std::uint32_t>& columns,
                         const std::vector<Value>& values) {
    std::string names;
    std::string shown;
    for (std::size_t i = 0; i < columns.size(); ++i) {
        names += (i > 0 ? ", " : "") + table.columns[columns[i]].name;
        shown += (i > 0 ? ", " : "") + format_value(values[i]);
    }
    return "(" + names + ")=(" + shown + ")";
}

std::vector<Value> pick(const std::vector<Value>& row, const std::vector<std::uint32_t>& columns) {
    std::vector<Value> out;
    out.reserve(columns.size());
    for (const std::uint32_t c : columns) {
        out.push_back(row[c]);
    }
    return out;
}

bool any_null(const std::vector<Value>& values) {
    return std::any_of(values.begin(), values.end(), [](const Value& v) { return is_null(v); });
}

/// Converts `values` to the types of `columns` of `table`; false if some value cannot exist there.
bool convert_to(const TableSchema& table, const std::vector<std::uint32_t>& columns, const std::vector<LogicalType>& from,
                std::vector<Value>& values) {
    for (std::size_t i = 0; i < values.size(); ++i) {
        SqlResult<Value> converted =
            cast_value(values[i], from[i], table.columns[columns[i]].type, CastMode::assignment);
        if (!converted) {
            return false;
        }
        values[i] = std::move(converted).value();
    }
    return true;
}

std::vector<LogicalType> types_of(const TableSchema& table, const std::vector<std::uint32_t>& columns) {
    std::vector<LogicalType> types;
    for (const std::uint32_t c : columns) {
        types.push_back(table.columns[c].type);
    }
    return types;
}

/// If the first `columns.size()` columns of `key_columns` are a permutation of `columns`, the
/// order to arrange values (given in `columns` order) in key order.
std::optional<std::vector<std::size_t>> prefix_order(const std::vector<std::uint32_t>& key_columns,
                                                     const std::vector<std::uint32_t>& columns) {
    if (key_columns.size() < columns.size()) {
        return std::nullopt;
    }
    std::vector<std::size_t> order;
    for (std::size_t k = 0; k < columns.size(); ++k) {
        const auto it = std::find(columns.begin(), columns.end(), key_columns[k]);
        if (it == columns.end()) {
            return std::nullopt;
        }
        order.push_back(static_cast<std::size_t>(it - columns.begin()));
    }
    return order;
}

}  // namespace

void raise(SqlErrc code, std::string message) { throw ExecutionFailure{SqlError{code, std::move(message), {}}}; }

std::vector<TableAccess::Entry> TableAccess::range(const std::string& start, const std::string& end,
                                                   std::size_t limit) {
    std::vector<Entry> out;
    if (limit == 0 || !(start < end)) {
        return out;
    }
    check(ctx_.txn->scan(bytes_of(start), bytes_of(end), [&](ByteView key, ByteView value) {
        const std::string_view k = text_of(key);
        if (!(k < std::string_view(end))) {
            return false;
        }
        out.push_back(Entry{std::string(k), std::string(text_of(value))});
        return out.size() < limit;
    }));
    return out;
}

std::optional<std::vector<Value>> TableAccess::get(const TableSchema& table, std::string_view suffix) {
    const std::string key = table_prefix(table.id) + std::string(suffix);
    std::vector<std::byte> value;
    const std::error_code ec = ctx_.txn->get(bytes_of(key), value);
    if (ec == StorageErrc::key_not_found) {
        return std::nullopt;
    }
    check(ec);
    auto row = decode_row(text_of(value), table.columns.size());
    if (!row) {
        raise(SqlErrc::storage_failure, "corrupt row in table \"" + table.name + "\"");
    }
    return row;
}

bool TableAccess::exists(const std::string& key) {
    std::vector<std::byte> value;
    const std::error_code ec = ctx_.txn->get(bytes_of(key), value);
    if (ec == StorageErrc::key_not_found) {
        return false;
    }
    check(ec);
    return true;
}

void TableAccess::put(const std::string& key, const std::string& value) {
    check(ctx_.txn->put(bytes_of(key), bytes_of(value)));
}

void TableAccess::remove(const std::string& key) { check(ctx_.txn->erase(bytes_of(key))); }

std::string TableAccess::key_of(const std::vector<Value>& row, const std::vector<std::uint32_t>& columns) {
    std::string key;
    for (const std::uint32_t c : columns) {
        append_key(key, row[c]);
    }
    return key;
}

std::string TableAccess::entry_key(const TableSchema& table, const IndexRef& index, const std::vector<Value>& row,
                                   std::string_view suffix, bool& unique_form) {
    std::string key = index_prefix(table.id, index.name);
    bool has_null = false;
    for (const std::uint32_t c : index.columns) {
        has_null = has_null || is_null(row[c]);
        append_key(key, row[c]);
    }
    unique_form = index.unique && !has_null;
    if (!unique_form) {
        key.append(suffix);
    }
    return key;
}

std::string TableAccess::suffix_for(const TableSchema& table, const std::vector<Value>& row) {
    if (table.primary_key) {
        return key_of(row, table.primary_key->columns);
    }
    return row_id_suffix(ctx_.row_ids->next_row_id(table));
}

void TableAccess::check_not_null(const TableSchema& table, const std::vector<Value>& row) {
    for (std::size_t c = 0; c < table.columns.size(); ++c) {
        if (!table.columns[c].nullable && is_null(row[c])) {
            raise(SqlErrc::not_null_violation, "null value in column \"" + table.columns[c].name + "\" of table \"" +
                                                   table.name + "\" violates not-null constraint");
        }
    }
}

void TableAccess::put_entry(const TableSchema& table, const IndexRef& index, const std::vector<Value>& row,
                            std::string_view suffix) {
    bool unique_form = false;
    const std::string key = entry_key(table, index, row, suffix, unique_form);
    if (unique_form && exists(key)) {
        raise(SqlErrc::unique_violation, "duplicate key value violates unique constraint \"" + index.name +
                                             "\": key " + describe_key(table, index.columns, pick(row, index.columns)) +
                                             " already exists");
    }
    put(key, std::string(suffix));
}

bool TableAccess::key_exists(const TableSchema& table, const std::vector<std::uint32_t>& columns,
                             const std::vector<Value>& values, const std::string* except_suffix) {
    const auto found_other = [&](const std::string& suffix) { return except_suffix == nullptr || suffix != *except_suffix; };
    // An index whose leading columns are exactly `columns` answers with a prefix scan.
    for (const IndexRef& index : table_indexes(table)) {
        const auto order = prefix_order(index.columns, columns);
        if (!order) {
            continue;
        }
        std::string prefix = index.primary ? table_prefix(table.id) : index_prefix(table.id, index.name);
        for (const std::size_t i : *order) {
            append_key(prefix, values[i]);
        }
        const std::string end = prefix_successor(prefix);
        for (const Entry& entry : range(prefix, end, 2)) {
            const std::string suffix = index.primary ? entry.key.substr(table_prefix(table.id).size()) : entry.value;
            if (found_other(suffix)) {
                return true;
            }
        }
        return false;
    }
    // Otherwise scan the table.
    const std::string prefix = table_prefix(table.id);
    const std::string end = prefix_successor(prefix);
    std::string start = prefix;
    for (;;) {
        const std::vector<Entry> entries = range(start, end, ctx_.batch_size);
        for (const Entry& entry : entries) {
            const auto row = decode_row(entry.value, table.columns.size());
            if (!row) {
                raise(SqlErrc::storage_failure, "corrupt row in table \"" + table.name + "\"");
            }
            bool equal = true;
            for (std::size_t i = 0; i < columns.size() && equal; ++i) {
                equal = compare_values((*row)[columns[i]], values[i]) == 0;
            }
            if (equal && found_other(entry.key.substr(prefix.size()))) {
                return true;
            }
        }
        if (entries.size() < ctx_.batch_size) {
            return false;
        }
        start = entries.back().key + '\0';
    }
}

void TableAccess::check_foreign_keys(const TableSchema& table, const std::vector<Value>& row,
                                     const std::vector<Value>* old_row) {
    for (const ForeignKeySchema& fk : table.foreign_keys) {
        std::vector<Value> values = pick(row, fk.columns);
        if (any_null(values)) {
            continue;  // MATCH SIMPLE: a NULL column exempts the row.
        }
        if (old_row != nullptr && key_of(*old_row, fk.columns) == key_of(row, fk.columns)) {
            continue;
        }
        std::shared_ptr<const TableSchema> holder;
        const TableSchema* target = &table;
        if (fk.referenced_table != table.id) {
            holder = ctx_.catalog->find_table(fk.referenced_table);
            if (!holder) {
                raise(SqlErrc::foreign_key_violation, "table \"" + table.name + "\" references a dropped table");
            }
            target = holder.get();
        }
        const std::vector<Value> shown = values;
        const bool possible = convert_to(*target, fk.referenced_columns, types_of(table, fk.columns), values);
        if (!possible || !key_exists(*target, fk.referenced_columns, values, nullptr)) {
            raise(SqlErrc::foreign_key_violation, "insert or update on table \"" + table.name +
                                                      "\" violates foreign key constraint" +
                                                      (fk.name ? " \"" + *fk.name + "\"" : std::string()) + ": key " +
                                                      describe_key(table, fk.columns, shown) +
                                                      " is not present in table \"" + target->name + "\"");
        }
    }
}

void TableAccess::check_not_referenced(const TableSchema& table, const std::string& suffix,
                                       const std::vector<Value>& old_row, const std::vector<Value>* new_row) {
    for (const auto& child : ctx_.catalog->tables()) {
        for (const ForeignKeySchema& fk : child->foreign_keys) {
            if (fk.referenced_table != table.id) {
                continue;
            }
            std::vector<Value> values = pick(old_row, fk.referenced_columns);
            if (any_null(values)) {
                continue;
            }
            if (new_row != nullptr && key_of(*new_row, fk.referenced_columns) == key_of(old_row, fk.referenced_columns)) {
                continue;
            }
            const std::vector<Value> shown = values;
            if (!convert_to(*child, fk.columns, types_of(table, fk.referenced_columns), values)) {
                continue;  // No child value can equal it.
            }
            const bool self = child->id == table.id;
            if (key_exists(*child, fk.columns, values, self ? &suffix : nullptr)) {
                raise(SqlErrc::foreign_key_violation,
                      std::string(new_row != nullptr ? "update" : "delete") + " on table \"" + table.name +
                          "\" violates foreign key constraint" + (fk.name ? " \"" + *fk.name + "\"" : std::string()) +
                          " on table \"" + child->name + "\": key " +
                          describe_key(table, fk.referenced_columns, shown) + " is still referenced");
            }
        }
    }
}

void TableAccess::insert(const std::shared_ptr<const TableSchema>& table, const std::vector<Value>& row) {
    check_not_null(*table, row);
    const std::string suffix = suffix_for(*table, row);
    const std::string row_key = table_prefix(table->id) + suffix;
    const std::vector<IndexRef> indexes = table_indexes(*table);
    if (table->primary_key && exists(row_key)) {
        raise(SqlErrc::unique_violation, "duplicate key value violates unique constraint \"" + indexes.front().name +
                                             "\": key " +
                                             describe_key(*table, table->primary_key->columns,
                                                          pick(row, table->primary_key->columns)) +
                                             " already exists");
    }
    put(row_key, encode_row(row));
    for (const IndexRef& index : indexes) {
        if (!index.primary) {
            put_entry(*table, index, row, suffix);
        }
    }
    check_foreign_keys(*table, row, nullptr);
    ctx_.written[table->id] = table;
}

void TableAccess::update(const std::shared_ptr<const TableSchema>& table, const std::string& suffix,
                         const std::vector<Value>& old_row, const std::vector<Value>& new_row) {
    check_not_null(*table, new_row);
    const std::string prefix = table_prefix(table->id);
    const std::string new_suffix = table->primary_key ? key_of(new_row, table->primary_key->columns) : suffix;
    const std::vector<IndexRef> indexes = table_indexes(*table);
    if (new_suffix != suffix) {
        if (exists(prefix + new_suffix)) {
            raise(SqlErrc::unique_violation, "duplicate key value violates unique constraint \"" +
                                                 indexes.front().name + "\": key " +
                                                 describe_key(*table, table->primary_key->columns,
                                                              pick(new_row, table->primary_key->columns)) +
                                                 " already exists");
        }
        remove(prefix + suffix);
    }
    for (const IndexRef& index : indexes) {
        if (index.primary) {
            continue;
        }
        bool old_unique = false;
        bool new_unique = false;
        const std::string old_key = entry_key(*table, index, old_row, suffix, old_unique);
        const std::string new_key = entry_key(*table, index, new_row, new_suffix, new_unique);
        if (old_key != new_key) {
            remove(old_key);
            put_entry(*table, index, new_row, new_suffix);
        } else if (new_suffix != suffix) {
            put(new_key, new_suffix);
        }
    }
    put(prefix + new_suffix, encode_row(new_row));
    check_foreign_keys(*table, new_row, &old_row);
    check_not_referenced(*table, suffix, old_row, &new_row);
    ctx_.written[table->id] = table;
}

void TableAccess::erase(const std::shared_ptr<const TableSchema>& table, const std::string& suffix,
                        const std::vector<Value>& row) {
    check_not_referenced(*table, suffix, row, nullptr);
    remove(table_prefix(table->id) + suffix);
    for (const IndexRef& index : table_indexes(*table)) {
        if (!index.primary) {
            bool unique_form = false;
            remove(entry_key(*table, index, row, suffix, unique_form));
        }
    }
    ctx_.written[table->id] = table;
}

void TableAccess::build_index(const TableSchema& table, const IndexRef& index) {
    const std::string prefix = table_prefix(table.id);
    const std::string end = prefix_successor(prefix);
    std::string start = prefix;
    for (;;) {
        const std::vector<Entry> entries = range(start, end, ctx_.batch_size);
        for (const Entry& entry : entries) {
            const auto row = decode_row(entry.value, table.columns.size());
            if (!row) {
                raise(SqlErrc::storage_failure, "corrupt row in table \"" + table.name + "\"");
            }
            put_entry(table, index, *row, std::string_view(entry.key).substr(prefix.size()));
        }
        if (entries.size() < ctx_.batch_size) {
            return;
        }
        start = entries.back().key + '\0';
    }
}

}  // namespace blackbox::storage::sql::detail
