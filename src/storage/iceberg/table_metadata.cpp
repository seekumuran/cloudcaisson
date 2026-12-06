#include "blackbox/storage/iceberg/table_metadata.hpp"

#include "json.hpp"

#include <set>

namespace blackbox::storage::iceberg {

using detail::Json;

namespace {

constexpr std::int32_t kUnpartitionedLastPartitionId = 999;

std::optional<IcebergType> type_named(std::string_view name) {
    if (name == "int") {
        return IcebergType::int32;
    }
    if (name == "long") {
        return IcebergType::int64;
    }
    if (name == "string") {
        return IcebergType::string;
    }
    if (name == "binary") {
        return IcebergType::binary;
    }
    return std::nullopt;
}

// --- reading helpers: each returns false on a missing or mistyped field ---------------------

bool get_int(const Json& object, std::string_view key, std::int64_t& out) {
    const Json* value = object.find(key);
    if (value == nullptr || !value->is_int()) {
        return false;
    }
    out = value->as_int();
    return true;
}

bool get_i32(const Json& object, std::string_view key, std::int32_t& out) {
    std::int64_t wide = 0;
    if (!get_int(object, key, wide) || wide < INT32_MIN || wide > INT32_MAX) {
        return false;
    }
    out = static_cast<std::int32_t>(wide);
    return true;
}

bool get_string(const Json& object, std::string_view key, std::string& out) {
    const Json* value = object.find(key);
    if (value == nullptr || !value->is_string()) {
        return false;
    }
    out = value->as_string();
    return true;
}

const Json* get_array(const Json& object, std::string_view key) {
    const Json* value = object.find(key);
    return value != nullptr && value->is_array() ? value : nullptr;
}

bool get_string_map(const Json& object, std::string_view key, Properties& out) {
    const Json* value = object.find(key);
    if (value == nullptr) {
        return true;  // optional
    }
    if (!value->is_object()) {
        return false;
    }
    for (const auto& [k, v] : value->fields()) {
        if (!v.is_string()) {
            return false;
        }
        out.emplace_back(k, v.as_string());
    }
    return true;
}

Json string_map(const Properties& map) {
    Json out = Json::object();
    for (const auto& [k, v] : map) {
        out.set(k, v);
    }
    return out;
}

Json schema_json(const IcebergSchema& schema) {
    Json fields = Json::array();
    for (const SchemaField& field : schema.fields) {
        fields.push(Json::object()
                        .set("id", field.id)
                        .set("name", field.name)
                        .set("required", field.required)
                        .set("type", to_string(field.type)));
    }
    return Json::object().set("type", "struct").set("schema-id", schema.schema_id).set("fields", std::move(fields));
}

std::error_code parse_schema(const Json& json, IcebergSchema& out) {
    std::string type;
    const Json* fields = get_array(json, "fields");
    if (!json.is_object() || !get_string(json, "type", type) || type != "struct" ||
        !get_i32(json, "schema-id", out.schema_id) || fields == nullptr) {
        return StorageErrc::iceberg_corrupt;
    }
    for (const Json& item : fields->items()) {
        SchemaField field;
        const Json* required = item.find("required");
        const Json* field_type = item.find("type");
        if (!item.is_object() || !get_i32(item, "id", field.id) || !get_string(item, "name", field.name) ||
            required == nullptr || !required->is_bool() || field_type == nullptr) {
            return StorageErrc::iceberg_corrupt;
        }
        field.required = required->as_bool();
        if (!field_type->is_string()) {
            return StorageErrc::unsupported_format;  // nested struct/list/map types
        }
        const auto parsed = type_named(field_type->as_string());
        if (!parsed) {
            return StorageErrc::unsupported_format;
        }
        field.type = *parsed;
        out.fields.push_back(std::move(field));
    }
    return validate_schema(out) ? make_error_code(StorageErrc::iceberg_corrupt) : std::error_code{};
}

}  // namespace

const char* to_string(IcebergType type) noexcept {
    switch (type) {
        case IcebergType::int32: return "int";
        case IcebergType::int64: return "long";
        case IcebergType::string: return "string";
        case IcebergType::binary: return "binary";
    }
    return "unknown";
}

const SchemaField* IcebergSchema::field(std::int32_t id) const noexcept {
    for (const SchemaField& f : fields) {
        if (f.id == id) {
            return &f;
        }
    }
    return nullptr;
}

const SchemaField* IcebergSchema::field(std::string_view name) const noexcept {
    for (const SchemaField& f : fields) {
        if (f.name == name) {
            return &f;
        }
    }
    return nullptr;
}

std::error_code validate_schema(const IcebergSchema& schema) {
    if (schema.fields.empty()) {
        return StorageErrc::invalid_argument;
    }
    std::set<std::int32_t> ids;
    std::set<std::string> names;
    for (const SchemaField& field : schema.fields) {
        if (field.id <= 0 || field.name.empty() || !ids.insert(field.id).second || !names.insert(field.name).second) {
            return StorageErrc::invalid_argument;
        }
    }
    return {};
}

std::optional<std::string> Snapshot::summary_value(std::string_view key) const {
    for (const auto& [k, v] : summary) {
        if (k == key) {
            return v;
        }
    }
    return std::nullopt;
}

const IcebergSchema* TableMetadata::current_schema() const noexcept {
    for (const IcebergSchema& schema : schemas) {
        if (schema.schema_id == current_schema_id) {
            return &schema;
        }
    }
    return nullptr;
}

const Snapshot* TableMetadata::snapshot(std::int64_t id) const noexcept {
    for (const Snapshot& s : snapshots) {
        if (s.snapshot_id == id) {
            return &s;
        }
    }
    return nullptr;
}

const Snapshot* TableMetadata::current_snapshot() const noexcept {
    return current_snapshot_id ? snapshot(*current_snapshot_id) : nullptr;
}

const Snapshot* TableMetadata::snapshot_as_of(std::int64_t timestamp_ms) const noexcept {
    const Snapshot* found = nullptr;
    for (const SnapshotLogEntry& entry : snapshot_log) {
        if (entry.timestamp_ms > timestamp_ms) {
            break;
        }
        found = snapshot(entry.snapshot_id);
    }
    return found;
}

std::string table_metadata_to_json(const TableMetadata& m) {
    Json schemas = Json::array();
    for (const IcebergSchema& schema : m.schemas) {
        schemas.push(schema_json(schema));
    }
    Json root = Json::object();
    root.set("format-version", m.format_version)
        .set("table-uuid", m.table_uuid)
        .set("location", m.location)
        .set("last-sequence-number", m.last_sequence_number)
        .set("last-updated-ms", m.last_updated_ms)
        .set("last-column-id", m.last_column_id)
        .set("current-schema-id", m.current_schema_id)
        .set("schemas", std::move(schemas))
        .set("default-spec-id", 0)
        .set("partition-specs", Json::array().push(Json::object().set("spec-id", 0).set("fields", Json::array())))
        .set("last-partition-id", kUnpartitionedLastPartitionId)
        .set("default-sort-order-id", 0)
        .set("sort-orders", Json::array().push(Json::object().set("order-id", 0).set("fields", Json::array())))
        .set("properties", string_map(m.properties));
    if (m.current_snapshot_id) {
        root.set("current-snapshot-id", *m.current_snapshot_id);
        root.set("refs", Json::object().set(
                             "main", Json::object().set("snapshot-id", *m.current_snapshot_id).set("type", "branch")));
    } else {
        root.set("refs", Json::object());
    }
    Json snapshots = Json::array();
    for (const Snapshot& s : m.snapshots) {
        Json snapshot = Json::object();
        snapshot.set("snapshot-id", s.snapshot_id);
        if (s.parent_snapshot_id) {
            snapshot.set("parent-snapshot-id", *s.parent_snapshot_id);
        }
        snapshot.set("sequence-number", s.sequence_number)
            .set("timestamp-ms", s.timestamp_ms)
            .set("manifest-list", s.manifest_list)
            .set("summary", string_map(s.summary))
            .set("schema-id", s.schema_id);
        snapshots.push(std::move(snapshot));
    }
    root.set("snapshots", std::move(snapshots));
    Json snapshot_log = Json::array();
    for (const SnapshotLogEntry& e : m.snapshot_log) {
        snapshot_log.push(Json::object().set("timestamp-ms", e.timestamp_ms).set("snapshot-id", e.snapshot_id));
    }
    root.set("snapshot-log", std::move(snapshot_log));
    Json metadata_log = Json::array();
    for (const MetadataLogEntry& e : m.metadata_log) {
        metadata_log.push(Json::object().set("timestamp-ms", e.timestamp_ms).set("metadata-file", e.metadata_file));
    }
    root.set("metadata-log", std::move(metadata_log));
    return root.dump() + "\n";
}

std::error_code parse_table_metadata(std::string_view text, TableMetadata& out) {
    Json root;
    std::string error;
    if (!detail::parse_json(text, root, error) || !root.is_object()) {
        return StorageErrc::iceberg_corrupt;
    }
    TableMetadata m;
    if (!get_i32(root, "format-version", m.format_version)) {
        return StorageErrc::iceberg_corrupt;
    }
    if (m.format_version != 2) {
        return StorageErrc::unsupported_format;
    }
    const Json* schemas = get_array(root, "schemas");
    if (!get_string(root, "table-uuid", m.table_uuid) || !get_string(root, "location", m.location) ||
        !get_int(root, "last-sequence-number", m.last_sequence_number) ||
        !get_int(root, "last-updated-ms", m.last_updated_ms) || !get_i32(root, "last-column-id", m.last_column_id) ||
        !get_i32(root, "current-schema-id", m.current_schema_id) || schemas == nullptr ||
        !get_string_map(root, "properties", m.properties)) {
        return StorageErrc::iceberg_corrupt;
    }
    for (const Json& item : schemas->items()) {
        IcebergSchema schema;
        if (std::error_code ec = parse_schema(item, schema)) {
            return ec;
        }
        m.schemas.push_back(std::move(schema));
    }
    if (m.current_schema() == nullptr) {
        return StorageErrc::iceberg_corrupt;
    }

    // Partitioning and sort order: only the unpartitioned / unsorted defaults.
    std::int32_t default_spec = 0;
    const Json* specs = get_array(root, "partition-specs");
    if (!get_i32(root, "default-spec-id", default_spec) || specs == nullptr) {
        return StorageErrc::iceberg_corrupt;
    }
    for (const Json& spec : specs->items()) {
        std::int32_t id = 0;
        const Json* fields = get_array(spec, "fields");
        if (!get_i32(spec, "spec-id", id) || fields == nullptr) {
            return StorageErrc::iceberg_corrupt;
        }
        if (!fields->items().empty()) {
            return StorageErrc::unsupported_format;  // partitioned tables
        }
    }

    const Json* current = root.find("current-snapshot-id");
    if (current != nullptr && current->is_int() && current->as_int() != -1) {
        m.current_snapshot_id = current->as_int();
    } else if (current != nullptr && !current->is_null() && !current->is_int()) {
        return StorageErrc::iceberg_corrupt;
    }
    if (const Json* snapshots = get_array(root, "snapshots")) {
        for (const Json& item : snapshots->items()) {
            Snapshot s;
            if (!get_int(item, "snapshot-id", s.snapshot_id) || !get_int(item, "sequence-number", s.sequence_number) ||
                !get_int(item, "timestamp-ms", s.timestamp_ms) || !get_string(item, "manifest-list", s.manifest_list) ||
                !get_string_map(item, "summary", s.summary)) {
                return StorageErrc::iceberg_corrupt;
            }
            std::int64_t parent = 0;
            if (get_int(item, "parent-snapshot-id", parent)) {
                s.parent_snapshot_id = parent;
            }
            if (item.find("schema-id") != nullptr && !get_i32(item, "schema-id", s.schema_id)) {
                return StorageErrc::iceberg_corrupt;
            }
            if (m.snapshot(s.snapshot_id) != nullptr || s.sequence_number > m.last_sequence_number ||
                !s.summary_value("operation")) {
                return StorageErrc::iceberg_corrupt;
            }
            m.snapshots.push_back(std::move(s));
        }
    }
    if (m.current_snapshot_id && m.current_snapshot() == nullptr) {
        return StorageErrc::iceberg_corrupt;
    }
    if (const Json* log = get_array(root, "snapshot-log")) {
        for (const Json& item : log->items()) {
            SnapshotLogEntry e;
            if (!get_int(item, "timestamp-ms", e.timestamp_ms) || !get_int(item, "snapshot-id", e.snapshot_id)) {
                return StorageErrc::iceberg_corrupt;
            }
            m.snapshot_log.push_back(e);
        }
    }
    if (const Json* log = get_array(root, "metadata-log")) {
        for (const Json& item : log->items()) {
            MetadataLogEntry e;
            if (!get_int(item, "timestamp-ms", e.timestamp_ms) || !get_string(item, "metadata-file", e.metadata_file)) {
                return StorageErrc::iceberg_corrupt;
            }
            m.metadata_log.push_back(std::move(e));
        }
    }
    out = std::move(m);
    return {};
}

}  // namespace blackbox::storage::iceberg
