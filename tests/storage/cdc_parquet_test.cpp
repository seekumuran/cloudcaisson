#include "blackbox/storage/cdc.hpp"
#include "blackbox/storage/parquet/cdc_parquet.hpp"
#include "blackbox/storage/parquet/parquet_reader.hpp"

#include "wal_test_support.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

namespace blackbox::storage::parquet {
namespace {

using storage::testing::bytes_of;
using storage::testing::WalDb;
using namespace std::chrono_literals;

/// Committed transactions with at least one change, as a cold CDC scan sees them.
std::vector<CommittedTransaction> reference(LogManager& log, Lsn start = kInvalidLsn) {
    CdcReaderOptions options;
    options.start_lsn = start;
    std::error_code ec;
    auto reader = CdcReader::open(log, options, ec);
    EXPECT_FALSE(ec);
    std::vector<CommittedTransaction> all;
    EXPECT_FALSE(reader->poll(all));
    std::vector<CommittedTransaction> out;
    for (auto& txn : all) {
        if (!txn.changes.empty()) {
            out.push_back(std::move(txn));
        }
    }
    return out;
}

/// Single-threaded workload: inserts, updates, deletes, aborts and empty commits on a few pages.
void workload(WalDb& db, int transactions, std::uint64_t seed) {
    std::mt19937_64 rng(seed);
    std::vector<PageId> pages;
    for (int i = 0; i < 3; ++i) {
        pages.push_back(db.create_page());
    }
    std::map<PageId, std::vector<SlotId>> live;
    for (int t = 0; t < transactions; ++t) {
        const PageId page = pages[rng() % pages.size()];
        auto& slots = live[page];
        const TxnId txn = db.begin();
        auto staged = slots;
        const int ops = static_cast<int>(rng() % 5);  // 0 = an empty transaction
        for (int op = 0; op < ops; ++op) {
            const std::string text = "v" + std::to_string(t) + "." + std::to_string(op) + std::string(rng() % 30, 'x');
            if (staged.size() < 3 || (staged.size() < 20 && rng() % 2 == 0)) {
                staged.push_back(db.insert(txn, page, text));
            } else if (rng() % 2 == 0) {
                ASSERT_FALSE(db.txns->update(txn, page, staged[rng() % staged.size()], bytes_of(text)));
            } else {
                const std::size_t at = rng() % staged.size();
                ASSERT_FALSE(db.txns->erase(txn, page, staged[at]));
                staged.erase(staged.begin() + static_cast<std::ptrdiff_t>(at));
            }
        }
        if (rng() % 6 == 0) {
            ASSERT_FALSE(db.txns->abort(txn));
        } else {
            ASSERT_FALSE(db.txns->commit(txn));
            slots = std::move(staged);
        }
    }
    ASSERT_FALSE(db.log->flush_all());
}

/// In-memory "directory" of files keyed by name; sinks can be made to fail (a crash).
struct MemoryFiles {
    std::mutex mutex;
    std::map<std::string, std::vector<std::byte>> files;
    std::atomic<bool> crashed{false};

    class Sink final : public ByteSink {
    public:
        Sink(MemoryFiles& owner, std::string name) : owner_(owner), name_(std::move(name)) {}
        std::error_code append(std::span<const std::byte> data) override {
            if (owner_.crashed) {
                return StorageErrc::simulated_crash;
            }
            const std::lock_guard lock(owner_.mutex);
            auto& file = owner_.files[name_];
            file.insert(file.end(), data.begin(), data.end());
            return {};
        }
        std::error_code sync() override {
            return owner_.crashed ? make_error_code(StorageErrc::simulated_crash) : std::error_code{};
        }

    private:
        MemoryFiles& owner_;
        std::string name_;
    };

    CdcFileFactory factory() {
        return [this](const CdcParquetFile& file, std::error_code& ec) -> std::unique_ptr<ByteSink> {
            if (crashed) {
                ec = StorageErrc::simulated_crash;
                return nullptr;
            }
            const std::string name = cdc_parquet_file_name(file.first_commit_lsn);
            const std::lock_guard lock(mutex);
            files[name].clear();  // like the directory factory: a resumed file replaces a torn one
            return std::make_unique<Sink>(*this, name);
        };
    }

