#include "blackbox/storage/cdc.hpp"
#include "blackbox/storage/iceberg/catalog.hpp"
#include "blackbox/storage/iceberg/cdc_iceberg.hpp"
#include "blackbox/storage/iceberg/manifest.hpp"
#include "blackbox/storage/iceberg/object_store.hpp"
#include "blackbox/storage/iceberg/table_metadata.hpp"
#include "blackbox/storage/parquet/cdc_parquet.hpp"
#include "blackbox/storage/parquet/parquet_reader.hpp"

// Internal codecs, tested directly.
#include "iceberg/avro.hpp"
#include "iceberg/json.hpp"

#include "wal_test_support.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iterator>
#include <map>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace blackbox::storage::iceberg {
namespace {

using detail::Json;

std::span<const std::byte> bytes_of(std::string_view text) { return std::as_bytes(std::span(text.data(), text.size())); }

IcebergSchema simple_schema() {
    IcebergSchema schema;
    schema.fields = {{1, "id", true, IcebergType::int64}, {2, "name", false, IcebergType::string}};
    return schema;
}

DataFile file_named(const std::string& path, std::int64_t rows = 10) {
    DataFile file;
    file.path = path;
    file.record_count = rows;
    file.file_size_in_bytes = rows * 100;
    file.value_counts[1] = rows;
    file.null_value_counts[2] = 1;
    file.lower_bounds[1] = bound_of(std::int64_t{0});
    file.upper_bounds[1] = bound_of(rows - 1);
    return file;
}

std::set<std::string> live_paths(const Table& table, const ScanOptions& options = {}) {
    ScanPlan plan;
    EXPECT_FALSE(table.plan_files(options, plan));
    std::set<std::string> out;
    for (const ScanTask& task : plan.tasks) {
        out.insert(task.file.path);
    }
    return out;
}

// ----------------------------------------------------------------------------------------------
// JSON, Avro
// ----------------------------------------------------------------------------------------------

TEST(IcebergJson, RoundTripsAndIsStrict) {
    Json doc = Json::object()
                   .set("big", std::int64_t{9'007'199'254'740'993})  // beyond double precision
                   .set("neg", -1)
                   .set("pi", 3.25)
                   .set("text", "q\"\\\n\x01\xC3\xA9")
                   .set("list", Json::array().push(true).push(nullptr).push(Json::object()))
                   .set("empty", Json::array());
    for (const bool pretty : {true, false}) {
        Json back;
        std::string error;
        ASSERT_TRUE(detail::parse_json(doc.dump(pretty), back, error)) << error;
        EXPECT_EQ(back, doc);
    }
    Json out;
    std::string error;
    EXPECT_TRUE(detail::parse_json(R"("\ud83d\ude00")", out, error));
    EXPECT_EQ(out.as_string(), "\xF0\x9F\x98\x80");
    for (const char* bad : {"", "{", "[1,]", "{\"a\":1,}", "{\"a\":1,\"a\":2}", "01", "1.", "\"\\ud800\"",
                            "\"\\udc00\"", "\"a\nb\"", "tru", "[1] 2", "// x\n1", "{a:1}"}) {
        EXPECT_FALSE(detail::parse_json(bad, out, error)) << bad;
    }
    std::string deep(200, '[');
    deep += std::string(200, ']');
    EXPECT_FALSE(detail::parse_json(deep, out, error));
}

TEST(IcebergAvro, LongsRoundTripAndContainersRejectDamage) {
    std::vector<std::byte> data;
    detail::AvroEncoder enc(data);
    const std::vector<std::int64_t> values = {0, -1, 1, 63, -64, 64, INT64_MAX, INT64_MIN, 1'234'567'890'123};
    for (const auto v : values) {
        enc.write_long(v);
    }
    detail::AvroDecoder dec(data);
    for (const auto v : values) {
        EXPECT_EQ(dec.read_long(), v);
    }
    EXPECT_TRUE(dec.ok() && dec.at_end());

    std::vector<std::byte> file;
    detail::write_avro_file(R"("long")", {{"k", "v"}}, data, static_cast<std::int64_t>(values.size()), file);
    detail::AvroFile parsed;
    ASSERT_TRUE(detail::read_avro_file(file, parsed));
    EXPECT_EQ(parsed.schema, R"("long")");
    EXPECT_EQ(parsed.count, static_cast<std::int64_t>(values.size()));
    EXPECT_EQ(parsed.data, data);
    ASSERT_NE(parsed.value("k"), nullptr);
    for (std::size_t len = 0; len < file.size(); ++len) {
        if (len == file.size() - data.size() - 16 - 2) {
            continue;  // exactly the header: a valid file with no blocks
        }
        detail::AvroFile cut;
        EXPECT_FALSE(detail::read_avro_file(std::span(file).first(len), cut)) << len;
    }
    auto bad_sync = file;
    bad_sync.back() ^= std::byte{1};
    EXPECT_FALSE(detail::read_avro_file(bad_sync, parsed));
}

// ----------------------------------------------------------------------------------------------
// Metadata and manifests
// ----------------------------------------------------------------------------------------------

TableMetadata sample_metadata() {
    TableMetadata m;
    m.table_uuid = "0f6b2a53-1c3e-4f00-9a1b-2c3d4e5f6a7b";
    m.location = "s3://bucket/db/t";
    m.last_sequence_number = 2;
    m.last_updated_ms = 2000;
    m.last_column_id = 2;
    m.schemas = {simple_schema()};
    m.properties = {{"owner", "me"}};
    m.snapshots = {Snapshot{11, std::nullopt, 1, 1000, "s3://bucket/db/t/metadata/snap-11.avro",
                            {{"operation", "append"}, {"added-records", "5"}}, 0},
                   Snapshot{22, 11, 2, 2000, "s3://bucket/db/t/metadata/snap-22.avro", {{"operation", "delete"}}, 0}};
    m.current_snapshot_id = 22;
    m.snapshot_log = {{1000, 11}, {2000, 22}};
    m.metadata_log = {{500, "s3://bucket/db/t/metadata/v1.metadata.json"}};
    return m;
}

TEST(IcebergMetadata, JsonRoundTripsAndFollowsTheSpec) {
    const TableMetadata m = sample_metadata();
    const std::string json = table_metadata_to_json(m);
    TableMetadata back;
    ASSERT_FALSE(parse_table_metadata(json, back));
    EXPECT_EQ(back, m);
    Json doc;
    std::string error;
    ASSERT_TRUE(detail::parse_json(json, doc, error));
    for (const char* key : {"format-version", "table-uuid", "location", "last-sequence-number", "last-updated-ms",
                            "last-column-id", "schemas", "current-schema-id", "partition-specs", "default-spec-id",
                            "last-partition-id", "sort-orders", "default-sort-order-id", "current-snapshot-id",
                            "refs", "snapshots", "snapshot-log", "metadata-log"}) {
        EXPECT_NE(doc.find(key), nullptr) << key;
    }
    EXPECT_EQ(doc.find("refs")->find("main")->find("snapshot-id")->as_int(), 22);
    EXPECT_EQ(back.snapshot_as_of(1500)->snapshot_id, 11);
    EXPECT_EQ(back.snapshot_as_of(2000)->snapshot_id, 22);
    EXPECT_EQ(back.snapshot_as_of(999), nullptr);
}

TEST(IcebergMetadata, RejectsBrokenOrUnsupportedMetadata) {
    const std::string good = table_metadata_to_json(sample_metadata());
    const auto with = [&](const std::string& from, const std::string& to) {
        std::string json = good;
        const std::size_t at = json.find(from);
        EXPECT_NE(at, std::string::npos) << from;
        json.replace(at, from.size(), to);
        TableMetadata out;
        return parse_table_metadata(json, out);
    };
    EXPECT_EQ(with("\"format-version\": 2", "\"format-version\": 1"), StorageErrc::unsupported_format);
    EXPECT_EQ(with("\"current-snapshot-id\": 22", "\"current-snapshot-id\": 23"), StorageErrc::iceberg_corrupt);
    EXPECT_EQ(with("\"type\": \"long\"", "\"type\": {\"type\": \"list\"}"), StorageErrc::unsupported_format);
    EXPECT_EQ(with("\"type\": \"long\"", "\"type\": \"decimal(9,2)\""), StorageErrc::unsupported_format);
    EXPECT_EQ(with("\"spec-id\": 0,\n      \"fields\": []",
                   "\"spec-id\": 0, \"fields\": [{\"name\":\"d\",\"transform\":\"day\",\"source-id\":1,\"field-id\":1000}]"),
              StorageErrc::unsupported_format);
    EXPECT_EQ(with("\"last-sequence-number\": 2", "\"last-sequence-number\": 1"), StorageErrc::iceberg_corrupt);
    TableMetadata out;
    EXPECT_EQ(parse_table_metadata("{", out), StorageErrc::iceberg_corrupt);
}

TEST(IcebergManifest, RoundTripsWithSequenceNumberInheritance) {
    std::vector<ManifestEntry> entries;
    entries.push_back(ManifestEntry{EntryStatus::added, std::nullopt, std::nullopt, std::nullopt, file_named("a")});
    entries.push_back(ManifestEntry{EntryStatus::existing, 7, 3, 3, file_named("b", 5)});
    entries.push_back(ManifestEntry{EntryStatus::deleted, 9, 2, 2, file_named("c", 1)});
    std::vector<std::byte> manifest;
    encode_manifest(simple_schema(), entries, manifest);

    std::vector<ManifestEntry> raw;
    ASSERT_FALSE(decode_manifest(manifest, raw));
    EXPECT_EQ(raw, entries);
    ManifestFile owner;
    owner.path = "m.avro";
    owner.sequence_number = 4;
    owner.added_snapshot_id = 99;
    std::vector<ManifestEntry> inherited;
    ASSERT_FALSE(decode_manifest(manifest, inherited, &owner));
    EXPECT_EQ(inherited[0].snapshot_id, 99);
    EXPECT_EQ(inherited[0].sequence_number, 4);
    EXPECT_EQ(inherited[0].file_sequence_number, 4);
    EXPECT_EQ(inherited[1].sequence_number, 3) << "explicit values are never overridden";

    std::vector<ManifestFile> list = {owner, owner};
    list[1].path = "n.avro";
    list[1].min_sequence_number = 1;
    list[1].existing_files_count = 3;
    std::vector<std::byte> encoded;
    encode_manifest_list(99, 98, 4, list, encoded);
    std::vector<ManifestFile> back;
    ASSERT_FALSE(decode_manifest_list(encoded, back));
    EXPECT_EQ(back, list);
    std::vector<ManifestEntry> wrong;
    EXPECT_EQ(decode_manifest(encoded, wrong), StorageErrc::unsupported_format) << "a list is not a manifest";
}

// ----------------------------------------------------------------------------------------------
// Catalog and tables
// ----------------------------------------------------------------------------------------------

struct Clock {
    std::atomic<std::int64_t> now{1'000};
    CatalogOptions options() {
        CatalogOptions o;
        o.clock = [this] { return now.load(); };
        o.seed = 42;
        return o;
    }
};

TEST(IcebergCatalog, CreatesLoadsAndListsTables) {
    MemoryObjectStore store;
    Catalog catalog(store, "mem://lake");
    std::unique_ptr<Table> table;
    ASSERT_FALSE(catalog.create_table({"db", "a"}, simple_schema(), {{"k", "v"}}, table));
    EXPECT_EQ(table->version(), 1);
    EXPECT_EQ(table->metadata_location(), "mem://lake/db/a/metadata/v1.metadata.json");
    EXPECT_EQ(catalog.create_table({"db", "a"}, simple_schema(), {}, table), StorageErrc::already_exists);
    ASSERT_FALSE(catalog.create_table({"db", "b"}, simple_schema(), {}, table));
    std::vector<std::string> names;
    ASSERT_FALSE(catalog.list_tables("db", names));
    EXPECT_EQ(names, (std::vector<std::string>{"a", "b"}));

    std::unique_ptr<Table> loaded;
    ASSERT_FALSE(catalog.load_table({"db", "a"}, loaded));
    EXPECT_EQ(loaded->metadata().properties, (Properties{{"k", "v"}}));
    EXPECT_EQ(*loaded->metadata().current_schema(), simple_schema());
    EXPECT_FALSE(loaded->metadata().current_snapshot_id);
    ScanPlan plan;
    EXPECT_FALSE(loaded->plan_files({}, plan));
    EXPECT_TRUE(plan.tasks.empty());
    EXPECT_EQ(catalog.load_table({"db", "zzz"}, loaded), StorageErrc::not_found);
    EXPECT_EQ(catalog.load_table({"..", "a"}, loaded), StorageErrc::invalid_argument);
    EXPECT_EQ(catalog.create_table({"db", "x/y"}, simple_schema(), {}, table), StorageErrc::invalid_argument);
}

TEST(IcebergCatalog, AppendsDeletesAndTimeTravels) {
    MemoryObjectStore store;
    Clock clock;
    Catalog catalog(store, "mem://lake", clock.options());
    std::unique_ptr<Table> table;
    ASSERT_FALSE(catalog.create_table({"db", "t"}, simple_schema(), {}, table));

    std::vector<std::int64_t> snapshots;
    for (int i = 0; i < 3; ++i) {
        clock.now += 1000;
        const std::vector<DataFile> files = {file_named("f" + std::to_string(i) + "a"),
                                             file_named("f" + std::to_string(i) + "b")};
        CommitReport report;
        ASSERT_FALSE(table->append(files, {}, &report));
        EXPECT_EQ(report.sequence_number, i + 1);
        EXPECT_EQ(report.metadata_version, i + 2);
        EXPECT_EQ(report.attempts, 1);
        snapshots.push_back(report.snapshot_id);
    }
    clock.now += 1000;
    const std::vector<std::string> doomed = {"f0b", "f2a"};
    CommitReport report;
    ASSERT_FALSE(table->delete_files(doomed, {}, &report));
    EXPECT_EQ(table->metadata().current_snapshot()->summary_value("operation"), "delete");
    EXPECT_EQ(table->metadata().current_snapshot()->summary_value("total-data-files"), "4");
    EXPECT_EQ(table->metadata().current_snapshot()->summary_value("total-records"), "40");

    EXPECT_EQ(live_paths(*table), (std::set<std::string>{"f0a", "f1a", "f1b", "f2b"}));
    EXPECT_EQ(live_paths(*table, {snapshots[0], std::nullopt}), (std::set<std::string>{"f0a", "f0b"}));
    EXPECT_EQ(live_paths(*table, {snapshots[2], std::nullopt}).size(), 6u);
    EXPECT_EQ(live_paths(*table, {std::nullopt, 2'500}), (std::set<std::string>{"f0a", "f0b"}));
    EXPECT_EQ(live_paths(*table, {std::nullopt, 3'000}).size(), 4u);
    ScanPlan plan;
    EXPECT_EQ(table->plan_files({std::nullopt, 10}, plan), StorageErrc::not_found) << "before the first snapshot";
    EXPECT_EQ(table->plan_files({12345, std::nullopt}, plan), StorageErrc::not_found);

    // Data sequence numbers survive manifest rewrites.
    ASSERT_FALSE(table->plan_files({}, plan));
    for (const ScanTask& task : plan.tasks) {
        EXPECT_EQ(task.data_sequence_number, task.file.path[1] - '0' + 1) << task.file.path;
    }
    // Deleting a file that is not live fails, and changes nothing.
    const std::vector<std::string> gone = {"f0b"};
    EXPECT_EQ(table->delete_files(gone, {}, &report), StorageErrc::not_found);
    EXPECT_EQ(table->version(), 5);
    // A fresh handle loads the same latest state.
    std::unique_ptr<Table> fresh;
    ASSERT_FALSE(catalog.load_table({"db", "t"}, fresh));
    EXPECT_EQ(fresh->metadata(), table->metadata());
}

TEST(IcebergCatalog, HandlesArePointInTimeAndCommitsRebaseOnConflict) {
    MemoryObjectStore store;
    Catalog catalog(store, "mem://lake");
    std::unique_ptr<Table> a;
    ASSERT_FALSE(catalog.create_table({"db", "t"}, simple_schema(), {}, a));
    const std::vector<DataFile> first = {file_named("first")};
    ASSERT_FALSE(a->append(first));
    std::unique_ptr<Table> b;
    ASSERT_FALSE(catalog.load_table({"db", "t"}, b));

    const std::vector<DataFile> second = {file_named("second")};
    ASSERT_FALSE(b->append(second));
    EXPECT_EQ(live_paths(*a), (std::set<std::string>{"first"})) << "a reads its own version until refresh";

    const std::vector<DataFile> third = {file_named("third")};
    CommitReport report;
    ASSERT_FALSE(a->append(third, {}, &report));
    EXPECT_EQ(report.attempts, 2) << "v3 was taken; the commit rebased onto it";
    EXPECT_EQ(report.sequence_number, 3);
    EXPECT_EQ(live_paths(*a), (std::set<std::string>{"first", "second", "third"}));

    // A delete that conflicts with a concurrent delete of the same file fails cleanly.
    ASSERT_FALSE(b->refresh());
    const std::vector<std::string> victim = {"second"};
    ASSERT_FALSE(a->delete_files(victim));
    EXPECT_EQ(b->delete_files(victim), StorageErrc::not_found);
    // With no retries allowed, losing the race surfaces as commit_conflict.
    CommitOptions once;
    once.max_attempts = 1;
    std::unique_ptr<Table> stale;
    ASSERT_FALSE(catalog.load_table({"db", "t"}, stale));
    ASSERT_FALSE(b->refresh());
    ASSERT_FALSE(b->append(std::vector<DataFile>{file_named("x")}));
    EXPECT_EQ(stale->append(std::vector<DataFile>{file_named("y")}, once), StorageErrc::commit_conflict);
    EXPECT_FALSE(live_paths(*a).contains("y"));
}

TEST(IcebergCatalog, ConcurrentWritersAllCommitAndReadersSeeConsistentSnapshots) {
    MemoryObjectStore store;
    Catalog catalog(store, "mem://lake");
    std::unique_ptr<Table> created;
    ASSERT_FALSE(catalog.create_table({"db", "t"}, simple_schema(), {}, created));
    constexpr int kWriters = 6;
    constexpr int kAppends = 15;
    std::atomic<int> failures{0};
    std::atomic<int> retries{0};
    std::atomic<bool> done{false};
    std::vector<std::thread> threads;
    for (int w = 0; w < kWriters; ++w) {
        threads.emplace_back([&, w] {
            std::unique_ptr<Table> table;
            if (catalog.load_table({"db", "t"}, table)) {
                ++failures;
                return;
            }
            CommitOptions options;
            options.max_attempts = 1000;
            for (int i = 0; i < kAppends; ++i) {
                const std::vector<DataFile> files = {file_named("w" + std::to_string(w) + "-" + std::to_string(i))};
                CommitReport report;
                if (table->append(files, options, &report)) {
                    ++failures;
                    return;
                }
                retries += report.attempts - 1;
            }
        });
    }
    // Readers: every snapshot of an append-only table holds exactly `sequence number` files.
    std::thread reader([&] {
        while (!done) {
            std::unique_ptr<Table> table;
            if (catalog.load_table({"db", "t"}, table)) {
                ++failures;
                return;
            }
            for (const Snapshot& s : table->metadata().snapshots) {
                ScanPlan plan;
                if (table->plan_files({s.snapshot_id, std::nullopt}, plan) ||
                    static_cast<std::int64_t>(plan.tasks.size()) != s.sequence_number) {
                    ++failures;
                }
            }
        }
    });
    for (auto& t : threads) {
        t.join();
    }
    done = true;
    reader.join();
    ASSERT_EQ(failures.load(), 0);
    std::unique_ptr<Table> table;
    ASSERT_FALSE(catalog.load_table({"db", "t"}, table));
    EXPECT_EQ(live_paths(*table).size(), static_cast<std::size_t>(kWriters * kAppends));
    EXPECT_EQ(table->version(), 1 + kWriters * kAppends);
    EXPECT_EQ(table->metadata().last_sequence_number, kWriters * kAppends);
    EXPECT_GT(retries.load(), 0) << "the writers really raced";
}

TEST(IcebergCatalog, LoadSurvivesStaleOrMissingVersionHints) {
    MemoryObjectStore store;
    Catalog catalog(store, "mem://lake");
    std::unique_ptr<Table> table;
    ASSERT_FALSE(catalog.create_table({"db", "t"}, simple_schema(), {}, table));
    for (int i = 0; i < 3; ++i) {
        ASSERT_FALSE(table->append(std::vector<DataFile>{file_named("f" + std::to_string(i))}));
    }
    const std::string hint = "mem://lake/db/t/metadata/version-hint.text";
    for (const char* stale : {"2", "garbage", "99"}) {
        ASSERT_FALSE(store.write(hint, bytes_of(stale)));
        std::unique_ptr<Table> loaded;
        ASSERT_FALSE(catalog.load_table({"db", "t"}, loaded)) << stale;
        EXPECT_EQ(loaded->version(), 4) << stale;
    }
    ASSERT_FALSE(store.remove(hint));
    std::unique_ptr<Table> loaded;
    ASSERT_FALSE(catalog.load_table({"db", "t"}, loaded));
    EXPECT_EQ(loaded->version(), 4);
}

TEST(IcebergCatalog, ACrashAtAnyWriteLeavesTheTableAtomic) {
    int completed = 0;
    for (std::int64_t budget = 0; budget < 8; ++budget) {
        MemoryObjectStore store;
        Catalog catalog(store, "mem://lake");
        std::unique_ptr<Table> table;
        ASSERT_FALSE(catalog.create_table({"db", "t"}, simple_schema(), {}, table));
        ASSERT_FALSE(table->append(std::vector<DataFile>{file_named("base")}));
        store.set_write_budget(budget);
        const std::error_code ec = table->append(std::vector<DataFile>{file_named("new")});
        store.set_write_budget(-1);

        std::unique_ptr<Table> after;  // "restart"
        ASSERT_FALSE(catalog.load_table({"db", "t"}, after)) << budget;
        const auto paths = live_paths(*after);
        if (!ec) {
            ++completed;
            EXPECT_EQ(paths, (std::set<std::string>{"base", "new"})) << budget;
        } else {
            EXPECT_EQ(ec, StorageErrc::simulated_crash);
            const std::set<std::string> before = {"base"};
            const std::set<std::string> after_commit = {"base", "new"};
            EXPECT_TRUE(paths == before || paths == after_commit)
                << budget;
        }
        // The table is always usable afterwards.
        ASSERT_FALSE(after->append(std::vector<DataFile>{file_named("later")}));
        EXPECT_TRUE(live_paths(*after).contains("later"));
    }
    EXPECT_GT(completed, 0);
}

TEST(IcebergCatalog, DataFilesFromParquetCarryCountsAndBounds) {
    parquet::Schema ps{{{"id", parquet::PhysicalType::int64, parquet::Repetition::required, false, 1},
                        {"name", parquet::PhysicalType::byte_array, parquet::Repetition::optional, true, 2}}};
    IcebergSchema schema;
    ASSERT_FALSE(schema_from_parquet(ps, schema));
    EXPECT_EQ(schema, simple_schema());
    parquet::MemoryByteSink sink;
    std::error_code ec;
    parquet::WriterOptions options;
    options.row_group_rows = 4;
    auto writer = parquet::ParquetWriter::open(sink, ps, options, ec);
    ASSERT_FALSE(ec);
    for (std::int64_t i = 0; i < 10; ++i) {
        const std::string name = "n" + std::to_string(9 - i);
        const std::vector<parquet::Value> row = {i * 3 - 5, i == 4 ? parquet::Value{} : parquet::text_value(name)};
        ASSERT_FALSE(writer->append_row(row));
    }
    ASSERT_FALSE(writer->close());
    DataFile file;
    ASSERT_FALSE(data_file_from_parquet(schema, "p", sink.bytes(), file));
    EXPECT_EQ(file.record_count, 10);
    EXPECT_EQ(file.file_size_in_bytes, static_cast<std::int64_t>(sink.bytes().size()));
    EXPECT_EQ(file.value_counts.at(1), 10);
    EXPECT_EQ(file.null_value_counts.at(1), 0);
    EXPECT_EQ(file.null_value_counts.at(2), 1);
    EXPECT_EQ(file.lower_bounds.at(1), bound_of(std::int64_t{-5}));
    EXPECT_EQ(file.upper_bounds.at(1), bound_of(std::int64_t{22}));
    EXPECT_EQ(file.lower_bounds.at(2), std::vector<std::byte>(bytes_of("n0").begin(), bytes_of("n0").end()));
    EXPECT_EQ(file.upper_bounds.at(2), std::vector<std::byte>(bytes_of("n9").begin(), bytes_of("n9").end()));

    IcebergSchema wrong = schema;
    wrong.fields[0].type = IcebergType::int32;
    EXPECT_EQ(data_file_from_parquet(wrong, "p", sink.bytes(), file), StorageErrc::schema_mismatch);
    parquet::Schema no_ids{{{"id", parquet::PhysicalType::int64, parquet::Repetition::required, false, std::nullopt}}};
    EXPECT_EQ(schema_from_parquet(no_ids, schema), StorageErrc::invalid_argument);
}

// ----------------------------------------------------------------------------------------------
// CDC → Iceberg
// ----------------------------------------------------------------------------------------------

using storage::testing::WalDb;

void workload(WalDb& db, int transactions) {
    std::mt19937_64 rng(5);
    std::vector<PageId> pages = {db.create_page(), db.create_page()};
    std::map<PageId, std::vector<SlotId>> live;
    for (int t = 0; t < transactions; ++t) {
        const PageId page = pages[rng() % 2];
        auto staged = live[page];
        const TxnId txn = db.begin();
        for (int op = 0; op < static_cast<int>(rng() % 4); ++op) {
            const std::string text = "t" + std::to_string(t) + "." + std::to_string(op);
            if (staged.size() < 4 || (staged.size() < 20 && rng() % 2 == 0)) {
                staged.push_back(db.insert(txn, page, text));
            } else if (rng() % 2 == 0) {
                ASSERT_FALSE(db.txns->update(txn, page, staged[rng() % staged.size()], storage::testing::bytes_of(text)));
            } else {
                const std::size_t at = rng() % staged.size();
                ASSERT_FALSE(db.txns->erase(txn, page, staged[at]));
                staged.erase(staged.begin() + static_cast<std::ptrdiff_t>(at));
            }
        }
        if (rng() % 5 == 0) {
            ASSERT_FALSE(db.txns->abort(txn));
        } else {
            ASSERT_FALSE(db.txns->commit(txn));
            live[page] = std::move(staged);
        }
    }
    ASSERT_FALSE(db.log->flush_all());
}

std::vector<CommittedTransaction> read_stream(LogManager& log, Lsn start) {
    CdcReaderOptions options;
    options.start_lsn = start;
    std::error_code ec;
    auto reader = CdcReader::open(log, options, ec);
    EXPECT_FALSE(ec);
    std::vector<CommittedTransaction> out;
    EXPECT_FALSE(reader->poll(out));
    return out;
}

/// Every CDC transaction in the table's current snapshot, in commit order.
std::vector<CommittedTransaction> table_contents(ObjectStore& store, Table& table) {
    ScanPlan plan;
    EXPECT_FALSE(table.plan_files({}, plan));
    std::vector<CommittedTransaction> out;
    for (const ScanTask& task : plan.tasks) {
        std::vector<std::byte> bytes;
        EXPECT_FALSE(store.read(task.file.path, bytes));
        EXPECT_FALSE(parquet::decode_cdc_parquet(bytes, out));
    }
    std::sort(out.begin(), out.end(),
              [](const CommittedTransaction& a, const CommittedTransaction& b) { return a.commit_lsn < b.commit_lsn; });
    return out;
}

std::vector<CommittedTransaction> non_empty(std::vector<CommittedTransaction> all) {
    std::erase_if(all, [](const CommittedTransaction& t) { return t.changes.empty(); });
    return all;
}

TEST(CdcIceberg, EngineLandsTheStreamAsAtomicSnapshots) {
    WalDb db;
    ASSERT_FALSE(db.start());
    MemoryObjectStore store;
    Catalog catalog(store, "mem://lake");
    CdcIcebergOptions options;
    options.parquet.max_file_rows = 60;
    std::unique_ptr<CdcIcebergWriter> writer;
    ASSERT_FALSE(CdcIcebergWriter::open(catalog, {"cdc", "changes"}, options, writer));
    EXPECT_EQ(writer->resume_position(), kInvalidLsn);

    std::error_code ec;
    auto engine = CdcEngine::start(*db.log, writer->sink(), {}, ec);
    ASSERT_FALSE(ec);
    workload(db, 250);
    ASSERT_FALSE(::testing::Test::HasFatalFailure());
    ASSERT_TRUE(engine->wait_for_position(db.log->durable_end(), std::chrono::seconds(30)));
    engine->stop();
    ASSERT_FALSE(engine->error());
    ASSERT_FALSE(writer->flush());

    const auto expected = non_empty(read_stream(*db.log, kInvalidLsn));
    EXPECT_EQ(table_contents(store, writer->table()), expected);
    EXPECT_GT(writer->stats().files_committed, 3u);
    EXPECT_EQ(writer->resume_position(), expected.back().end_lsn);

    // Every snapshot is a consistent prefix of the stream, ending at its recorded position.
    const TableMetadata& meta = writer->table().metadata();
    for (const Snapshot& s : meta.snapshots) {
        ScanPlan plan;
        ASSERT_FALSE(writer->table().plan_files({s.snapshot_id, std::nullopt}, plan));
        std::vector<CommittedTransaction> seen;
        for (const ScanTask& task : plan.tasks) {
            std::vector<std::byte> bytes;
            ASSERT_FALSE(store.read(task.file.path, bytes));
            ASSERT_FALSE(parquet::decode_cdc_parquet(bytes, seen));
        }
        const Lsn end = std::stoull(*s.summary_value(CdcIcebergWriter::kPositionKey));
        std::vector<CommittedTransaction> prefix;
        std::copy_if(expected.begin(), expected.end(), std::back_inserter(prefix),
                     [&](const CommittedTransaction& t) { return t.end_lsn <= end; });
        std::sort(seen.begin(), seen.end(), [](const auto& x, const auto& y) { return x.commit_lsn < y.commit_lsn; });
        EXPECT_EQ(seen, prefix) << "snapshot " << s.snapshot_id;
    }
}

TEST(CdcIceberg, CrashAnywhereThenResumeIsExactlyOnce) {
    WalDb db;
    ASSERT_FALSE(db.start());
    workload(db, 150);
    ASSERT_FALSE(::testing::Test::HasFatalFailure());
    const auto stream = read_stream(*db.log, kInvalidLsn);
    const auto expected = non_empty(stream);

    int crashed = 0;
    int mid_stream = 0;
    for (std::int64_t budget = 1; budget < 40; budget += 3) {
        MemoryObjectStore store;
        CdcIcebergOptions options;
        options.parquet.max_file_rows = 40;
        {
            Catalog catalog(store, "mem://lake");
            std::unique_ptr<CdcIcebergWriter> writer;
            store.set_write_budget(budget);
            if (!CdcIcebergWriter::open(catalog, {"cdc", "t"}, options, writer)) {
                for (const auto& txn : stream) {
                    if (writer->consume(txn)) {
                        break;
                    }
                }
                static_cast<void>(writer->flush());
                if (writer->error()) {
                    ++crashed;
                }
            } else {
                ++crashed;
            }
        }
        store.set_write_budget(-1);
        // Restart: a new process opens the table and resumes where the table says.
        Catalog catalog(store, "mem://lake");
        std::unique_ptr<CdcIcebergWriter> writer;
        ASSERT_FALSE(CdcIcebergWriter::open(catalog, {"cdc", "t"}, options, writer)) << budget;
        const Lsn resume = writer->resume_position();
        if (resume != kInvalidLsn && resume < expected.back().end_lsn) {
            ++mid_stream;  // crashed after some snapshots committed: the interesting case
        }
        for (const auto& txn : read_stream(*db.log, resume)) {
            ASSERT_FALSE(writer->consume(txn));
        }
        ASSERT_FALSE(writer->flush());
        EXPECT_EQ(table_contents(store, writer->table()), expected) << "budget " << budget;
    }
    EXPECT_GE(crashed, 5);
    EXPECT_GE(mid_stream, 3);
}

#if defined(_WIN32)
TEST(IcebergDirectoryStore, PublishesAtomicallyAndStaysInsideItsRoot) {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("bb-iceberg-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    struct Cleanup {
        std::filesystem::path path;
        ~Cleanup() {
            std::error_code ignored;
            std::filesystem::remove_all(path, ignored);
        }
    } cleanup{dir};
    DirectoryObjectStore store("lake://root", dir);
    ASSERT_FALSE(store.put_if_absent("lake://root/a/b/v1.json", bytes_of("one")));
    EXPECT_EQ(store.put_if_absent("lake://root/a/b/v1.json", bytes_of("two")), StorageErrc::already_exists);
    std::vector<std::byte> read;
    ASSERT_FALSE(store.read("lake://root/a/b/v1.json", read));
    EXPECT_EQ(read, std::vector<std::byte>(bytes_of("one").begin(), bytes_of("one").end()));
    ASSERT_FALSE(store.write("lake://root/a/b/v1.json", bytes_of("three")));
    ASSERT_FALSE(store.write("lake://root/a/c.txt", bytes_of("x")));
    std::vector<std::string> names;
    ASSERT_FALSE(store.list("lake://root/a/", names));
    EXPECT_EQ(names, (std::vector<std::string>{"lake://root/a/b/v1.json", "lake://root/a/c.txt"}));
    EXPECT_EQ(store.read("lake://root/missing", read), StorageErrc::not_found);
    EXPECT_EQ(store.write("lake://root/../escape", bytes_of("x")), StorageErrc::invalid_argument);
    EXPECT_EQ(store.write("other://root/x", bytes_of("x")), StorageErrc::invalid_argument);

    // Many threads race for the same version: exactly one wins.
    std::atomic<int> wins{0};
    std::vector<std::thread> racers;
    for (int i = 0; i < 8; ++i) {
        racers.emplace_back([&, i] {
            if (!store.put_if_absent("lake://root/race/v2.json", bytes_of(std::to_string(i)))) {
                ++wins;
            }
        });
    }
    for (auto& t : racers) {
        t.join();
    }
    EXPECT_EQ(wins.load(), 1);
}

TEST(IcebergDirectoryStore, CdcTableOnDisk) {
    // BLACKBOX_ICEBERG_DUMP_DIR=<dir> keeps the warehouse there for external readers.
    const char* dump = std::getenv("BLACKBOX_ICEBERG_DUMP_DIR");
    const auto dir = dump != nullptr ? std::filesystem::path(dump)
                                     : std::filesystem::temp_directory_path() /
                                           ("bb-iceberg-cdc-" +
                                            std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    struct Cleanup {
        std::filesystem::path path;
        bool keep;
        ~Cleanup() {
            std::error_code ignored;
            if (!keep) {
                std::filesystem::remove_all(path, ignored);
            }
        }
    } cleanup{dir, dump != nullptr};
    const std::u8string root8 = dir.generic_u8string();
    const std::string root(root8.begin(), root8.end());
    DirectoryObjectStore store(root, dir);
    Catalog catalog(store, root);

    WalDb db;
    ASSERT_FALSE(db.start());
    workload(db, 120);
    ASSERT_FALSE(::testing::Test::HasFatalFailure());
    CdcIcebergOptions options;
    options.parquet.max_file_rows = 50;
    std::unique_ptr<CdcIcebergWriter> writer;
    ASSERT_FALSE(CdcIcebergWriter::open(catalog, {"cdc", "changes"}, options, writer));
    for (const auto& txn : read_stream(*db.log, writer->resume_position())) {
        ASSERT_FALSE(writer->consume(txn));
    }
    ASSERT_FALSE(writer->flush());
    std::unique_ptr<Table> table;
    ASSERT_FALSE(catalog.load_table({"cdc", "changes"}, table));
    EXPECT_EQ(table_contents(store, *table), non_empty(read_stream(*db.log, kInvalidLsn)));
    EXPECT_GT(table->version(), 3);
}
#endif

}  // namespace
}  // namespace blackbox::storage::iceberg
