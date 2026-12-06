#include "blackbox/storage/iceberg/catalog.hpp"

#include "blackbox/storage/parquet/parquet_reader.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <random>
#include <set>
#include <string_view>

namespace blackbox::storage::iceberg {

namespace {

std::span<const std::byte> bytes_of(std::string_view text) noexcept {
    return std::as_bytes(std::span(text.data(), text.size()));
}

std::string text_of(const std::vector<std::byte>& bytes) {
    std::string out(bytes.size(), '\0');
    std::transform(bytes.begin(), bytes.end(), out.begin(), [](std::byte b) { return static_cast<char>(b); });
    return out;
}

bool parse_i64(std::string_view text, std::int64_t& out) {
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == ' ')) {
        text.remove_suffix(1);
    }
    const auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), out);
    return !text.empty() && ec == std::errc{} && ptr == text.data() + text.size();
}

bool valid_name(std::string_view name) {
    return !name.empty() && name != "." && name != ".." && name.find('/') == std::string_view::npos &&
           name.find('\\') == std::string_view::npos;
}

std::string metadata_file(const std::string& location, std::int64_t version) {
    return location + "/metadata/v" + std::to_string(version) + ".metadata.json";
}

std::string hint_file(const std::string& location) { return location + "/metadata/version-hint.text"; }

std::int64_t summary_number(const Snapshot* snapshot, std::string_view key) {
    std::int64_t value = 0;
    if (snapshot != nullptr) {
        if (const auto text = snapshot->summary_value(key)) {
            if (parse_i64(*text, value)) {
                return value;
            }
        }
    }
    return 0;
}

std::int64_t summary_number(const Properties& summary, std::string_view key) {
    for (const auto& [k, v] : summary) {
        std::int64_t value = 0;
        if (k == key && parse_i64(v, value)) {
            return value;
        }
    }
    return 0;
}

bool bytes_less(const std::vector<std::byte>& a, const std::vector<std::byte>& b) {
    return std::lexicographical_compare(a.begin(), a.end(), b.begin(), b.end(), [](std::byte x, std::byte y) {
        return static_cast<std::uint8_t>(x) < static_cast<std::uint8_t>(y);
    });
}

}  // namespace

// ----------------------------------------------------------------------------------------------
// Catalog
// ----------------------------------------------------------------------------------------------

Catalog::Catalog(ObjectStore& store, std::string warehouse, CatalogOptions options)
    : store_(store), warehouse_(std::move(warehouse)), options_(std::move(options)), random_state_(options_.seed) {
    while (!warehouse_.empty() && warehouse_.back() == '/') {
        warehouse_.pop_back();
    }
    if (random_state_ == 0) {
        std::random_device device;
        random_state_ = (static_cast<std::uint64_t>(device()) << 32) ^ device();
    }
}

