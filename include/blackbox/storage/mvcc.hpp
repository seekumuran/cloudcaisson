#pragma once

// MvccStore: a multi-version, transactional key-value store with Snapshot Isolation.
//
// Versions. Every key has a version chain. Each version (a value or a tombstone) carries the
// commit timestamp of the transaction that wrote it. Timestamps come from one counter. A
// commit installs all its versions under one timestamp before publishing it, so a snapshot
// sees a commit entirely or not at all.
//
// Transactions.
//   * begin() takes read_ts = the last committed timestamp. Reads return, for each key, the
//     newest version with timestamp <= read_ts. Writers never block readers and readers
//     never block writers.
//   * Writes are buffered in the transaction's write set (read-your-own-writes) and become
//     visible to others only on commit.
//   * Every get records its key and every scan its range in the read set.
//
// Conflicts (first committer wins). A commit fails with write_conflict, and the transaction
// is rolled back, if any key in its write set has a committed version newer than read_ts:
// someone else wrote that key after our snapshot. The same check runs at put/erase time to
// fail early. This also stops two blind inserts of the same key, and lost updates.
//
// Isolation levels.
//   * snapshot: the above. Permits write skew, where two transactions read overlapping
//     data and then write disjoint keys.
//   * serializable: additionally, at commit a writing transaction validates its read set.
//     If any key it read, or any key in a range it scanned, has a version committed after
//     read_ts, the commit fails with serialization_failure. This is backward-validation OCC.
//     It makes the transaction equivalent to running atomically at its commit timestamp,
//     which rules out write skew and phantoms. Read-only transactions serialise at read_ts
//     and never fail.
//
// Garbage collection. The watermark is the oldest read_ts of any active transaction (or the
// last commit if none). A version older than the newest version at or below the watermark
// can never be read again, so it is reclaimed. A key whose only remaining version is a
// tombstone at or below the watermark is removed entirely. GC runs on a background thread
// every `gc_interval`, or on demand. It works in batches, so commits and reads are never
// held up for long.
//
// Durability (optional). With a log, each commit appends one redo record (CRC-framed:
// commit timestamp plus write set) before its versions are installed, synced if
// `sync_commits`. open() replays the log and ignores a torn final record, so a reopened
// store holds exactly the committed transactions. The log is not truncated. Checkpointing
// it is future work.
//
// Concurrency: commits are serialised by a commit mutex (validation, timestamp, log append,
// install). Version chains sit behind a reader-writer index lock plus a per-chain mutex
// against GC trimming. Every member of MvccStore and MvccTransaction is thread-safe, but
// one transaction should be used from one thread at a time. The store must outlive its
// transactions.

#include "blackbox/storage/log_storage.hpp"
#include "blackbox/storage/storage_error.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <shared_mutex>
#include <span>
#include <string>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace blackbox::storage {

using Timestamp = std::uint64_t;
using ByteView = std::span<const std::byte>;

enum class IsolationLevel : std::uint8_t { snapshot, serializable };

struct MvccOptions {
    /// Redo log for durability (null = in-memory only). Must outlive the store.
    LogStorage* log{nullptr};
    bool sync_commits{false};
    bool background_gc{true};
    std::chrono::milliseconds gc_interval{20};
};

struct MvccStats {
    std::uint64_t commits{0};
    std::uint64_t read_only_commits{0};
    std::uint64_t write_conflicts{0};
    std::uint64_t serialization_failures{0};
    std::uint64_t user_aborts{0};
    std::uint64_t gc_runs{0};
    std::uint64_t versions_reclaimed{0};
    std::uint64_t keys_removed{0};
    std::uint64_t live_versions{0};
    std::uint64_t keys{0};
    std::uint64_t replayed_commits{0};
};

class MvccStore;

class MvccTransaction {
public:
    enum class State : std::uint8_t { active, committed, aborted };

    ~MvccTransaction();  ///< Aborts if still active.
    MvccTransaction(const MvccTransaction&) = delete;
    MvccTransaction& operator=(const MvccTransaction&) = delete;

    /// key_not_found if absent (or deleted) in this snapshot.
    std::error_code get(ByteView key, std::vector<std::byte>& value);
    std::error_code put(ByteView key, ByteView value);
    std::error_code erase(ByteView key);
    /// Visits live keys in [from, to] as of the snapshot, with this transaction's own writes
    /// applied, in key order, until `visit` returns false. `visit` may call back into the
    /// transaction or the store.
    std::error_code scan(ByteView from, ByteView to, const std::function<bool(ByteView, ByteView)>& visit);

    /// write_conflict or serialization_failure abort the transaction.
    std::error_code commit();
    /// Discards the write set. Idempotent on a finished transaction.
    void abort();

