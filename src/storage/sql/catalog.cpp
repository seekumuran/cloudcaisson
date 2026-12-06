#include "blackbox/storage/sql/catalog.hpp"

#include "blackbox/storage/sql/parser.hpp"
#include "checksum.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <mutex>
#include <set>
#include <utility>

namespace blackbox::storage::sql {
namespace {

constexpr std::array<char, 8> kMagic{'B', 'B', 'C', 'A', 'T', 'L', 'G', '1'};
constexpr std::uint32_t kFormatVersion = 2;  // 2 added secondary indexes; 1 is still readable.
constexpr std::uint8_t kFlagNullable = 1;
constexpr std::uint8_t kFlagHasDefault = 2;

SqlError error(SqlErrc code, std::string message) { return SqlError{code, std::move(message), {}}; }

bool valid_column_type(const LogicalType& type) noexcept {
    switch (type.id) {
        case TypeId::unknown:
        case TypeId::null_: return false;
        case TypeId::decimal:
            return type.length >= 1 && type.length <= kMaxDecimalPrecision && type.scale <= type.length;
        case TypeId::char_: return type.length >= 1 && type.length <= kMaxStringLength && type.scale == 0;
        case TypeId::varchar: return type.length <= kMaxStringLength && type.scale == 0;
        default: return type.length == 0 && type.scale == 0;
    }
}

std::optional<SqlError> check_column_list(const std::vector<std::uint32_t>& columns, std::size_t width,
                                          const std::string& what) {
    if (columns.empty()) {
        return error(SqlErrc::invalid_constraint, what + " has no columns");
    }
    std::set<std::uint32_t> seen;
    for (const std::uint32_t column : columns) {
        if (column >= width) {
            return error(SqlErrc::invalid_constraint, what + " names column index " + std::to_string(column) +
                                                          " outside the table");
        }
        if (!seen.insert(column).second) {
            return error(SqlErrc::invalid_constraint, what + " lists a column twice");
        }
    }
    return std::nullopt;
}

class Writer {
public:
    std::vector<std::byte> bytes;

    void u8(std::uint8_t value) { bytes.push_back(static_cast<std::byte>(value)); }
    void u32(std::uint32_t value) {
        const std::size_t at = grow(4);
        detail::store_le32(std::span<std::byte>(bytes).subspan(at, 4), value);
    }
    void u64(std::uint64_t value) {
        const std::size_t at = grow(8);
        detail::store_le64(std::span<std::byte>(bytes).subspan(at, 8), value);
    }
    void str(std::string_view text) {
        u32(static_cast<std::uint32_t>(text.size()));
        const std::size_t at = grow(text.size());
        if (!text.empty()) {
            std::memcpy(bytes.data() + at, text.data(), text.size());
        }
    }
    void opt_str(const std::optional<std::string>& text) {
        u8(text ? 1 : 0);
        if (text) {
            str(*text);
        }
    }
    void indexes(const std::vector<std::uint32_t>& values) {
        u32(static_cast<std::uint32_t>(values.size()));
        for (const std::uint32_t value : values) {
            u32(value);
        }
    }
    void key(const KeySchema& key_schema) {
        opt_str(key_schema.name);
        indexes(key_schema.columns);
    }

private:
    std::size_t grow(std::size_t count) {
        const std::size_t at = bytes.size();
        bytes.resize(at + count);
        return at;
    }
};

/// Bounds-checked reader. The first failure latches `ok = false` and every later read returns
/// zero values, so callers check `ok` once per record.
class Reader {
public:
    explicit Reader(std::span<const std::byte> data) noexcept : data_(data) {}

    bool ok{true};

    [[nodiscard]] std::size_t remaining() const noexcept { return data_.size() - at_; }

