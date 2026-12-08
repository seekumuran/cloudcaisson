// Real process kills: a child process (wal_crash_child.cpp) runs a multi-threaded bank
// workload on a DiskManager database with a file-backed WAL until a watchdog std::_Exit()s
// it at a random moment. That can be mid-transaction, mid-flush, mid-checkpoint or
// mid-recovery. After every kill the test recovers a copy of the files and checks:
//   * atomicity  — every account appears exactly once with a well-formed record, and the
//                  balances equal the workload replayed for exactly P commits;
//   * durability — P is at least the last commit the child reported before it died.
// The next child then recovers the original (crashed) files itself and continues the workload.

#include "blackbox/storage/buffer_pool.hpp"
#include "blackbox/storage/disk_manager.hpp"
#include "blackbox/storage/file_log_storage.hpp"
#include "blackbox/storage/log_manager.hpp"
#include "blackbox/storage/recovery.hpp"
#include "blackbox/storage/slotted_page.hpp"
#include "blackbox/storage/transaction_manager.hpp"

#include "wal_bank_workload.hpp"

#include <gtest/gtest.h>

#if !defined(_WIN32)
#include <sys/wait.h>
#endif

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <random>
#include <sstream>
#include <string>
#include <vector>

namespace blackbox::storage {
namespace {

constexpr std::uint64_t kSeed = 20261202;
constexpr int kThreads = 3;

class TempDir {
public:
    TempDir() {
        const auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
        path_ = std::filesystem::temp_directory_path() /
                (std::string("bb-wal-") + info->name() + "-" + std::to_string(std::random_device{}()));
        std::filesystem::remove_all(path_);
        std::filesystem::create_directories(path_);
    }
    ~TempDir() {
        std::error_code ignored;
        std::filesystem::remove_all(path_, ignored);
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

private:
    std::filesystem::path path_;
};

/// An open database on `dir`: DiskManager + FileLogStorage + LogManager + pool (+ recovery).
struct FileDb {
    std::unique_ptr<DiskManager> disk;
    std::unique_ptr<FileLogStorage> log_storage;
    std::unique_ptr<LogManager> log;
    std::unique_ptr<BufferPoolManager> pool;
    std::unique_ptr<TransactionManager> txns;
    RecoveryReport report;

    explicit FileDb(const std::filesystem::path& dir, bool create = false) {
        std::error_code ec;
        DiskManagerOptions options;
        options.create_if_missing = create;
        disk = DiskManager::open(dir / "db", options, ec);
        EXPECT_FALSE(ec) << "db: " << ec.message();
        log_storage = FileLogStorage::open(dir / "wal", ec);
        EXPECT_FALSE(ec) << "wal: " << ec.message();
        log = LogManager::open(*log_storage, {}, ec);
        EXPECT_FALSE(ec) << "log: " << ec.message();
        pool = std::make_unique<BufferPoolManager>(*disk, 8);
        ec = recover(*log, *pool, report);
        EXPECT_FALSE(ec) << "recover: " << ec.message();
        txns = std::make_unique<TransactionManager>(*log, *pool, *disk, report.next_txn_id);
    }

