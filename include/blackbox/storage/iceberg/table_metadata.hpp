#pragma once

// Apache Iceberg table metadata (format version 2): the model and its JSON form
// (`v<N>.metadata.json`).
//
// Supported subset: primitive columns of type int, long, string and binary; unpartitioned
// tables (partition spec 0 with no fields, last-partition-id 999) and the unsorted sort
// order 0. A table using anything else is read as unsupported_format, never misread.
//
// The JSON keys and shapes follow the Iceberg spec, "Table Metadata Fields":
//   format-version, table-uuid, location, last-sequence-number, last-updated-ms,
//   last-column-id, schemas, current-schema-id, partition-specs, default-spec-id,
//   last-partition-id, sort-orders, default-sort-order-id, properties, current-snapshot-id,
//   refs ("main" branch), snapshots, snapshot-log, metadata-log.

#include "blackbox/storage/storage_error.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace blackbox::storage::iceberg {

enum class IcebergType : std::uint8_t {
    int32,   ///< "int"
    int64,   ///< "long"
    string,  ///< "string" (UTF-8)
    binary,  ///< "binary"
};

[[nodiscard]] const char* to_string(IcebergType type) noexcept;

struct SchemaField {
    std::int32_t id{0};
    std::string name;
    bool required{true};
    IcebergType type{IcebergType::int64};
    friend bool operator==(const SchemaField&, const SchemaField&) = default;
};

struct IcebergSchema {
    std::int32_t schema_id{0};
    std::vector<SchemaField> fields;

    [[nodiscard]] const SchemaField* field(std::int32_t id) const noexcept;
    [[nodiscard]] const SchemaField* field(std::string_view name) const noexcept;
    friend bool operator==(const IcebergSchema&, const IcebergSchema&) = default;
};

/// Positive field ids, unique ids and names, at least one field.
std::error_code validate_schema(const IcebergSchema& schema);

using Properties = std::vector<std::pair<std::string, std::string>>;

struct Snapshot {
    std::int64_t snapshot_id{0};
    std::optional<std::int64_t> parent_snapshot_id;
    std::int64_t sequence_number{0};
    std::int64_t timestamp_ms{0};
    std::string manifest_list;
    Properties summary;  ///< "operation" first, then counters and user keys.
    std::int32_t schema_id{0};

    [[nodiscard]] std::optional<std::string> summary_value(std::string_view key) const;
    friend bool operator==(const Snapshot&, const Snapshot&) = default;
};

struct SnapshotLogEntry {
    std::int64_t timestamp_ms{0};
    std::int64_t snapshot_id{0};
    friend bool operator==(const SnapshotLogEntry&, const SnapshotLogEntry&) = default;
};

struct MetadataLogEntry {
    std::int64_t timestamp_ms{0};
    std::string metadata_file;
    friend bool operator==(const MetadataLogEntry&, const MetadataLogEntry&) = default;
};

struct TableMetadata {
    std::int32_t format_version{2};
    std::string table_uuid;
    std::string location;
    std::int64_t last_sequence_number{0};
    std::int64_t last_updated_ms{0};
    std::int32_t last_column_id{0};
    std::vector<IcebergSchema> schemas;
    std::int32_t current_schema_id{0};
    Properties properties;
    std::optional<std::int64_t> current_snapshot_id;
    std::vector<Snapshot> snapshots;
    std::vector<SnapshotLogEntry> snapshot_log;
    std::vector<MetadataLogEntry> metadata_log;

    [[nodiscard]] const IcebergSchema* current_schema() const noexcept;
    [[nodiscard]] const Snapshot* snapshot(std::int64_t id) const noexcept;
    [[nodiscard]] const Snapshot* current_snapshot() const noexcept;
    /// The snapshot that was current at `timestamp_ms` (from the snapshot log), or null.
    [[nodiscard]] const Snapshot* snapshot_as_of(std::int64_t timestamp_ms) const noexcept;
    friend bool operator==(const TableMetadata&, const TableMetadata&) = default;
};

[[nodiscard]] std::string table_metadata_to_json(const TableMetadata& metadata);
/// Parses and validates metadata JSON: iceberg_corrupt on malformed JSON or a broken
/// invariant (dangling snapshot ids, sequence numbers out of order, …), unsupported_format on
/// features outside the supported subset.
std::error_code parse_table_metadata(std::string_view json, TableMetadata& out);

}  // namespace blackbox::storage::iceberg
