// Parquet writer throughput on CDC-shaped rows (cdc_parquet.hpp schema), dictionary on/off.
// Run from the `release` preset.

#include "blackbox/storage/parquet/cdc_parquet.hpp"
#include "blackbox/storage/parquet/parquet_writer.hpp"

#include <benchmark/benchmark.h>

#include <random>
#include <vector>

namespace {

using namespace blackbox::storage;
using namespace blackbox::storage::parquet;

std::vector<CommittedTransaction> make_stream(std::size_t transactions) {
    std::mt19937_64 rng(7);
    std::vector<CommittedTransaction> out;
    Lsn lsn = kFirstLsn;
    for (std::size_t t = 0; t < transactions; ++t) {
        CommittedTransaction txn;
        txn.txn = t + 1;
        for (int c = 0; c < 4; ++c) {
            RowChange change;
            change.kind = static_cast<RowChangeKind>(1 + rng() % 3);
            change.lsn = lsn += 120;
            change.page = 2 + rng() % 64;
            change.slot = static_cast<SlotId>(rng() % 100);
            std::vector<std::byte> image(64);
            for (auto& b : image) {
                b = static_cast<std::byte>(rng() % 16);
            }
            if (change.kind != RowChangeKind::insert) {
                change.before = image;
            }
            if (change.kind != RowChangeKind::erase) {
                change.after = image;
            }
            txn.changes.push_back(std::move(change));
        }
        txn.commit_lsn = lsn += 56;
        txn.end_lsn = lsn + 56;
        out.push_back(std::move(txn));
    }
    return out;
}

void BM_CdcToParquet(benchmark::State& state) {
    const auto stream = make_stream(25'000);  // 100k rows
    std::uint64_t bytes = 0;
    for (auto _ : state) {
        std::vector<std::unique_ptr<MemoryByteSink>> sinks;
        CdcParquetOptions options;
        options.writer.dictionary = state.range(0) != 0;
        CdcParquetExporter exporter(
            [&](const CdcParquetFile&, std::error_code&) -> std::unique_ptr<ByteSink> {
                return std::make_unique<MemoryByteSink>();
            },
            options, [&](const CdcParquetFile& file) { bytes = file.bytes; });
        for (const auto& txn : stream) {
            if (exporter.consume(txn)) {
                state.SkipWithError("consume failed");
                return;
            }
        }
        if (exporter.roll()) {
            state.SkipWithError("roll failed");
            return;
        }
    }
    state.SetItemsProcessed(state.iterations() * 100'000);
    state.counters["file_bytes"] = static_cast<double>(bytes);
    state.counters["bytes_per_row"] = static_cast<double>(bytes) / 100'000.0;
}

BENCHMARK(BM_CdcToParquet)->ArgName("dictionary")->Arg(0)->Arg(1)->Unit(benchmark::kMillisecond);

}  // namespace
