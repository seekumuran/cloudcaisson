#pragma once

// An in-memory database (MemoryPageStore + MemoryLogStorage) that can be "killed" and
// restarted. crash() simulates the process dying: unflushed log records and every cached page
// are lost, while bytes already handed to the stores survive, as they would in the OS page
// cache after kill -9.

#include "blackbox/storage/buffer_pool.hpp"
#include "blackbox/storage/log_manager.hpp"
#include "blackbox/storage/log_storage.hpp"
#include "blackbox/storage/page_store.hpp"
#include "blackbox/storage/recovery.hpp"
#include "blackbox/storage/slotted_page.hpp"
#include "blackbox/storage/transaction_manager.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace blackbox::storage::testing {

using Tuples = std::map<SlotId, std::vector<std::byte>>;

inline std::vector<std::byte> bytes_of(std::string_view text) {
    std::vector<std::byte> out;
    for (const char c : text) {
        out.push_back(static_cast<std::byte>(c));
    }
    return out;
}

/// LogStorage wrapper whose writes start failing after a budget runs out: a crash at an exact
/// point in the log's write sequence.
class BudgetLogStorage final : public LogStorage {
public:
    explicit BudgetLogStorage(LogStorage& inner) : inner_(inner) {}

    /// Allow `writes` more writes (-1 = unlimited).
    void set_budget(std::int64_t writes) noexcept { budget_.store(writes); }

    std::error_code read_at(std::uint64_t offset, std::span<std::byte> out, std::size_t& read) override {
        return inner_.read_at(offset, out, read);
    }
    std::error_code write_at(std::uint64_t offset, std::span<const std::byte> data) override {
        std::int64_t budget = budget_.load();
        while (budget >= 0) {
            if (budget == 0) {
                return StorageErrc::injected_io_error;
            }
            if (budget_.compare_exchange_weak(budget, budget - 1)) {
                break;
            }
        }
        return inner_.write_at(offset, data);
    }
    std::error_code size(std::uint64_t& out) override { return inner_.size(out); }
    std::error_code truncate(std::uint64_t size) override { return inner_.truncate(size); }
    std::error_code sync() override { return inner_.sync(); }

private:
    LogStorage& inner_;
    std::atomic<std::int64_t> budget_{-1};
};

class WalDb {
public:
    MemoryPageStore store;
    MemoryLogStorage log_storage;
    BudgetLogStorage log_device{log_storage};
    LogManagerOptions log_options;
    std::size_t frames{16};

    std::unique_ptr<LogManager> log;
    std::unique_ptr<BufferPoolManager> pool;
    std::unique_ptr<TransactionManager> txns;
    RecoveryReport report;

    ~WalDb() { crash(); }

    /// Opens the log and pool and runs recovery. Returns recovery's error (and leaves the
    /// database "running" but without a TransactionManager) if it fails.
    std::error_code start() {
        std::error_code ec;
        log = LogManager::open(log_device, log_options, ec);
        if (ec) {
            return ec;
        }
        pool = std::make_unique<BufferPoolManager>(store, frames);
        if ((ec = recover(*log, *pool, report))) {
            return ec;
        }
        txns = std::make_unique<TransactionManager>(*log, *pool, store, report.next_txn_id);
        return {};
    }

    /// Simulated kill -9.
    void crash() {
        txns.reset();
        if (pool) {
            EXPECT_FALSE(pool->simulate_crash());
        }
        if (log) {
            log->simulate_crash();
        }
        pool.reset();
        log.reset();
    }

    PageId create_page() {
        PageId id = kInvalidPageId;
        EXPECT_FALSE(txns->create_page(id));
        return id;
    }

    TxnId begin() {
        TxnId txn = 0;
        EXPECT_FALSE(txns->begin(txn));
        return txn;
    }

    SlotId insert(TxnId txn, PageId page, std::string_view text) {
        SlotId slot = 0;
        EXPECT_FALSE(txns->insert(txn, page, bytes_of(text), slot));
        return slot;
    }

    Tuples contents(PageId page) const {
        ReadPageGuard guard;
        EXPECT_FALSE(pool->fetch_read(page, guard));
        PageBuffer copy;
        std::memcpy(copy.data(), guard.data().data(), kPageSize);
        return tuples_of(copy);
    }

    /// Tuples of the page as the store has it (what is "on disk").
    Tuples stored_contents(PageId page) const {
        PageBuffer copy;
        EXPECT_FALSE(store.peek(page, copy.bytes()));
        return tuples_of(copy);
    }

    /// Every durable log record, in order.
    std::vector<LogRecord> durable_log() {
        std::vector<LogRecord> records;
        const auto bytes = log_storage.contents();
        std::size_t at = kFirstLsn;
        while (at + kLogRecordHeaderSize <= bytes.size()) {
            const std::uint32_t size = peek_log_record_size(std::span(bytes).subspan(at));
            LogRecord record;
            if (at + size > bytes.size() || decode_log_record(std::span(bytes).subspan(at, size), at, record)) {
                break;
            }
            records.push_back(record);
            at += size;
        }
        return records;
    }

private:
    static Tuples tuples_of(PageBuffer& copy) {
        const SlottedPage page(copy.bytes());
        EXPECT_FALSE(page.validate());
        Tuples tuples;
        for (SlotId slot = 0; slot < page.slot_count(); ++slot) {
            std::span<const std::byte> payload;
            if (!page.read(slot, payload)) {
                tuples.emplace(slot, std::vector<std::byte>(payload.begin(), payload.end()));
            }
        }
        return tuples;
    }
};

inline Tuples tuples(std::initializer_list<std::pair<SlotId, std::string_view>> list) {
    Tuples out;
    for (const auto& [slot, text] : list) {
        out.emplace(slot, bytes_of(text));
    }
    return out;
}

}  // namespace blackbox::storage::testing
