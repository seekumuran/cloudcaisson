#pragma once

// Iceberg catalog and table operations over an ObjectStore.
//
// Layout (Hadoop-catalog style, file-system friendly):
//   <warehouse>/<namespace>/<table>/metadata/v<N>.metadata.json   table metadata, N = 1, 2, …
//   <warehouse>/<namespace>/<table>/metadata/version-hint.text    advisory: latest N
//   <warehouse>/<namespace>/<table>/metadata/<uuid>-m0.avro       manifests
//   <warehouse>/<namespace>/<table>/metadata/snap-<id>-<n>-<uuid>.avro   manifest lists
//   <warehouse>/<namespace>/<table>/data/…                        data files
//
// Atomic commits (optimistic concurrency):
//   1. read the current metadata v<N> (the base);
//   2. write the new manifests and the manifest list (unique names, unreachable so far);
//   3. put_if_absent(v<N+1>.metadata.json): the single atomic step that publishes the snapshot;
//   4. update version-hint.text (best effort: loaders probe past a stale hint).
// Losing step 3 to another writer (already_exists) means: reload, re-apply the change to the
// new base, retry (up to CommitOptions::max_attempts, then commit_conflict). A crash anywhere
// before step 3 leaves only unreferenced files; readers never see a partial snapshot.
//
// Point-in-time reads: a Table holds one immutable metadata version until refresh(), and
// plan_files() resolves a snapshot (current, by id, or as of a timestamp) through its own
// manifest list, so concurrent commits never change what an in-flight query reads.

#include "blackbox/storage/iceberg/manifest.hpp"
#include "blackbox/storage/iceberg/object_store.hpp"
#include "blackbox/storage/iceberg/table_metadata.hpp"
#include "blackbox/storage/parquet/parquet_writer.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <system_error>
#include <vector>

namespace blackbox::storage::iceberg {

struct TableIdentifier {
    std::string ns;
    std::string name;
    friend bool operator==(const TableIdentifier&, const TableIdentifier&) = default;
};

struct CatalogOptions {
    /// Milliseconds since the epoch; injectable for deterministic time-travel tests.
    std::function<std::int64_t()> clock;
    /// Seeds snapshot ids and UUIDs; 0 uses std::random_device.
    std::uint64_t seed{0};
};

struct CommitOptions {
    int max_attempts{16};
    /// Extra snapshot summary entries (for example a CDC position).
    Properties summary;
};

struct CommitReport {
    std::int64_t snapshot_id{0};
    std::int64_t sequence_number{0};
    std::int64_t metadata_version{0};
    int attempts{0};
};

struct ScanOptions {
    std::optional<std::int64_t> snapshot_id;
    std::optional<std::int64_t> as_of_timestamp_ms;
};

struct ScanTask {
    DataFile file;
    std::int64_t data_sequence_number{0};
    std::int64_t added_snapshot_id{0};
};

struct ScanPlan {
    std::optional<Snapshot> snapshot;  ///< Empty for a table with no snapshots yet.
    std::vector<ScanTask> tasks;       ///< Live data files, in manifest order.
};

class Catalog;

class Table {
public:
    [[nodiscard]] const TableIdentifier& identifier() const noexcept { return id_; }
    [[nodiscard]] const TableMetadata& metadata() const noexcept { return metadata_; }
    /// N of the v<N>.metadata.json this handle reads.
    [[nodiscard]] std::int64_t version() const noexcept { return version_; }
    [[nodiscard]] std::string metadata_location() const;

    /// Loads the latest metadata version.
    std::error_code refresh();

    /// Commits an "append" snapshot adding `files`.
    std::error_code append(std::span<const DataFile> files, const CommitOptions& options = {},
                           CommitReport* report = nullptr);
    /// Commits a "delete" snapshot removing the files at `paths` (each must be live: not_found
    /// otherwise). Manifests holding them are rewritten with DELETED / EXISTING entries.
    std::error_code delete_files(std::span<const std::string> paths, const CommitOptions& options = {},
                                 CommitReport* report = nullptr);

    /// The live data files of a snapshot of this handle's metadata version.
    std::error_code plan_files(const ScanOptions& options, ScanPlan& out) const;

    /// Location for a new data file of this table: <location>/data/<name>.
    [[nodiscard]] std::string data_location(const std::string& name) const;

private:
    friend class Catalog;
    Table(Catalog& catalog, TableIdentifier id, TableMetadata metadata, std::int64_t version);

    using Mutation = std::function<std::error_code(const TableMetadata& base, std::int64_t snapshot_id,
                                                   std::int64_t sequence_number, std::vector<ManifestFile>& manifests,
                                                   Properties& summary)>;
    std::error_code commit(const char* operation, const Mutation& mutate, const CommitOptions& options,
                           CommitReport* report);
    std::error_code read_manifests(const Snapshot& snapshot, std::vector<ManifestFile>& out) const;

    Catalog& catalog_;
    TableIdentifier id_;
    TableMetadata metadata_;
    std::int64_t version_;
};

class Catalog {
public:
    Catalog(ObjectStore& store, std::string warehouse, CatalogOptions options = {});

    /// already_exists if the table exists. The schema's field ids are kept as given.
    std::error_code create_table(const TableIdentifier& id, const IcebergSchema& schema, const Properties& properties,
                                 std::unique_ptr<Table>& out);
    /// not_found if the table does not exist.
    std::error_code load_table(const TableIdentifier& id, std::unique_ptr<Table>& out);
    std::error_code list_tables(const std::string& ns, std::vector<std::string>& out);
    [[nodiscard]] std::string table_location(const TableIdentifier& id) const;

    [[nodiscard]] ObjectStore& store() noexcept { return store_; }

private:
    friend class Table;
    std::error_code load_latest(const std::string& location, TableMetadata& out, std::int64_t& version);
    [[nodiscard]] std::int64_t now_ms();
    [[nodiscard]] std::int64_t random_id();
    [[nodiscard]] std::string random_uuid();

    ObjectStore& store_;
    std::string warehouse_;
    CatalogOptions options_;
    std::mutex random_mutex_;
    std::uint64_t random_state_;
};

/// The Iceberg schema matching a Parquet schema whose columns all carry field ids
/// (INT32 → int, INT64 → long, BYTE_ARRAY → string or binary). invalid_argument otherwise.
std::error_code schema_from_parquet(const parquet::Schema& parquet, IcebergSchema& out);

/// Describes a Parquet file for a manifest: record count, size, and per-column value counts,
/// null counts and lower/upper bounds from its row-group statistics, keyed by the Iceberg
/// field id (matched by Parquet field id, else by name). schema_mismatch if a column's type
/// does not match the table schema.
std::error_code data_file_from_parquet(const IcebergSchema& schema, std::string path,
                                       std::span<const std::byte> parquet_file, DataFile& out);

}  // namespace blackbox::storage::iceberg