    /// Clean shutdown: pages and log flushed, disk metadata synced.
    ~FileDb() {
        txns.reset();
        if (pool) {
            EXPECT_FALSE(pool->flush_all());
        }
        pool.reset();
        log.reset();
        log_storage.reset();
        if (disk) {
            EXPECT_FALSE(disk->close());
        }
    }
    FileDb(const FileDb&) = delete;
    FileDb& operator=(const FileDb&) = delete;
};

void create_database(const std::filesystem::path& dir) {
    FileDb db(dir, /*create=*/true);
    for (int t = 0; t < kThreads; ++t) {
        for (int j = 0; j < bank::kPagesPerThread; ++j) {
            PageId id = kInvalidPageId;
            ASSERT_FALSE(db.txns->create_page(id));
            ASSERT_EQ(id, bank::thread_page(t, j));
        }
    }
    TxnId txn = 0;
    ASSERT_FALSE(db.txns->begin(txn));
    for (int t = 0; t < kThreads; ++t) {
        for (int a = 0; a < bank::kAccounts; ++a) {
            SlotId slot = 0;
            const PageId page = bank::thread_page(t, a % bank::kPagesPerThread);
            ASSERT_FALSE(db.txns->insert(txn, page, bank::encode({bank::account_id(t, a), bank::kInitialBalance}), slot));
        }
        SlotId slot = 0;
        ASSERT_FALSE(db.txns->insert(txn, bank::thread_page(t, 0), bank::encode({bank::progress_id(t), 0}), slot));
    }
    ASSERT_FALSE(db.txns->commit(txn));
    ASSERT_FALSE(db.txns->checkpoint());
}

/// Last commit number the child printed, per thread.
std::vector<std::uint64_t> reported_commits(const std::filesystem::path& output, std::string& text) {
    std::ifstream in(output);
    std::stringstream buffer;
    buffer << in.rdbuf();
    text = buffer.str();
    std::vector<std::uint64_t> last(kThreads, 0);
    std::istringstream lines(text);
    std::string word;
    int thread = 0;
    std::uint64_t n = 0;
    while (lines >> word) {
        if (word == "commit" && lines >> thread >> n && thread >= 0 && thread < kThreads) {
            last[static_cast<std::size_t>(thread)] = std::max(last[static_cast<std::size_t>(thread)], n);
        }
    }
    return last;
}

/// Recovers `dir` and checks every thread's accounts. Returns the progress per thread.
std::vector<std::uint64_t> verify(const std::filesystem::path& dir, const std::vector<std::uint64_t>& reported,
                                  RecoveryReport* report_out = nullptr) {
    FileDb db(dir);
    if (report_out != nullptr) {
        *report_out = db.report;
    }
    std::vector<std::uint64_t> progress(kThreads, 0);
    for (int t = 0; t < kThreads; ++t) {
        std::map<std::uint64_t, std::int64_t> found;
        for (int j = 0; j < bank::kPagesPerThread; ++j) {
            ReadPageGuard guard;
            EXPECT_FALSE(db.pool->fetch_read(bank::thread_page(t, j), guard));
            PageBuffer copy;
            std::memcpy(copy.data(), guard.data().data(), kPageSize);
            const SlottedPage page(copy.bytes());
            EXPECT_FALSE(page.validate());
            for (SlotId slot = 0; slot < page.slot_count(); ++slot) {
                std::span<const std::byte> payload;
                if (page.read(slot, payload)) {
                    continue;
                }
                bank::Record record;
                EXPECT_TRUE(bank::decode(payload, record)) << "thread " << t << " page " << j << " slot " << slot;
                EXPECT_TRUE(found.emplace(record.id, record.value).second)
                    << "record " << record.id << " exists twice (a half-applied move)";
            }
        }
        EXPECT_EQ(found.size(), static_cast<std::size_t>(bank::kAccounts) + 1) << "thread " << t;
        const auto p = found.find(bank::progress_id(t));
        if (p == found.end()) {
            ADD_FAILURE() << "thread " << t << " lost its progress record";
            continue;
        }
        const auto commits = static_cast<std::uint64_t>(p->second);
        progress[static_cast<std::size_t>(t)] = commits;
        EXPECT_GE(commits, reported[static_cast<std::size_t>(t)])
            << "thread " << t << ": a commit the child reported as durable was lost";
        const auto expected = bank::expected_balances(kSeed, t, commits);
        for (int a = 0; a < bank::kAccounts; ++a) {
            const auto it = found.find(bank::account_id(t, a));
            if (it == found.end()) {
                ADD_FAILURE() << "thread " << t << " account " << a << " vanished";
                continue;
            }
            EXPECT_EQ(it->second, expected[static_cast<std::size_t>(a)])
                << "thread " << t << " account " << a << " after " << commits << " commits";
        }
    }
    return progress;
}

int run_child(const std::filesystem::path& dir, std::int64_t kill_after_us, const std::filesystem::path& output) {
    std::string command = "\"" + std::string(BLACKBOX_WAL_CRASH_CHILD) + "\" \"" + dir.string() + "\" " +
                          std::to_string(kSeed) + " " + std::to_string(kThreads) + " " +
                          std::to_string(kill_after_us) + " 400 > \"" + output.string() + "\" 2>&1";
#if defined(_WIN32)
    command = "\"" + command + "\"";  // cmd.exe strips one pair of outer quotes
    return std::system(command.c_str());
#else
    // std::system returns a wait status on POSIX: decode the child's exit code (or report a
    // signal death as 128 + signal, the shell convention).
    int status = std::system(command.c_str());  // not const: macOS's W* macros cast &status to int*
    if (status != -1 && WIFEXITED(status)) {
        return WEXITSTATUS(status);
    }
    return status != -1 && WIFSIGNALED(status) ? 128 + WTERMSIG(status) : -1;
#endif
}

TEST(WalCrash, KilledProcessesRecoverToACommittedPrefix) {
    TempDir root;
    const auto live = root.path() / "live";
    const auto check = root.path() / "check";
    std::filesystem::create_directories(live);
    ASSERT_NO_FATAL_FAILURE(create_database(live));

    std::mt19937_64 rng(kSeed);
    // A few very early kills land inside the child's own recovery.
    const std::vector<std::int64_t> schedule = {150'000, 2'000, 400'000, 30'000, 800'000, 5'000, 250'000, 1'200'000};
    std::vector<std::uint64_t> previous(kThreads, 0);
    std::uint64_t total_progress = 0;
    // On a loaded machine (sanitized CI runners) process start-up can eat most of each window,
    // so when the fixed schedule leaves too little committed work to prove anything, keep going
    // with longer windows rather than depend on wall-clock speed.
    constexpr std::uint64_t kMinProgress = 50;
    constexpr std::size_t kMaxExtraRounds = 6;
    for (std::size_t round = 0;
         round < schedule.size() || (total_progress <= kMinProgress && round < schedule.size() + kMaxExtraRounds);
         ++round) {
        const std::int64_t window =
            round < schedule.size() ? schedule[round] : std::int64_t{2'000'000} << (round - schedule.size());
        const auto kill_after = window + static_cast<std::int64_t>(rng() % 20'000);
        const auto output = root.path() / ("child-" + std::to_string(round) + ".txt");
        const int status = run_child(live, kill_after, output);
        std::string text;
        const auto reported = reported_commits(output, text);
        ASSERT_TRUE(status == 3 || status == 0) << "round " << round << " child exit " << status << ":\n" << text;

        // Recover a copy, so the next child still starts from the crashed files.
        std::filesystem::remove_all(check);
        std::filesystem::create_directories(check);
        std::filesystem::copy_file(live / "db", check / "db");
        std::filesystem::copy_file(live / "wal", check / "wal");
        std::vector<std::uint64_t> progress;
        RecoveryReport report;
        ASSERT_NO_FATAL_FAILURE(progress = verify(check, reported, &report)) << "round " << round;
        std::string summary = "exit=" + std::to_string(status) + " losers=" + std::to_string(report.losers.size()) +
                              " redone=" + std::to_string(report.records_redone) +
                              " undone=" + std::to_string(report.records_undone) + " reported/recovered=";
        for (int t = 0; t < kThreads; ++t) {
            summary += std::to_string(reported[static_cast<std::size_t>(t)]) + "/" +
                       std::to_string(progress[static_cast<std::size_t>(t)]) + " ";
        }
        ::testing::Test::RecordProperty("round_" + std::to_string(round), summary);
        for (int t = 0; t < kThreads; ++t) {
            EXPECT_GE(progress[static_cast<std::size_t>(t)], previous[static_cast<std::size_t>(t)])
                << "progress went backwards";
            total_progress += progress[static_cast<std::size_t>(t)] - previous[static_cast<std::size_t>(t)];
        }
        previous = progress;
    }
    EXPECT_GT(total_progress, kMinProgress) << "the children barely ran; the test proves little";

    // Finally: recover the original in-process, shut down cleanly, and reopen.
    const std::vector<std::uint64_t> none(kThreads, 0);
    const auto recovered = verify(live, previous);
    EXPECT_EQ(verify(live, none), recovered) << "a clean restart must not change anything";
}

TEST(WalCrash, FileLogStorageReopensAndDropsATornTail) {
    TempDir root;
    std::vector<Lsn> lsns;
    {
        std::error_code ec;
        auto storage = FileLogStorage::open(root.path() / "wal", ec);
        ASSERT_FALSE(ec);
        auto log = LogManager::open(*storage, {}, ec);
        ASSERT_FALSE(ec);
        for (TxnId t = 1; t <= 3; ++t) {
            LogRecord record = LogRecord::make_insert(t, 2, 0, std::vector<std::byte>(300, std::byte{1}));
            ASSERT_FALSE(log->append(record));
            lsns.push_back(record.lsn);
        }
    }  // destructor flushes
    std::filesystem::resize_file(root.path() / "wal", lsns[2] + 17);
    std::error_code ec;
    auto storage = FileLogStorage::open(root.path() / "wal", ec);
    ASSERT_FALSE(ec);
    auto log = LogManager::open(*storage, {}, ec);
    ASSERT_FALSE(ec);
    EXPECT_EQ(log->next_lsn(), lsns[2]);
    EXPECT_EQ(log->stats().truncated_tail, 17u);
    EXPECT_EQ(std::filesystem::file_size(root.path() / "wal"), lsns[2]);
    LogRecord read;
    ASSERT_FALSE(log->read(lsns[1], read));
    EXPECT_EQ(read.txn, 2u);
}

}  // namespace
}  // namespace blackbox::storage
