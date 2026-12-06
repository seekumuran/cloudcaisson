// Child process for wal_crash_test.cpp: opens the database, runs ARIES recovery, then runs the
// bank workload on several threads until a watchdog thread kills the process with std::_Exit.
// That skips destructors, buffer-pool flushes and log flushes, like kill -9. It also exits
// with _Exit when the workload finishes, so every run ends in a crash.
//
// Usage: blackbox_wal_crash_child <dir> <seed> <threads> <kill_after_us> <txns_per_thread>
// Prints "commit <thread> <n>" (flushed) after each successful commit; n = commits so far.
// Exit codes: 3 killed by the watchdog, 0 workload finished, 2 error (message on stdout).

#include "blackbox/storage/buffer_pool.hpp"
#include "blackbox/storage/disk_manager.hpp"
#include "blackbox/storage/file_log_storage.hpp"
#include "blackbox/storage/log_manager.hpp"
#include "blackbox/storage/recovery.hpp"
#include "blackbox/storage/slotted_page.hpp"
#include "blackbox/storage/transaction_manager.hpp"

#include "wal_bank_workload.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace blackbox::storage;

std::mutex output_mutex;

[[noreturn]] void fail(const std::string& what, std::error_code ec = {}) {
    {
        const std::lock_guard lock(output_mutex);
        std::printf("error %s: %s\n", what.c_str(), ec.message().c_str());
        std::fflush(stdout);
    }
    std::_Exit(2);
}

void check(std::error_code ec, const char* what) {
    if (ec) {
        fail(what, ec);
    }
}

struct Location {
    PageId page;
    SlotId slot;
};

class Worker {
public:
    Worker(BufferPoolManager& pool, TransactionManager& txns, std::uint64_t seed, int thread)
        : pool_(pool), txns_(txns), seed_(seed), thread_(thread) {}

    void run(std::uint64_t count, bool checkpointer) {
        locate();
        const std::uint64_t start = progress_;
        for (std::uint64_t seq = start; seq < start + count; ++seq) {
            const bank::Plan p = bank::plan(seed_, thread_, seq);
            if (p.decoy) {
                TxnId txn = 0;
                check(txns_.begin(txn), "begin decoy");
                transfer(txn, p.decoy_from, p.decoy_to, p.decoy_amount);
                check(txns_.abort(txn), "abort decoy");
            }
            TxnId txn = 0;
            check(txns_.begin(txn), "begin");
            transfer(txn, p.from, p.to, p.amount);
            if (p.move) {
                move(txn, p.move_account, p.move_page);
            }
            write(txn, progress_location_, bank::Record{bank::progress_id(thread_), static_cast<std::int64_t>(seq + 1)});
            check(txns_.commit(txn), "commit");
            {
                const std::lock_guard lock(output_mutex);
                std::printf("commit %d %llu\n", thread_, static_cast<unsigned long long>(seq + 1));
                std::fflush(stdout);
            }
            if (checkpointer && seq % 25 == 24) {
                check(txns_.checkpoint(), "checkpoint");
            }
        }
    }

private:
    bank::Record read(const Location& at) {
        ReadPageGuard guard;
        check(pool_.fetch_read(at.page, guard), "fetch");
        PageBuffer copy;
        std::memcpy(copy.data(), guard.data().data(), kPageSize);
        const SlottedPage page(copy.bytes());
        std::span<const std::byte> payload;
        check(page.read(at.slot, payload), "read tuple");
        bank::Record record;
        if (!bank::decode(payload, record)) {
            fail("decode");
        }
        return record;
    }

    void write(TxnId txn, const Location& at, const bank::Record& record) {
        check(txns_.update(txn, at.page, at.slot, bank::encode(record)), "update");
    }

