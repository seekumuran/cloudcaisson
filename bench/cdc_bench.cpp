// Commit latency with and without a CDC engine tailing the log.
//
//   cdc:0  no tailer
//   cdc:1  engine with a sink that encodes every event (keeps up)
//   cdc:2  engine with a sink that sleeps 1 ms per transaction (falls behind)
//
// fsync:<us> models the storage's sync latency. Run from the `release` preset. The claim under
// test: commit latency is independent of whether, and how fast, a CDC consumer runs.

#include "blackbox/storage/buffer_pool.hpp"
#include "blackbox/storage/cdc.hpp"
#include "blackbox/storage/log_manager.hpp"
#include "blackbox/storage/log_storage.hpp"
#include "blackbox/storage/page_store.hpp"
#include "blackbox/storage/recovery.hpp"
#include "blackbox/storage/transaction_manager.hpp"

#include <benchmark/benchmark.h>

#include <array>
#include <chrono>
#include <cstddef>
#include <memory>
#include <thread>
#include <vector>

namespace {

using namespace blackbox::storage;

void BM_CommitLatency(benchmark::State& state) {
    const auto mode = state.range(0);
    MemoryPageStore store;
    MemoryLogStorage log_storage;
    log_storage.set_sync_delay(std::chrono::microseconds(state.range(1)));
    std::error_code ec;
    auto log = LogManager::open(log_storage, {}, ec);
    BufferPoolManager pool(store, 16);
    RecoveryReport report;
    if (ec || recover(*log, pool, report)) {
        state.SkipWithError("open failed");
        return;
    }
    TransactionManager txns(*log, pool, store, report.next_txn_id);
    PageId page = kInvalidPageId;
    if (txns.create_page(page)) {
        state.SkipWithError("create_page failed");
        return;
    }

    std::unique_ptr<CdcEngine> engine;
    std::vector<std::byte> encoded;
    if (mode == 1) {
        engine = CdcEngine::start(*log, [&encoded](const CommittedTransaction& txn) {
            encoded.clear();
            encode_cdc_event(txn, encoded);
            return std::error_code{};
        }, {}, ec);
    } else if (mode == 2) {
        engine = CdcEngine::start(*log, [](const CommittedTransaction&) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            return std::error_code{};
        }, {}, ec);
    }
    if (ec) {
        state.SkipWithError("CDC start failed");
        return;
    }

    std::array<std::byte, 64> row{};
    for (auto _ : state) {
        TxnId txn = 0;
        SlotId slot = 0;
        if (txns.begin(txn) || txns.insert(txn, page, row, slot) || txns.update(txn, page, slot, row) ||
            txns.erase(txn, page, slot) || txns.commit(txn)) {
            state.SkipWithError("transaction failed");
            break;
        }
    }
    state.SetItemsProcessed(state.iterations());
    if (engine) {
        state.counters["cdc_lag_bytes"] = static_cast<double>(engine->lag_bytes());
        state.counters["cdc_emitted"] = static_cast<double>(engine->stats().transactions_emitted);
        engine->stop();
    }
}

BENCHMARK(BM_CommitLatency)
    ->ArgNames({"cdc", "fsync"})
    ->ArgsProduct({{0, 1, 2}, {0, 200}})
    ->UseRealTime()
    ->Unit(benchmark::kMicrosecond);

}  // namespace