    std::uint8_t u8() noexcept {
        if (!take(1)) {
            return 0;
        }
        return static_cast<std::uint8_t>(data_[at_ - 1]);
    }
    std::uint32_t u32() noexcept {
        if (!take(4)) {
            return 0;
        }
        return detail::load_le32(data_.subspan(at_ - 4, 4));
    }
    std::uint64_t u64() noexcept {
        if (!take(8)) {
            return 0;
        }
        return detail::load_le64(data_.subspan(at_ - 8, 8));
    }
    std::string str() {
        const std::uint32_t size = u32();
        if (!take(size)) {
            return {};
        }
        return std::string(reinterpret_cast<const char*>(data_.data() + (at_ - size)), size);
    }
    std::optional<std::string> opt_str() {
        const std::uint8_t present = u8();
        if (present > 1) {
            ok = false;
        }
        if (present != 1) {
            return std::nullopt;
        }
        return str();
    }
    /// A count of items each at least `min_item_bytes` long; rejects counts the input cannot hold.
    std::uint32_t count(std::size_t min_item_bytes) noexcept {
        const std::uint32_t n = u32();
        if (ok && static_cast<std::size_t>(n) * min_item_bytes > remaining()) {
            ok = false;
            return 0;
        }
        return ok ? n : 0;
    }
    std::vector<std::uint32_t> indexes() {
        const std::uint32_t n = count(4);
        std::vector<std::uint32_t> values;
        values.reserve(n);
        for (std::uint32_t i = 0; i < n; ++i) {
            values.push_back(u32());
        }
        return values;
    }
    KeySchema key() {
        KeySchema key_schema;
        key_schema.name = opt_str();
        key_schema.columns = indexes();
        return key_schema;
    }

private:
    bool take(std::size_t count) noexcept {
        if (!ok || count > remaining()) {
            ok = false;
            return false;
        }
        at_ += count;
        return true;
    }

