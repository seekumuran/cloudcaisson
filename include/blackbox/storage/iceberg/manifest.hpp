#pragma once

// Iceberg v2 manifests and manifest lists, as Avro object container files with the spec's
// schemas and field ids (Iceberg spec, "Manifests" and "Manifest Lists").
//
// Manifest (one per batch of data files): manifest_entry records of
//   status (0 EXISTING, 1 ADDED, 2 DELETED), snapshot_id, sequence_number,
//   file_sequence_number, data_file { content, file_path, file_format, partition {},
//   record_count, file_size_in_bytes, value_counts, null_value_counts, lower_bounds,
//   upper_bounds, … }.
// Header metadata: schema, schema-id, partition-spec, partition-spec-id, format-version, content.
//
// Manifest list (one per snapshot): manifest_file records of
//   manifest_path, manifest_length, partition_spec_id, content, sequence_number,
//   min_sequence_number, added_snapshot_id, added/existing/deleted files and rows counts.
// Header metadata: snapshot-id, parent-snapshot-id, sequence-number, format-version.
//
// Sequence-number inheritance: an ADDED entry may leave snapshot_id, sequence_number and
// file_sequence_number unset (null in the file). decode_manifest() given the manifest's list
// entry fills them in from it, so one manifest can be committed under whatever sequence number
// the commit finally wins, without being rewritten on retry. Bounds use Iceberg's single-value serialization (int: 4 bytes LE,
// long: 8 bytes LE, string: UTF-8, binary: raw).

#include "blackbox/storage/iceberg/table_metadata.hpp"

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <system_error>
#include <vector>

namespace blackbox::storage::iceberg {

struct DataFile {
    std::string path;
    std::string format{"PARQUET"};
    std::int64_t record_count{0};
    std::int64_t file_size_in_bytes{0};
    std::map<std::int32_t, std::int64_t> value_counts;
    std::map<std::int32_t, std::int64_t> null_value_counts;
    std::map<std::int32_t, std::vector<std::byte>> lower_bounds;
    std::map<std::int32_t, std::vector<std::byte>> upper_bounds;
    friend bool operator==(const DataFile&, const DataFile&) = default;
};

enum class EntryStatus : std::int32_t {
    existing = 0,
    added = 1,
    deleted = 2,
};

struct ManifestEntry {
    EntryStatus status{EntryStatus::added};
    std::optional<std::int64_t> snapshot_id;
    std::optional<std::int64_t> sequence_number;       ///< Data sequence number.
    std::optional<std::int64_t> file_sequence_number;
    DataFile file;
    friend bool operator==(const ManifestEntry&, const ManifestEntry&) = default;
};

struct ManifestFile {
    std::string path;
    std::int64_t length{0};
    std::int32_t partition_spec_id{0};
    std::int64_t sequence_number{0};
    std::int64_t min_sequence_number{0};
    std::int64_t added_snapshot_id{0};
    std::int32_t added_files_count{0};
    std::int32_t existing_files_count{0};
    std::int32_t deleted_files_count{0};
    std::int64_t added_rows_count{0};
    std::int64_t existing_rows_count{0};
    std::int64_t deleted_rows_count{0};
    friend bool operator==(const ManifestFile&, const ManifestFile&) = default;
};

void encode_manifest(const IcebergSchema& schema, std::span<const ManifestEntry> entries, std::vector<std::byte>& out);
/// Decodes a manifest. With `owner` (its manifest-list entry), ADDED entries' missing snapshot
/// id and sequence numbers are inherited from it.
std::error_code decode_manifest(std::span<const std::byte> file, std::vector<ManifestEntry>& out,
                                const ManifestFile* owner = nullptr);

void encode_manifest_list(std::int64_t snapshot_id, std::optional<std::int64_t> parent_snapshot_id,
                          std::int64_t sequence_number, std::span<const ManifestFile> manifests,
                          std::vector<std::byte>& out);
std::error_code decode_manifest_list(std::span<const std::byte> file, std::vector<ManifestFile>& out);

/// Iceberg single-value serialization of an int / long bound.
[[nodiscard]] std::vector<std::byte> bound_of(std::int32_t value);
[[nodiscard]] std::vector<std::byte> bound_of(std::int64_t value);

}  // namespace blackbox::storage::iceberg