    void transfer(TxnId txn, int from, int to, std::int64_t amount) {
        bank::Record a = read(accounts_[static_cast<std::size_t>(from)]);
        bank::Record b = read(accounts_[static_cast<std::size_t>(to)]);
        a.value -= amount;
        b.value += amount;
        write(txn, accounts_[static_cast<std::size_t>(from)], a);
        write(txn, accounts_[static_cast<std::size_t>(to)], b);
    }

    void move(TxnId txn, int account, int page_index) {
        Location& at = accounts_[static_cast<std::size_t>(account)];
        const bank::Record record = read(at);
        check(txns_.erase(txn, at.page, at.slot), "erase");
        const PageId page = bank::thread_page(thread_, page_index);
        SlotId slot = 0;
        check(txns_.insert(txn, page, bank::encode(record), slot), "insert");
        at = Location{page, slot};
    }

    void locate() {
        accounts_.assign(bank::kAccounts, Location{kInvalidPageId, 0});
        for (int j = 0; j < bank::kPagesPerThread; ++j) {
            const PageId id = bank::thread_page(thread_, j);
            ReadPageGuard guard;
            check(pool_.fetch_read(id, guard), "fetch for locate");
            PageBuffer copy;
            std::memcpy(copy.data(), guard.data().data(), kPageSize);
            const SlottedPage page(copy.bytes());
            check(page.validate(), "validate");
            for (SlotId slot = 0; slot < page.slot_count(); ++slot) {
                std::span<const std::byte> payload;
                if (page.read(slot, payload)) {
                    continue;
                }
                bank::Record record;
                if (!bank::decode(payload, record)) {
                    fail("decode in locate");
                }
                if (record.id == bank::progress_id(thread_)) {
                    progress_location_ = Location{id, slot};
                    progress_ = static_cast<std::uint64_t>(record.value);
                } else {
                    accounts_[static_cast<std::size_t>(record.id - bank::account_id(thread_, 0))] = Location{id, slot};
                }
            }
        }
    }

    BufferPoolManager& pool_;
    TransactionManager& txns_;
    std::uint64_t seed_;
    int thread_;
    std::vector<Location> accounts_;
    Location progress_location_{kInvalidPageId, 0};
    std::uint64_t progress_{0};
};

}  // namespace

int main(int argc, char** argv) {
    if (argc != 6) {
        std::printf("usage: %s <dir> <seed> <threads> <kill_after_us> <txns_per_thread>\n", argv[0]);
        return 64;
    }
    const std::filesystem::path dir = argv[1];
    const std::uint64_t seed = std::strtoull(argv[2], nullptr, 10);
    const int threads = std::atoi(argv[3]);
    const auto kill_after = std::chrono::microseconds(std::strtoll(argv[4], nullptr, 10));
    const std::uint64_t txns_per_thread = std::strtoull(argv[5], nullptr, 10);

    // Armed before opening anything, so some kills land inside recovery itself.
    std::thread([kill_after] {
        std::this_thread::sleep_for(kill_after);
        std::_Exit(3);
    }).detach();

    std::error_code ec;
    DiskManagerOptions disk_options;
    disk_options.create_if_missing = false;
    auto disk = DiskManager::open(dir / "db", disk_options, ec);
    check(ec, "open db");
    auto log_storage = FileLogStorage::open(dir / "wal", ec);
    check(ec, "open wal");
    auto log = LogManager::open(*log_storage, {}, ec);
    check(ec, "open log");
    BufferPoolManager pool(*disk, 6);  // smaller than the 3 pages x threads working set
    RecoveryReport report;
    check(recover(*log, pool, report), "recover");
    TransactionManager txns(*log, pool, *disk, report.next_txn_id);

    std::vector<std::thread> workers;
    for (int t = 0; t < threads; ++t) {
        workers.emplace_back([&, t] { Worker(pool, txns, seed, t).run(txns_per_thread, t == 0); });
    }
    for (auto& worker : workers) {
        worker.join();
    }
    std::fflush(stdout);
    std::_Exit(0);
}