    /// Decodes every file with a valid footer, in name (= LSN) order.
    std::vector<CommittedTransaction> decode(std::size_t* valid = nullptr, std::size_t* torn = nullptr) {
        std::vector<CommittedTransaction> out;
        std::size_t ok = 0;
        std::size_t bad = 0;
        const std::lock_guard lock(mutex);
        for (const auto& [name, bytes] : files) {
            std::error_code ec = decode_cdc_parquet(bytes, out);
            ec ? ++bad : ++ok;
        }
        if (valid != nullptr) {
            *valid = ok;
        }
        if (torn != nullptr) {
            *torn = bad;
        }
        return out;
    }
};

TEST(CdcParquet, ExportsTheStreamLosslesslyAcrossFiles) {
    WalDb db;
    ASSERT_FALSE(db.start());
    workload(db, 400, 1);
    ASSERT_FALSE(::testing::Test::HasFatalFailure());
    const auto expected = reference(*db.log);
    ASSERT_GT(expected.size(), 200u);

    MemoryFiles files;
    std::vector<CdcParquetFile> closed;
    CdcParquetOptions options;
    options.max_file_rows = 150;
    options.writer.row_group_rows = 64;
    CdcParquetExporter exporter(files.factory(), options, [&](const CdcParquetFile& f) { closed.push_back(f); });

    std::error_code ec;
    auto reader = CdcReader::open(*db.log, {}, ec);
    std::vector<CommittedTransaction> all;
    ASSERT_FALSE(reader->poll(all));
    for (const auto& txn : all) {
        ASSERT_FALSE(exporter.consume(txn));
    }
    ASSERT_FALSE(exporter.roll());
    EXPECT_EQ(exporter.durable_position(), all.back().end_lsn);

    std::size_t valid = 0;
    EXPECT_EQ(files.decode(&valid), expected);
    EXPECT_EQ(valid, closed.size());
    EXPECT_GT(closed.size(), 3u);
    EXPECT_EQ(exporter.stats().files_closed, closed.size());
    EXPECT_EQ(exporter.stats().transactions, all.size());

    // Files tile the stream: each starts where the previous ended, and LSN statistics bound it.
    for (std::size_t i = 0; i < closed.size(); ++i) {
        const CdcParquetFile& f = closed[i];
        EXPECT_EQ(f.index, i);
        if (i > 0) {
            EXPECT_GT(f.first_commit_lsn, closed[i - 1].end_lsn - 1);
        }
        const auto& bytes = files.files.at(cdc_parquet_file_name(f.first_commit_lsn));
        EXPECT_EQ(bytes.size(), f.bytes);
        auto parquet = ParquetReader::open(bytes, ec);
        ASSERT_FALSE(ec);
        const auto& groups = parquet->metadata().row_groups;
        EXPECT_EQ(std::get<std::int64_t>(*groups.front().columns[0].statistics.min),
                  static_cast<std::int64_t>(f.first_commit_lsn));
        EXPECT_LT(std::get<std::int64_t>(*groups.back().columns[0].statistics.max),
                  static_cast<std::int64_t>(f.end_lsn));
        EXPECT_EQ(parquet->metadata().value("blackbox.cdc.end_lsn"), std::to_string(f.end_lsn));
        // The op column is dictionary-encoded: three values.
        EXPECT_LE(groups.front().columns[5].statistics.distinct_count.value_or(99), 3);
        CdcParquetFile footer;
        std::vector<CommittedTransaction> one;
        ASSERT_FALSE(decode_cdc_parquet(bytes, one, &footer));
        EXPECT_EQ(footer.first_commit_lsn, f.first_commit_lsn);
        EXPECT_EQ(footer.end_lsn, f.end_lsn);
        EXPECT_EQ(footer.transactions, f.transactions);
        EXPECT_EQ(footer.rows, f.rows);
    }

    // Optional external validation: BLACKBOX_PARQUET_DUMP_DIR=<dir> writes the files plus the
    // expected rows for an independent reader to compare against.
    if (const char* dir = std::getenv("BLACKBOX_PARQUET_DUMP_DIR")) {
        for (const auto& [name, bytes] : files.files) {
            std::ofstream(std::filesystem::path(dir) / name, std::ios::binary)
                .write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        }
        std::ofstream rows(std::filesystem::path(dir) / "expected.tsv");
        const auto hex = [](const std::vector<std::byte>& b) {
            std::string s;
            for (const std::byte x : b) {
                char buf[3];
                std::snprintf(buf, sizeof buf, "%02x", static_cast<unsigned>(x));
                s += buf;
            }
            return s;
        };
        for (const auto& txn : expected) {
            for (std::size_t i = 0; i < txn.changes.size(); ++i) {
                const RowChange& c = txn.changes[i];
                rows << txn.commit_lsn << '\t' << txn.end_lsn << '\t' << txn.txn << '\t' << i << '\t' << c.lsn << '\t'
                     << to_string(c.kind) << '\t' << c.page << '\t' << c.slot << '\t'
                     << (c.kind == RowChangeKind::insert ? "-" : hex(c.before)) << '\t'
                     << (c.kind == RowChangeKind::erase ? "-" : hex(c.after)) << '\n';
            }
        }
    }
}

TEST(CdcParquet, LiveEngineFeedsTheExporter) {
    WalDb db;
    db.frames = 32;
    ASSERT_FALSE(db.start());
    MemoryFiles files;
    CdcParquetOptions options;
    options.max_file_rows = 200;
    CdcParquetExporter exporter(files.factory(), options);
    std::error_code ec;
    auto engine = CdcEngine::start(*db.log, exporter.sink(), {}, ec);
    ASSERT_FALSE(ec);

    std::vector<PageId> pages;
    for (int t = 0; t < 3; ++t) {
        pages.push_back(db.create_page());
    }
    std::vector<std::thread> writers;
    for (int t = 0; t < 3; ++t) {
        writers.emplace_back([&db, t, page = pages[static_cast<std::size_t>(t)]] {
            for (int i = 0; i < 120; ++i) {
                const TxnId txn = db.begin();
                const SlotId slot = db.insert(txn, page, "w" + std::to_string(t) + "-" + std::to_string(i));
                EXPECT_FALSE(db.txns->update(txn, page, slot, bytes_of("u" + std::to_string(i))));
                if (i % 2 == 0) {
                    EXPECT_FALSE(db.txns->erase(txn, page, slot));
                }
                EXPECT_FALSE(i % 7 == 0 ? db.txns->abort(txn) : db.txns->commit(txn));
            }
        });
    }
    for (auto& writer : writers) {
        writer.join();
    }
    ASSERT_FALSE(db.log->flush_all());
    ASSERT_TRUE(engine->wait_for_position(db.log->durable_end(), 30s));
    engine->stop();
    ASSERT_FALSE(engine->error());
    ASSERT_FALSE(exporter.roll());
    EXPECT_EQ(files.decode(), reference(*db.log));
}

TEST(CdcParquet, CrashMidFileResumesExactlyOnce) {
    WalDb db;
    ASSERT_FALSE(db.start());
    workload(db, 300, 2);
    ASSERT_FALSE(::testing::Test::HasFatalFailure());
    const auto expected = reference(*db.log);

    MemoryFiles files;
    CdcParquetOptions options;
    options.max_file_rows = 120;
    std::error_code ec;
    Lsn durable = kInvalidLsn;
    {
        CdcParquetExporter exporter(files.factory(), options);
        auto reader = CdcReader::open(*db.log, {}, ec);
        std::vector<CommittedTransaction> all;
        ASSERT_FALSE(reader->poll(all));
        std::size_t consumed = 0;
        for (const auto& txn : all) {
            if (exporter.stats().files_closed == 2 && exporter.stats().rows > 290) {
                files.crashed = true;  // the process dies with file 3 half written
            }
            if (exporter.consume(txn)) {
                break;
            }
            ++consumed;
        }
        ASSERT_TRUE(files.crashed.load());
        EXPECT_EQ(exporter.error(), StorageErrc::simulated_crash);
        durable = exporter.durable_position();
        EXPECT_GT(durable, kFirstLsn);
        EXPECT_LT(consumed, all.size());
    }  // the destructor cannot finish the failed file
    std::size_t valid = 0;
    std::size_t torn = 0;
    files.decode(&valid, &torn);
    EXPECT_EQ(valid, 2u);
    EXPECT_EQ(torn, 1u) << "the file being written at the crash has no footer";

    // Restart: resume the CDC stream at the durable position.
    files.crashed = false;
    options.resume_lsn = durable;
    {
        CdcParquetExporter exporter(files.factory(), options);
        CdcReaderOptions reader_options;
        reader_options.start_lsn = durable;
        auto reader = CdcReader::open(*db.log, reader_options, ec);
        ASSERT_FALSE(ec);
        std::vector<CommittedTransaction> rest;
        ASSERT_FALSE(reader->poll(rest));
        for (const auto& txn : rest) {
            ASSERT_FALSE(exporter.consume(txn));
        }
        ASSERT_FALSE(exporter.roll());
    }
    EXPECT_EQ(files.decode(&valid, &torn), expected) << "every transaction exactly once";
    EXPECT_EQ(torn, 0u) << "the torn file was rewritten under the same name";
}

TEST(CdcParquet, RedeliveredTransactionsAreSkipped) {
    WalDb db;
    ASSERT_FALSE(db.start());
    workload(db, 40, 3);
    ASSERT_FALSE(::testing::Test::HasFatalFailure());
    MemoryFiles files;
    CdcParquetExporter exporter(files.factory(), {});
    std::error_code ec;
    auto reader = CdcReader::open(*db.log, {}, ec);
    std::vector<CommittedTransaction> all;
    ASSERT_FALSE(reader->poll(all));
    for (const auto& txn : all) {
        ASSERT_FALSE(exporter.consume(txn));
    }
    ASSERT_FALSE(exporter.roll());
    for (const auto& txn : all) {
        ASSERT_FALSE(exporter.consume(txn));  // e.g. an engine restarted from an older position
    }
    ASSERT_FALSE(exporter.roll());
    EXPECT_EQ(files.decode(), reference(*db.log));
}

TEST(CdcParquet, DecodeRejectsForeignFiles) {
    MemoryByteSink sink;
    std::error_code ec;
    auto writer = ParquetWriter::open(sink, Schema{{Column{"x", PhysicalType::int64, Repetition::required, false, std::nullopt}}}, {}, ec);
    ASSERT_FALSE(ec);
    ASSERT_FALSE(writer->close());
    std::vector<CommittedTransaction> out;
    EXPECT_EQ(decode_cdc_parquet(sink.bytes(), out), StorageErrc::schema_mismatch);
    EXPECT_EQ(cdc_parquet_file_name(1234), "cdc-00000000000000001234.parquet");
}

#if defined(_WIN32)
TEST(CdcParquet, DirectoryFilesRecoverTheResumePosition) {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("bb-cdc-parquet-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(dir);
    struct Cleanup {
        std::filesystem::path path;
        ~Cleanup() {
            std::error_code ignored;
            std::filesystem::remove_all(path, ignored);
        }
    } cleanup{dir};

    WalDb db;
    ASSERT_FALSE(db.start());
    workload(db, 120, 4);
    ASSERT_FALSE(::testing::Test::HasFatalFailure());
    Lsn durable = kInvalidLsn;
    {
        CdcParquetOptions options;
        options.max_file_rows = 60;
        CdcParquetExporter exporter(directory_file_factory(dir), options);
        std::error_code ec;
        auto reader = CdcReader::open(*db.log, {}, ec);
        std::vector<CommittedTransaction> all;
        ASSERT_FALSE(reader->poll(all));
        for (const auto& txn : all) {
            ASSERT_FALSE(exporter.consume(txn));
        }
        ASSERT_FALSE(exporter.roll());
        durable = exporter.durable_position();
    }
    // A torn file (no footer) and an unrelated file must not confuse recovery.
    std::ofstream(dir / cdc_parquet_file_name(durable + 1000), std::ios::binary) << "PAR1 torn";
    std::ofstream(dir / "notes.txt") << "hello";

    Lsn recovered = kInvalidLsn;
    ASSERT_FALSE(latest_cdc_parquet_position(dir, recovered));
    EXPECT_EQ(recovered, durable);

    std::vector<CommittedTransaction> decoded;
    std::size_t files = 0;
    for (const auto& entry : std::filesystem::directory_iterator(dir)) {
        std::ifstream in(entry.path(), std::ios::binary);
        const std::vector<char> raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        std::vector<CommittedTransaction> one;
        if (!decode_cdc_parquet(std::as_bytes(std::span(raw.data(), raw.size())), one)) {
            ++files;
            decoded.insert(decoded.end(), one.begin(), one.end());
        }
    }
    std::sort(decoded.begin(), decoded.end(),
              [](const CommittedTransaction& a, const CommittedTransaction& b) { return a.commit_lsn < b.commit_lsn; });
    EXPECT_GE(files, 2u);
    EXPECT_EQ(decoded, reference(*db.log));
}
#endif

}  // namespace
}  // namespace blackbox::storage::parquet