    std::span<const std::byte> data_;
    std::size_t at_{0};
};

std::optional<Expr> parse_stored_expr(const std::string& sql) {
    SqlResult<Expr> parsed = parse_expression(sql);
    if (!parsed) {
        return std::nullopt;
    }
    return std::move(parsed).value();
}

}  // namespace

const IndexSchema* TableSchema::find_index(std::string_view index_name) const noexcept {
    for (const IndexSchema& index : indexes) {
        if (index.name == index_name) {
            return &index;
        }
    }
    return nullptr;
}

std::optional<std::uint32_t> TableSchema::find_column(std::string_view column_name) const noexcept {
    for (std::size_t i = 0; i < columns.size(); ++i) {
        if (columns[i].name == column_name) {
            return static_cast<std::uint32_t>(i);
        }
    }
    return std::nullopt;
}

std::optional<SqlError> Catalog::validate(const TableSchema& schema, const TableMap& tables) {
    if (schema.name.empty()) {
        return error(SqlErrc::invalid_constraint, "table name is empty");
    }
    if (schema.columns.empty()) {
        return error(SqlErrc::invalid_constraint, "table \"" + schema.name + "\" has no columns");
    }
    std::set<std::string_view> names;
    for (const ColumnSchema& column : schema.columns) {
        if (column.name.empty()) {
            return error(SqlErrc::invalid_constraint, "column name is empty");
        }
        if (!names.insert(column.name).second) {
            return error(SqlErrc::duplicate_column, "column \"" + column.name + "\" specified more than once");
        }
        if (!valid_column_type(column.type)) {
            return error(SqlErrc::invalid_type, "column \"" + column.name + "\" has invalid type " +
                                                    to_string(column.type));
        }
    }
    const std::size_t width = schema.columns.size();
    if (schema.primary_key) {
        if (auto failure = check_column_list(schema.primary_key->columns, width, "PRIMARY KEY")) {
            return failure;
        }
        for (const std::uint32_t column : schema.primary_key->columns) {
            if (schema.columns[column].nullable) {
                return error(SqlErrc::invalid_constraint,
                             "primary key column \"" + schema.columns[column].name + "\" must be NOT NULL");
            }
        }
    }
    for (const KeySchema& key : schema.unique_keys) {
        if (auto failure = check_column_list(key.columns, width, "UNIQUE")) {
            return failure;
        }
    }
    for (const ForeignKeySchema& fk : schema.foreign_keys) {
        if (auto failure = check_column_list(fk.columns, width, "FOREIGN KEY")) {
            return failure;
        }
        const TableSchema* target = nullptr;
        if (fk.referenced_table == kSelfReference || fk.referenced_table == schema.id) {
            target = &schema;
        } else {
            for (const auto& [name, table] : tables) {
                if (table->id == fk.referenced_table) {
                    target = table.get();
                    break;
                }
            }
        }
        if (target == nullptr) {
            return error(SqlErrc::unknown_table, "foreign key references unknown table id " +
                                                     std::to_string(fk.referenced_table));
        }
        if (fk.referenced_columns.size() != fk.columns.size()) {
            return error(SqlErrc::invalid_constraint, "foreign key column counts differ");
        }
        if (auto failure = check_column_list(fk.referenced_columns, target->columns.size(), "REFERENCES")) {
            return failure;
        }
    }
    std::set<std::string_view> index_names;
    for (const IndexSchema& index : schema.indexes) {
        if (index.name.empty()) {
            return error(SqlErrc::invalid_constraint, "index name is empty");
        }
        if (!index_names.insert(index.name).second) {
            return error(SqlErrc::duplicate_table, "index \"" + index.name + "\" is defined twice");
        }
        if (auto failure = check_column_list(index.columns, width, "INDEX")) {
            return failure;
        }
    }
    return std::nullopt;
}

SqlResult<TableId> Catalog::create_table(TableSchema schema, bool if_not_exists) {
    const std::unique_lock lock(mutex_);
    if (const auto it = tables_.find(schema.name); it != tables_.end()) {
        if (if_not_exists) {
            return it->second->id;
        }
        return error(SqlErrc::duplicate_table, "table \"" + schema.name + "\" already exists");
    }
    schema.id = kSelfReference;
    if (auto failure = validate(schema, tables_)) {
        return *failure;
    }
    const TableId id = next_id_++;
    schema.id = id;
    for (ForeignKeySchema& fk : schema.foreign_keys) {
        if (fk.referenced_table == kSelfReference) {
            fk.referenced_table = id;
        }
    }
    std::string name = schema.name;
    tables_.emplace(std::move(name), std::make_shared<const TableSchema>(std::move(schema)));
    ++version_;
    return id;
}

SqlResult<TableId> Catalog::drop_table(std::string_view name, bool if_exists) {
    const std::unique_lock lock(mutex_);
    const auto it = tables_.find(name);
    if (it == tables_.end()) {
        if (if_exists) {
            return TableId{0};
        }
        return error(SqlErrc::unknown_table, "table \"" + std::string(name) + "\" does not exist");
    }
    const TableId id = it->second->id;
    for (const auto& [other_name, other] : tables_) {
        if (other->id == id) {
            continue;
        }
        for (const ForeignKeySchema& fk : other->foreign_keys) {
            if (fk.referenced_table == id) {
                return error(SqlErrc::dependent_objects, "cannot drop table \"" + std::string(name) +
                                                             "\": table \"" + other_name + "\" references it");
            }
        }
    }
    tables_.erase(it);
    ++version_;
    return id;
}

SqlResult<TableId> Catalog::create_index(std::string_view table, IndexSchema index, bool if_not_exists) {
    const std::unique_lock lock(mutex_);
    for (const auto& [name, schema] : tables_) {
        if (schema->find_index(index.name) != nullptr) {
            if (if_not_exists) {
                return schema->id;
            }
            return error(SqlErrc::duplicate_table, "index \"" + index.name + "\" already exists");
        }
    }
    const auto it = tables_.find(table);
    if (it == tables_.end()) {
        return error(SqlErrc::unknown_table, "table \"" + std::string(table) + "\" does not exist");
    }
    TableSchema updated = *it->second;
    updated.indexes.push_back(std::move(index));
    if (auto failure = validate(updated, tables_)) {
        return *failure;
    }
    const TableId id = updated.id;
    it->second = std::make_shared<const TableSchema>(std::move(updated));
    ++version_;
    return id;
}

SqlResult<TableId> Catalog::drop_index(std::string_view index_name, bool if_exists) {
    const std::unique_lock lock(mutex_);
    for (auto& [name, schema] : tables_) {
        if (schema->find_index(index_name) == nullptr) {
            continue;
        }
        TableSchema updated = *schema;
        std::erase_if(updated.indexes, [&](const IndexSchema& index) { return index.name == index_name; });
        const TableId id = updated.id;
        schema = std::make_shared<const TableSchema>(std::move(updated));
        ++version_;
        return id;
    }
    if (if_exists) {
        return TableId{0};
    }
    return error(SqlErrc::unknown_table, "index \"" + std::string(index_name) + "\" does not exist");
}

std::shared_ptr<const TableSchema> Catalog::find_index_table(std::string_view index_name) const {
    const std::shared_lock lock(mutex_);
    for (const auto& [name, schema] : tables_) {
        if (schema->find_index(index_name) != nullptr) {
            return schema;
        }
    }
    return nullptr;
}

std::shared_ptr<const TableSchema> Catalog::find_table(std::string_view name) const {
    const std::shared_lock lock(mutex_);
    const auto it = tables_.find(name);
    return it == tables_.end() ? nullptr : it->second;
}

std::shared_ptr<const TableSchema> Catalog::find_table(TableId id) const {
    const std::shared_lock lock(mutex_);
    for (const auto& [name, table] : tables_) {
        if (table->id == id) {
            return table;
        }
    }
    return nullptr;
}

std::vector<std::shared_ptr<const TableSchema>> Catalog::tables() const {
    std::vector<std::shared_ptr<const TableSchema>> result;
    {
        const std::shared_lock lock(mutex_);
        result.reserve(tables_.size());
        for (const auto& [name, table] : tables_) {
            result.push_back(table);
        }
    }
    std::sort(result.begin(), result.end(), [](const auto& a, const auto& b) { return a->id < b->id; });
    return result;
}

std::uint64_t Catalog::version() const {
    const std::shared_lock lock(mutex_);
    return version_;
}

std::vector<std::byte> Catalog::serialize() const {
    const std::vector<std::shared_ptr<const TableSchema>> all = tables();
    Writer out;
    for (const char c : kMagic) {
        out.u8(static_cast<std::uint8_t>(c));
    }
    out.u32(kFormatVersion);
    {
        const std::shared_lock lock(mutex_);
        out.u32(next_id_);
        out.u64(version_);
    }
    out.u32(static_cast<std::uint32_t>(all.size()));
    for (const auto& table : all) {
        out.u32(table->id);
        out.str(table->name);
        out.u32(static_cast<std::uint32_t>(table->columns.size()));
        for (const ColumnSchema& column : table->columns) {
            out.str(column.name);
            out.u8(static_cast<std::uint8_t>(column.type.id));
            out.u32(column.type.length);
            out.u32(column.type.scale);
            out.u8(static_cast<std::uint8_t>((column.nullable ? kFlagNullable : 0) |
                                             (column.default_value ? kFlagHasDefault : 0)));
            if (column.default_value) {
                out.str(to_sql(*column.default_value));
            }
        }
        out.u8(table->primary_key ? 1 : 0);
        if (table->primary_key) {
            out.key(*table->primary_key);
        }
        out.u32(static_cast<std::uint32_t>(table->unique_keys.size()));
        for (const KeySchema& key : table->unique_keys) {
            out.key(key);
        }
        out.u32(static_cast<std::uint32_t>(table->checks.size()));
        for (const CheckSchema& check : table->checks) {
            out.opt_str(check.name);
            out.str(to_sql(check.condition));
        }
        out.u32(static_cast<std::uint32_t>(table->foreign_keys.size()));
        for (const ForeignKeySchema& fk : table->foreign_keys) {
            out.opt_str(fk.name);
            out.indexes(fk.columns);
            out.u32(fk.referenced_table);
            out.indexes(fk.referenced_columns);
        }
        out.u32(static_cast<std::uint32_t>(table->indexes.size()));
        for (const IndexSchema& index : table->indexes) {
            out.str(index.name);
            out.u8(index.unique ? 1 : 0);
            out.indexes(index.columns);
        }
    }
    out.u32(detail::crc32c(out.bytes));
    return std::move(out.bytes);
}

SqlResult<std::size_t> Catalog::deserialize(std::span<const std::byte> bytes) {
    const auto corrupt = [](const std::string& why) { return error(SqlErrc::catalog_corrupt, "catalog " + why); };
    constexpr std::size_t kHeader = kMagic.size() + 4 + 4 + 8 + 4;
    if (bytes.size() < kHeader + 4) {
        return corrupt("is truncated");
    }
    const std::span<const std::byte> body = bytes.first(bytes.size() - 4);
    if (detail::crc32c(body) != detail::load_le32(bytes.last(4))) {
        return corrupt("checksum mismatch");
    }
    if (std::memcmp(body.data(), kMagic.data(), kMagic.size()) != 0) {
        return corrupt("has a bad magic number");
    }
    Reader in(body.subspan(kMagic.size()));
    const std::uint32_t format = in.u32();
    if (format < 1 || format > kFormatVersion) {
        return corrupt("has an unsupported format version");
    }
    const TableId next_id = in.u32();
    const std::uint64_t version = in.u64();

    TableMap loaded;
    std::set<TableId> ids;
    // Smallest possible table record: id, empty name, counts and flags.
    const std::uint32_t table_count = in.count(4 + 4 + 4 + 1 + 4 + 4 + 4);
    for (std::uint32_t t = 0; t < table_count && in.ok; ++t) {
        TableSchema table;
        table.id = in.u32();
        table.name = in.str();
        const std::uint32_t column_count = in.count(4 + 1 + 4 + 4 + 1);
        for (std::uint32_t c = 0; c < column_count && in.ok; ++c) {
            ColumnSchema column;
            column.name = in.str();
            const std::uint8_t type_id = in.u8();
            column.type.length = in.u32();
            column.type.scale = in.u32();
            const std::uint8_t flags = in.u8();
            if (type_id > static_cast<std::uint8_t>(TypeId::timestamp) || (flags & ~(kFlagNullable | kFlagHasDefault)) != 0) {
                return corrupt("has an invalid column descriptor");
            }
            column.type.id = static_cast<TypeId>(type_id);
            column.nullable = (flags & kFlagNullable) != 0;
            if ((flags & kFlagHasDefault) != 0) {
                column.default_value = parse_stored_expr(in.str());
                if (in.ok && !column.default_value) {
                    return corrupt("has an unparsable DEFAULT expression");
                }
            }
            table.columns.push_back(std::move(column));
        }
        const std::uint8_t has_pk = in.u8();
        if (has_pk > 1) {
            return corrupt("has an invalid primary key flag");
        }
        if (has_pk == 1) {
            table.primary_key = in.key();
        }
        const std::uint32_t unique_count = in.count(1 + 4);
        for (std::uint32_t i = 0; i < unique_count && in.ok; ++i) {
            table.unique_keys.push_back(in.key());
        }
        const std::uint32_t check_count = in.count(1 + 4);
        for (std::uint32_t i = 0; i < check_count && in.ok; ++i) {
            CheckSchema check;
            check.name = in.opt_str();
            auto condition = parse_stored_expr(in.str());
            if (in.ok && !condition) {
                return corrupt("has an unparsable CHECK expression");
            }
            if (condition) {
                check.condition = std::move(*condition);
            }
            table.checks.push_back(std::move(check));
        }
        const std::uint32_t fk_count = in.count(1 + 4 + 4 + 4);
        for (std::uint32_t i = 0; i < fk_count && in.ok; ++i) {
            ForeignKeySchema fk;
            fk.name = in.opt_str();
            fk.columns = in.indexes();
            fk.referenced_table = in.u32();
            fk.referenced_columns = in.indexes();
            table.foreign_keys.push_back(std::move(fk));
        }
        const std::uint32_t index_count = format >= 2 ? in.count(4 + 1 + 4) : 0;
        for (std::uint32_t i = 0; i < index_count && in.ok; ++i) {
            IndexSchema index;
            index.name = in.str();
            const std::uint8_t unique = in.u8();
            if (unique > 1) {
                return corrupt("has an invalid index flag");
            }
            index.unique = unique == 1;
            index.columns = in.indexes();
            table.indexes.push_back(std::move(index));
        }
        if (!in.ok) {
            break;
        }
        if (table.id == 0 || table.id >= next_id || !ids.insert(table.id).second) {
            return corrupt("has an invalid or duplicate table id");
        }
        if (loaded.count(table.name) != 0) {
            return corrupt("has duplicate table \"" + table.name + "\"");
        }
        std::string name = table.name;
        loaded.emplace(std::move(name), std::make_shared<const TableSchema>(std::move(table)));
    }
    if (!in.ok) {
        return corrupt("is truncated or has an out-of-range length");
    }
    if (in.remaining() != 0) {
        return corrupt("has trailing bytes");
    }
    // Foreign keys may point at tables stored later, so validate once all are loaded.
    std::set<std::string_view> index_names;
    for (const auto& [name, table] : loaded) {
        for (const IndexSchema& index : table->indexes) {
            if (!index_names.insert(index.name).second) {
                return corrupt("has duplicate index \"" + index.name + "\"");
            }
        }
    }
    for (const auto& [name, table] : loaded) {
        for (const ForeignKeySchema& fk : table->foreign_keys) {
            if (fk.referenced_table == kSelfReference) {
                return corrupt("has an unresolved self-reference");
            }
        }
        if (auto failure = validate(*table, loaded)) {
            return corrupt("table \"" + name + "\" is invalid: " + failure->message);
        }
    }
    const std::size_t count = loaded.size();
    const std::unique_lock lock(mutex_);
    tables_ = std::move(loaded);
    next_id_ = next_id;
    version_ = version + 1;  // Loading is itself a change.
    return count;
}

}  // namespace blackbox::storage::sql