    [[nodiscard]] State state() const noexcept { return state_; }
    [[nodiscard]] IsolationLevel isolation() const noexcept { return isolation_; }
    [[nodiscard]] Timestamp read_ts() const noexcept { return read_ts_; }
    /// 0 until committed (and for read-only commits).
    [[nodiscard]] Timestamp commit_ts() const noexcept { return commit_ts_; }

    /// Keys read with get() (present or not).
    [[nodiscard]] const std::set<std::string>& read_keys() const noexcept { return read_keys_; }
    /// Inclusive ranges read with scan().
    [[nodiscard]] const std::vector<std::pair<std::string, std::string>>& read_ranges() const noexcept {
        return read_ranges_;
    }
    /// Buffered writes: key → value, or nullopt for a delete.
    [[nodiscard]] const std::map<std::string, std::optional<std::string>>& write_set() const noexcept {
        return write_set_;
    }

private:
    friend class MvccStore;
    MvccTransaction(MvccStore& store, std::uint64_t id, Timestamp read_ts, IsolationLevel isolation)
        : store_(store), id_(id), read_ts_(read_ts), isolation_(isolation) {}
    std::error_code write(ByteView key, std::optional<std::string> value);
    void finish(State state);

    MvccStore& store_;
    std::uint64_t id_;
    Timestamp read_ts_;
    Timestamp commit_ts_{0};
    IsolationLevel isolation_;
    State state_{State::active};
    std::set<std::string> read_keys_;
    std::vector<std::pair<std::string, std::string>> read_ranges_;
    std::map<std::string, std::optional<std::string>> write_set_;
};

class MvccStore {
public:
    /// Replays `options.log` (if any). Starts the GC thread if enabled.
    static std::error_code open(const MvccOptions& options, std::unique_ptr<MvccStore>& out);
    ~MvccStore();
    MvccStore(const MvccStore&) = delete;
    MvccStore& operator=(const MvccStore&) = delete;

    [[nodiscard]] std::unique_ptr<MvccTransaction> begin(IsolationLevel isolation = IsolationLevel::snapshot);

    /// One synchronous GC pass.
    void collect_garbage();
    /// The oldest timestamp any active (or future) transaction can read at.
    [[nodiscard]] Timestamp watermark() const;
    [[nodiscard]] Timestamp last_committed() const noexcept { return last_committed_.load(std::memory_order_acquire); }
    [[nodiscard]] std::size_t active_transactions() const;
    /// Versions currently stored for `key` (0 if the key has no chain).
    [[nodiscard]] std::size_t version_count(ByteView key) const;
    [[nodiscard]] MvccStats stats() const;

private:
    friend class MvccTransaction;
    struct Version {
        Timestamp ts;
        std::optional<std::string> value;  // nullopt = tombstone
    };
    struct Chain {
        mutable std::mutex mutex;  // guards versions against GC trimming
        std::vector<Version> versions;  // oldest first
    };
    enum class Lookup { found, deleted, absent };

    explicit MvccStore(const MvccOptions& options) : options_(options) {}
    std::error_code replay();
    /// Newest version of `key` with ts <= `at`.
    Lookup read_version(const std::string& key, Timestamp at, std::string& value) const;
    /// Newest committed timestamp of `key` (0 if none). Needs index_mutex_ (shared).
    Timestamp newest_ts(const std::string& key) const;
    std::error_code commit(MvccTransaction& txn);
    void unregister(std::uint64_t id);
    void gc_loop();

    MvccOptions options_;
    std::uint64_t log_end_{0};

    mutable std::shared_mutex index_mutex_;
    std::map<std::string, std::unique_ptr<Chain>> index_;

    std::mutex commit_mutex_;  // also guards log_end_ and log_failure_
    std::atomic<Timestamp> last_committed_{0};
    /// After a failed log write or sync nobody knows whether that record is durable, so every
    /// later commit is refused rather than risk replaying an "aborted" transaction.
    std::error_code log_failure_;

    mutable std::mutex registry_mutex_;  // guards active_ and next_txn_id_
    std::unordered_map<std::uint64_t, Timestamp> active_;
    std::uint64_t next_txn_id_{1};

    std::mutex gc_pass_mutex_;  // one GC pass at a time
    std::mutex gc_mutex_;       // guards stopping_ (with gc_wake_)
    std::condition_variable gc_wake_;
    bool stopping_{false};
    std::thread gc_thread_;

    std::atomic<std::uint64_t> commits_{0};
    std::atomic<std::uint64_t> read_only_commits_{0};
    std::atomic<std::uint64_t> write_conflicts_{0};
    std::atomic<std::uint64_t> serialization_failures_{0};
    std::atomic<std::uint64_t> user_aborts_{0};
    std::atomic<std::uint64_t> gc_runs_{0};
    std::atomic<std::uint64_t> versions_reclaimed_{0};
    std::atomic<std::uint64_t> keys_removed_{0};
    std::atomic<std::uint64_t> live_versions_{0};
    std::uint64_t replayed_commits_{0};
};

}  // namespace blackbox::storage