std::int64_t Catalog::now_ms() {
    if (options_.clock) {
        return options_.clock();
    }
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::int64_t Catalog::random_id() {
    const std::lock_guard lock(random_mutex_);
    // splitmix64
    std::uint64_t z = (random_state_ += 0x9E37'79B9'7F4A'7C15u);
    z = (z ^ (z >> 30)) * 0xBF58'476D'1CE4'E5B9u;
    z = (z ^ (z >> 27)) * 0x94D0'49BB'1331'11EBu;
    z ^= z >> 31;
    const auto id = static_cast<std::int64_t>(z & 0x7FFF'FFFF'FFFF'FFFFu);
    return id == 0 ? 1 : id;
}

std::string Catalog::random_uuid() {
    std::array<std::uint8_t, 16> b{};
    for (std::size_t i = 0; i < 16; i += 8) {
        const auto r = static_cast<std::uint64_t>(random_id());
        for (std::size_t k = 0; k < 8; ++k) {
            b[i + k] = static_cast<std::uint8_t>(r >> (8 * k));
        }
    }
    b[6] = static_cast<std::uint8_t>((b[6] & 0x0Fu) | 0x40u);  // version 4
    b[8] = static_cast<std::uint8_t>((b[8] & 0x3Fu) | 0x80u);  // RFC 4122 variant
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    for (std::size_t i = 0; i < 16; ++i) {
        if (i == 4 || i == 6 || i == 8 || i == 10) {
            out.push_back('-');
        }
        out.push_back(kHex[b[i] >> 4]);
        out.push_back(kHex[b[i] & 0xF]);
    }
    return out;
}

std::string Catalog::table_location(const TableIdentifier& id) const { return warehouse_ + "/" + id.ns + "/" + id.name; }

std::error_code Catalog::create_table(const TableIdentifier& id, const IcebergSchema& schema,
                                      const Properties& properties, std::unique_ptr<Table>& out) {
    if (!valid_name(id.ns) || !valid_name(id.name)) {
        return StorageErrc::invalid_argument;
    }
    if (std::error_code ec = validate_schema(schema)) {
        return ec;
    }
    TableMetadata m;
    m.table_uuid = random_uuid();
    m.location = table_location(id);
    m.last_updated_ms = now_ms();
    for (const SchemaField& field : schema.fields) {
        m.last_column_id = std::max(m.last_column_id, field.id);
    }
    IcebergSchema first = schema;
    first.schema_id = 0;
    m.schemas.push_back(std::move(first));
    m.properties = properties;
    const std::string json = table_metadata_to_json(m);
    if (std::error_code ec = store_.put_if_absent(metadata_file(m.location, 1), bytes_of(json))) {
        return ec;
    }
    static_cast<void>(store_.write(hint_file(m.location), bytes_of("1")));
    out.reset(new Table(*this, id, std::move(m), 1));
    return {};
}

std::error_code Catalog::load_latest(const std::string& location, TableMetadata& out, std::int64_t& version) {
    std::int64_t n = 0;
    std::vector<std::byte> bytes;
    if (!store_.read(hint_file(location), bytes)) {
        if (!parse_i64(text_of(bytes), n) || n < 1 || !store_.exists(metadata_file(location, n))) {
            n = 0;
        }
    }
    if (n == 0) {  // no usable hint: find the newest version by listing
        std::vector<std::string> names;
        if (std::error_code ec = store_.list(location + "/metadata/v", names)) {
            return ec;
        }
        const std::string prefix = location + "/metadata/v";
        for (const std::string& name : names) {
            const std::string_view rest = std::string_view(name).substr(prefix.size());
            const std::size_t dot = rest.find(".metadata.json");
            std::int64_t candidate = 0;
            if (dot != std::string_view::npos && dot + 14 == rest.size() && parse_i64(rest.substr(0, dot), candidate)) {
                n = std::max(n, candidate);
            }
        }
        if (n == 0) {
            return StorageErrc::not_found;
        }
    }
    while (store_.exists(metadata_file(location, n + 1))) {
        ++n;  // the hint is only advisory
    }
    if (std::error_code ec = store_.read(metadata_file(location, n), bytes)) {
        return ec;
    }
    if (std::error_code ec = parse_table_metadata(text_of(bytes), out)) {
        return ec;
    }
    version = n;
    return {};
}

std::error_code Catalog::load_table(const TableIdentifier& id, std::unique_ptr<Table>& out) {
    if (!valid_name(id.ns) || !valid_name(id.name)) {
        return StorageErrc::invalid_argument;
    }
    TableMetadata m;
    std::int64_t version = 0;
    if (std::error_code ec = load_latest(table_location(id), m, version)) {
        return ec;
    }
    out.reset(new Table(*this, id, std::move(m), version));
    return {};
}

std::error_code Catalog::list_tables(const std::string& ns, std::vector<std::string>& out) {
    out.clear();
    if (!valid_name(ns)) {
        return StorageErrc::invalid_argument;
    }
    const std::string prefix = warehouse_ + "/" + ns + "/";
    std::vector<std::string> names;
    if (std::error_code ec = store_.list(prefix, names)) {
        return ec;
    }
    std::set<std::string> tables;
    for (const std::string& name : names) {
        const std::string_view rest = std::string_view(name).substr(prefix.size());
        const std::size_t slash = rest.find('/');
        if (slash != std::string_view::npos && rest.substr(slash) == "/metadata/v1.metadata.json") {
            tables.emplace(rest.substr(0, slash));
        }
    }
    out.assign(tables.begin(), tables.end());
    return {};
}

// ----------------------------------------------------------------------------------------------
// Table
// ----------------------------------------------------------------------------------------------

Table::Table(Catalog& catalog, TableIdentifier id, TableMetadata metadata, std::int64_t version)
    : catalog_(catalog), id_(std::move(id)), metadata_(std::move(metadata)), version_(version) {}

std::string Table::metadata_location() const { return metadata_file(metadata_.location, version_); }

std::string Table::data_location(const std::string& name) const { return metadata_.location + "/data/" + name; }

std::error_code Table::refresh() {
    TableMetadata m;
    std::int64_t version = 0;
    if (std::error_code ec = catalog_.load_latest(metadata_.location, m, version)) {
        return ec;
    }
    if (m.table_uuid != metadata_.table_uuid) {
        return StorageErrc::iceberg_corrupt;  // the table was replaced under us
    }
    metadata_ = std::move(m);
    version_ = version;
    return {};
}

std::error_code Table::read_manifests(const Snapshot& snapshot, std::vector<ManifestFile>& out) const {
    std::vector<std::byte> bytes;
    if (std::error_code ec = catalog_.store_.read(snapshot.manifest_list, bytes)) {
        return ec;
    }
    return decode_manifest_list(bytes, out);
}

std::error_code Table::commit(const char* operation, const Mutation& mutate, const CommitOptions& options,
                              CommitReport* report) {
    std::int64_t snapshot_id = catalog_.random_id();
    for (int attempt = 1; attempt <= options.max_attempts; ++attempt) {
        while (metadata_.snapshot(snapshot_id) != nullptr) {
            snapshot_id = catalog_.random_id();
        }
        const TableMetadata& base = metadata_;
        const std::int64_t sequence_number = base.last_sequence_number + 1;
        std::vector<ManifestFile> manifests;
        Properties changes;
        if (std::error_code ec = mutate(base, snapshot_id, sequence_number, manifests, changes)) {
            return ec;
        }

        const std::string list_location = base.location + "/metadata/snap-" + std::to_string(snapshot_id) + "-" +
                                          std::to_string(attempt) + "-" + catalog_.random_uuid() + ".avro";
        std::vector<ManifestFile> list_entries = manifests;
        std::vector<std::byte> list;
        encode_manifest_list(snapshot_id, base.current_snapshot_id, sequence_number, list_entries, list);
        if (std::error_code ec = catalog_.store_.write(list_location, list)) {
            return ec;
        }

        // The summary: operation, this commit's counters, running totals, then user entries.
        const Snapshot* parent = base.current_snapshot();
        Snapshot snapshot;
        snapshot.snapshot_id = snapshot_id;
        snapshot.parent_snapshot_id = base.current_snapshot_id;
        snapshot.sequence_number = sequence_number;
        snapshot.timestamp_ms = std::max(catalog_.now_ms(), base.last_updated_ms);
        snapshot.manifest_list = list_location;
        snapshot.schema_id = base.current_schema_id;
        snapshot.summary.emplace_back("operation", operation);
        for (const auto& entry : changes) {
            snapshot.summary.push_back(entry);
        }
        const auto total = [&](const char* key, const char* added, const char* removed) {
            const std::int64_t value =
                summary_number(parent, key) + summary_number(changes, added) - summary_number(changes, removed);
            snapshot.summary.emplace_back(key, std::to_string(value));
        };
        total("total-records", "added-records", "deleted-records");
        total("total-files-size", "added-files-size", "removed-files-size");
        total("total-data-files", "added-data-files", "deleted-data-files");
        snapshot.summary.emplace_back("total-delete-files", "0");
        snapshot.summary.emplace_back("total-position-deletes", "0");
        snapshot.summary.emplace_back("total-equality-deletes", "0");
        for (const auto& entry : options.summary) {
            snapshot.summary.push_back(entry);
        }

        TableMetadata next = base;
        next.snapshots.push_back(snapshot);
        next.snapshot_log.push_back({snapshot.timestamp_ms, snapshot_id});
        next.metadata_log.push_back({base.last_updated_ms, metadata_location()});
        next.current_snapshot_id = snapshot_id;
        next.last_sequence_number = sequence_number;
        next.last_updated_ms = snapshot.timestamp_ms;
        const std::string json = table_metadata_to_json(next);

        const std::error_code ec = catalog_.store_.put_if_absent(metadata_file(base.location, version_ + 1), bytes_of(json));
        if (!ec) {
            metadata_ = std::move(next);
            ++version_;
            static_cast<void>(catalog_.store_.write(hint_file(metadata_.location), bytes_of(std::to_string(version_))));
            if (report != nullptr) {
                *report = CommitReport{snapshot_id, sequence_number, version_, attempt};
            }
            return {};
        }
        if (ec != StorageErrc::already_exists) {
            return ec;
        }
        if (std::error_code refreshed = refresh()) {  // lost the race: rebase on the winner
            return refreshed;
        }
    }
    return StorageErrc::commit_conflict;
}

std::error_code Table::append(std::span<const DataFile> files, const CommitOptions& options, CommitReport* report) {
    if (files.empty()) {
        return StorageErrc::invalid_argument;
    }
    std::set<std::string> paths;
    std::int64_t rows = 0;
    std::int64_t bytes = 0;
    for (const DataFile& file : files) {
        if (file.path.empty() || !paths.insert(file.path).second || file.record_count < 0 ||
            file.file_size_in_bytes < 0) {
            return StorageErrc::invalid_argument;
        }
        rows += file.record_count;
        bytes += file.file_size_in_bytes;
    }
    // The manifest of added files is written once and reused by every attempt: its entries
    // inherit the snapshot id and sequence number from the manifest-list entry.
    std::optional<ManifestFile> added;
    const Mutation mutate = [&](const TableMetadata& base, std::int64_t snapshot_id, std::int64_t sequence_number,
                                std::vector<ManifestFile>& manifests, Properties& summary) -> std::error_code {
        if (!added || added->added_snapshot_id != snapshot_id) {
            std::vector<ManifestEntry> entries;
            for (const DataFile& file : files) {
                ManifestEntry entry;
                entry.status = EntryStatus::added;
                entry.file = file;
                entries.push_back(std::move(entry));
            }
            std::vector<std::byte> manifest;
            encode_manifest(*base.current_schema(), entries, manifest);
            ManifestFile m;
            m.path = base.location + "/metadata/" + catalog_.random_uuid() + "-m0.avro";
            m.length = static_cast<std::int64_t>(manifest.size());
            m.added_snapshot_id = snapshot_id;
            m.added_files_count = static_cast<std::int32_t>(files.size());
            m.added_rows_count = rows;
            if (std::error_code ec = catalog_.store_.write(m.path, manifest)) {
                return ec;
            }
            added = m;
        }
        ManifestFile current = *added;
        current.sequence_number = sequence_number;
        current.min_sequence_number = sequence_number;
        manifests.push_back(current);
        if (const Snapshot* parent = base.current_snapshot()) {
            std::vector<ManifestFile> carried;
            if (std::error_code ec = read_manifests(*parent, carried)) {
                return ec;
            }
            manifests.insert(manifests.end(), carried.begin(), carried.end());
        }
        summary.emplace_back("added-data-files", std::to_string(files.size()));
        summary.emplace_back("added-records", std::to_string(rows));
        summary.emplace_back("added-files-size", std::to_string(bytes));
        return {};
    };
    return commit("append", mutate, options, report);
}

std::error_code Table::delete_files(std::span<const std::string> paths, const CommitOptions& options,
                                    CommitReport* report) {
    const std::set<std::string> targets(paths.begin(), paths.end());
    if (targets.empty() || targets.size() != paths.size()) {
        return StorageErrc::invalid_argument;
    }
    const Mutation mutate = [&](const TableMetadata& base, std::int64_t snapshot_id, std::int64_t sequence_number,
                                std::vector<ManifestFile>& manifests, Properties& summary) -> std::error_code {
        const Snapshot* parent = base.current_snapshot();
        if (parent == nullptr) {
            return StorageErrc::not_found;
        }
        std::vector<ManifestFile> current;
        if (std::error_code ec = read_manifests(*parent, current)) {
            return ec;
        }
        std::set<std::string> found;
        std::int64_t deleted_rows = 0;
        std::int64_t deleted_bytes = 0;
        for (const ManifestFile& manifest : current) {
            std::vector<std::byte> bytes;
            std::vector<ManifestEntry> entries;
            if (std::error_code ec = catalog_.store_.read(manifest.path, bytes)) {
                return ec;
            }
            if (std::error_code ec = decode_manifest(bytes, entries, &manifest)) {
                return ec;
            }
            const bool touched = std::any_of(entries.begin(), entries.end(), [&](const ManifestEntry& e) {
                return e.status != EntryStatus::deleted && targets.contains(e.file.path);
            });
            if (!touched) {
                manifests.push_back(manifest);
                continue;
            }
            // Rewrite: targets become DELETED, other live entries EXISTING with explicit
            // (resolved) sequence numbers; previously deleted entries are dropped.
            std::vector<ManifestEntry> rewritten;
            ManifestFile m;
            m.path = base.location + "/metadata/" + catalog_.random_uuid() + "-m0.avro";
            m.sequence_number = sequence_number;
            m.min_sequence_number = sequence_number;
            m.added_snapshot_id = snapshot_id;
            for (ManifestEntry entry : entries) {
                if (entry.status == EntryStatus::deleted) {
                    continue;
                }
                if (targets.contains(entry.file.path)) {
                    if (!found.insert(entry.file.path).second) {
                        return StorageErrc::iceberg_corrupt;  // the same file live twice
                    }
                    entry.status = EntryStatus::deleted;
                    entry.snapshot_id = snapshot_id;
                    ++m.deleted_files_count;
                    m.deleted_rows_count += entry.file.record_count;
                    deleted_rows += entry.file.record_count;
                    deleted_bytes += entry.file.file_size_in_bytes;
                } else {
                    entry.status = EntryStatus::existing;
                    ++m.existing_files_count;
                    m.existing_rows_count += entry.file.record_count;
                    m.min_sequence_number = std::min(m.min_sequence_number, entry.sequence_number.value_or(0));
                }
                rewritten.push_back(std::move(entry));
            }
            std::vector<std::byte> encoded;
            encode_manifest(*base.current_schema(), rewritten, encoded);
            m.length = static_cast<std::int64_t>(encoded.size());
            if (std::error_code ec = catalog_.store_.write(m.path, encoded)) {
                return ec;
            }
            manifests.push_back(std::move(m));
        }
        if (found.size() != targets.size()) {
            return StorageErrc::not_found;  // some file is not live in the base snapshot
        }
        summary.emplace_back("deleted-data-files", std::to_string(found.size()));
        summary.emplace_back("deleted-records", std::to_string(deleted_rows));
        summary.emplace_back("removed-files-size", std::to_string(deleted_bytes));
        return {};
    };
    return commit("delete", mutate, options, report);
}

std::error_code Table::plan_files(const ScanOptions& options, ScanPlan& out) const {
    out = ScanPlan{};
    const Snapshot* snapshot = nullptr;
    if (options.snapshot_id) {
        snapshot = metadata_.snapshot(*options.snapshot_id);
    } else if (options.as_of_timestamp_ms) {
        snapshot = metadata_.snapshot_as_of(*options.as_of_timestamp_ms);
    } else {
        snapshot = metadata_.current_snapshot();
        if (snapshot == nullptr) {
            return {};  // empty table
        }
    }
    if (snapshot == nullptr) {
        return StorageErrc::not_found;
    }
    std::vector<ManifestFile> manifests;
    if (std::error_code ec = read_manifests(*snapshot, manifests)) {
        return ec;
    }
    ScanPlan plan;
    plan.snapshot = *snapshot;
    for (const ManifestFile& manifest : manifests) {
        std::vector<std::byte> bytes;
        std::vector<ManifestEntry> entries;
        if (std::error_code ec = catalog_.store_.read(manifest.path, bytes)) {
            return ec;
        }
        if (std::error_code ec = decode_manifest(bytes, entries, &manifest)) {
            return ec;
        }
        for (ManifestEntry& entry : entries) {
            if (entry.status == EntryStatus::deleted) {
                continue;
            }
            plan.tasks.push_back(ScanTask{std::move(entry.file), entry.sequence_number.value_or(0),
                                          entry.snapshot_id.value_or(0)});
        }
    }
    out = std::move(plan);
    return {};
}

// ----------------------------------------------------------------------------------------------
// Parquet bridging
// ----------------------------------------------------------------------------------------------

std::error_code schema_from_parquet(const parquet::Schema& parquet, IcebergSchema& out) {
    IcebergSchema schema;
    for (const parquet::Column& column : parquet.columns) {
        if (!column.field_id || *column.field_id <= 0) {
            return StorageErrc::invalid_argument;
        }
        SchemaField field;
        field.id = *column.field_id;
        field.name = column.name;
        field.required = column.repetition == parquet::Repetition::required;
        switch (column.type) {
            case parquet::PhysicalType::int32: field.type = IcebergType::int32; break;
            case parquet::PhysicalType::int64: field.type = IcebergType::int64; break;
            case parquet::PhysicalType::byte_array:
                field.type = column.utf8 ? IcebergType::string : IcebergType::binary;
                break;
        }
        schema.fields.push_back(std::move(field));
    }
    if (std::error_code ec = validate_schema(schema)) {
        return ec;
    }
    out = std::move(schema);
    return {};
}

std::error_code data_file_from_parquet(const IcebergSchema& schema, std::string path,
                                       std::span<const std::byte> parquet_file, DataFile& out) {
    std::error_code ec;
    auto reader = parquet::ParquetReader::open(parquet_file, ec);
    if (ec) {
        return ec;
    }
    const parquet::FileMetadata& meta = reader->metadata();
    DataFile file;
    file.path = std::move(path);
    file.record_count = meta.num_rows;
    file.file_size_in_bytes = static_cast<std::int64_t>(parquet_file.size());
    for (std::size_t c = 0; c < meta.schema.columns.size(); ++c) {
        const parquet::Column& column = meta.schema.columns[c];
        const SchemaField* field = column.field_id ? schema.field(*column.field_id) : schema.field(column.name);
        if (field == nullptr) {
            continue;  // a column the table does not know
        }
        const bool compatible =
            (column.type == parquet::PhysicalType::int32 && field->type == IcebergType::int32) ||
            (column.type == parquet::PhysicalType::int64 && field->type == IcebergType::int64) ||
            (column.type == parquet::PhysicalType::byte_array &&
             (field->type == IcebergType::string || field->type == IcebergType::binary));
        if (!compatible) {
            return StorageErrc::schema_mismatch;
        }
        file.value_counts[field->id] = meta.num_rows;
        std::int64_t nulls = 0;
        bool nulls_known = true;
        bool bounds_known = !meta.row_groups.empty();
        std::optional<parquet::OwnedValue> lower;
        std::optional<parquet::OwnedValue> upper;
        for (const parquet::RowGroupInfo& group : meta.row_groups) {
            const parquet::ColumnStatistics& stats = group.columns[c].statistics;
            if (stats.null_count) {
                nulls += *stats.null_count;
            } else {
                nulls_known = false;
            }
            const bool all_null = stats.null_count && *stats.null_count == group.num_rows;
            if (all_null) {
                continue;  // nothing to bound in this group
            }
            if (!stats.min || !stats.max) {
                bounds_known = false;
                continue;
            }
            const auto less = [](const parquet::OwnedValue& a, const parquet::OwnedValue& b) {
                if (const auto* x = std::get_if<std::vector<std::byte>>(&a)) {
                    return bytes_less(*x, std::get<std::vector<std::byte>>(b));
                }
                return a < b;
            };
            if (!lower || less(*stats.min, *lower)) {
                lower = *stats.min;
            }
            if (!upper || less(*upper, *stats.max)) {
                upper = *stats.max;
            }
        }
        if (nulls_known) {
            file.null_value_counts[field->id] = nulls;
        }
        if (bounds_known && lower && upper) {
            const auto encode = [](const parquet::OwnedValue& value) {
                if (const auto* i32 = std::get_if<std::int32_t>(&value)) {
                    return bound_of(*i32);
                }
                if (const auto* i64 = std::get_if<std::int64_t>(&value)) {
                    return bound_of(*i64);
                }
                return std::get<std::vector<std::byte>>(value);
            };
            file.lower_bounds[field->id] = encode(*lower);
            file.upper_bounds[field->id] = encode(*upper);
        }
    }
    out = std::move(file);
    return {};
}

}  // namespace blackbox::storage::iceberg
