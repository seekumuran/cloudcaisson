#pragma once

// bb-finops metering core: exact resource attribution per enterprise transaction.
//
// A transaction is any unit of business work a caller wants priced: an agent turn, one
// mediated tool call, an RPC, a saga step. TransactionScope opens one on the current thread
// (as a child of the thread's current transaction, if any); everything the thread consumes
// until the scope closes is charged to it:
//
//   cpu_ns        Thread CPU time, sampled at every attribution switch. Each thread keeps one
//                 "current" transaction and a CPU mark; entering or leaving a scope samples
//                 the thread's CPU clock and charges the delta since the mark to the
//                 transaction that was current. Every CPU nanosecond a thread spends inside a
//                 scope is therefore charged to exactly one transaction: nested scopes never
//                 double count, and time outside any scope is never charged.
//                   POSIX:   clock_gettime(CLOCK_THREAD_CPUTIME_ID), nanoseconds.
//                   Windows: QueryThreadCycleTime (cycle-exact, unlike GetThreadTimes, which
//                            is sampled at the clock tick), converted at the invariant TSC
//                            rate calibrated once per process against QueryPerformanceCounter.
//                 Work a transaction fans out to other threads (bb-runtime ThreadPool
//                 workers) is charged through AttachScope, the same switch on those threads,
//                 including the CPU each worker spent waiting for and waking into that job.
//   io_*          Bytes and operations through the metered storage decorators (finops.hpp).
//   net_*         Bytes received / sent by metered endpoints (RpcGuard).
//   *_tokens      Model tokens: prompt tokens are those the model processed (prefill,
//                 including re-feeds after a context switch: real compute), completion tokens
//                 those it generated.
//
// Every metric is an exact unsigned integer count; no sampling, no estimation. Usage is kept
// per transaction as `self` (charged while it was the thread's current transaction) and
// `inclusive` (self plus every child's inclusive usage, added when the child ends).
//
// A Collector receives each finished transaction (real time: listeners run on the finishing
// thread), keeps rollups per (tenant, kind), a ring of recent records, the live set (in-flight
// transactions with their usage so far), and unattributed charges by account (I/O done by
// background threads, such as a weight streamer's loader). It also samples process CPU so
// attribution coverage can be reconciled: attributed CPU never exceeds what the process used.
//
// Threading: charges are relaxed atomic adds on the leaf transaction; a thread's current
// transaction is thread-local. Charges must happen-before the transaction ends (scopes nest,
// and ThreadPool::parallel_for joins its workers before returning); a charge that arrives
// after the end is counted as unattributed under account "late".

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace blackbox::finops {

enum class Metric : std::uint8_t {
    cpu_ns = 0,
    io_read_bytes,
    io_write_bytes,
    io_read_ops,
    io_write_ops,
    io_syncs,
    net_rx_bytes,
    net_tx_bytes,
    prompt_tokens,
    completion_tokens,
};
inline constexpr std::size_t kMetricCount = 10;

/// "cpu_ns", "io_read_bytes", ...
[[nodiscard]] std::string_view metric_name(Metric metric) noexcept;
[[nodiscard]] std::optional<Metric> parse_metric(std::string_view name) noexcept;

/// Exact counts per metric.
struct Usage {
    std::array<std::uint64_t, kMetricCount> values{};

    [[nodiscard]] std::uint64_t operator[](Metric m) const noexcept { return values[static_cast<std::size_t>(m)]; }
    [[nodiscard]] std::uint64_t& operator[](Metric m) noexcept { return values[static_cast<std::size_t>(m)]; }
    Usage& operator+=(const Usage& other) noexcept;
    friend Usage operator+(Usage a, const Usage& b) noexcept { return a += b; }
    friend bool operator==(const Usage&, const Usage&) = default;
    [[nodiscard]] bool empty() const noexcept;
};

/// This thread's CPU time in nanoseconds (see the header comment for the clock used).
[[nodiscard]] std::uint64_t thread_cpu_ns() noexcept;
/// The whole process's CPU time in nanoseconds, same clock family as thread_cpu_ns().
[[nodiscard]] std::uint64_t process_cpu_ns() noexcept;
/// Monotonic wall clock in nanoseconds.
[[nodiscard]] std::uint64_t monotonic_ns() noexcept;

/// A finished transaction.
struct TransactionRecord {
    std::uint64_t id{0};
    std::uint64_t parent{0};   ///< 0 for a root.
    std::uint64_t root{0};     ///< id of the root of its tree (itself for a root).
    std::uint32_t depth{0};
    std::string kind;          ///< "agent.turn", "agent.tool", "rpc", ...
    std::string name;          ///< "sql.query", "treasury.Transfer", a session id, ...
    std::string tenant;
    std::string principal;
    std::string outcome;       ///< Free-form result label ("executed", "denied", ...); may be empty.
    std::uint64_t start_ns{0}; ///< monotonic_ns() at open.
    std::uint64_t wall_ns{0};
    Usage self;
    Usage inclusive;
};

class Collector;

namespace detail {
struct Transaction;
}

/// The transaction a thread is working for, to hand to other threads (AttachScope). Valid
/// while the transaction's scope is open.
struct Handle {
    detail::Transaction* tx{nullptr};
    [[nodiscard]] explicit operator bool() const noexcept { return tx != nullptr; }
};

/// The calling thread's current transaction (empty if none).
[[nodiscard]] Handle current() noexcept;

/// Charges `amount` of `metric` to the thread's current transaction. Without one, the charge
/// goes to `fallback`'s unattributed account `account` (dropped if `fallback` is null).
void charge(Metric metric, std::uint64_t amount, Collector* fallback = nullptr,
            std::string_view account = "unattributed") noexcept;

/// Opens a transaction on this thread for as long as the scope lives. With a null collector
/// the scope does nothing (so instrumented code costs one branch when metering is off). A
/// scope whose thread already has a current transaction of the same collector becomes its
/// child. Scopes must be destroyed in reverse order of creation on their thread.
class TransactionScope {
public:
    TransactionScope(Collector* collector, std::string kind, std::string name, std::string tenant = {},
                     std::string principal = {});
    ~TransactionScope();
    TransactionScope(const TransactionScope&) = delete;
    TransactionScope& operator=(const TransactionScope&) = delete;

    [[nodiscard]] bool active() const noexcept { return tx_ != nullptr; }
    [[nodiscard]] std::uint64_t id() const noexcept;
    [[nodiscard]] Handle handle() const noexcept { return Handle{tx_.get()}; }
    /// Identity learned after the scope opened (e.g. once a credential is verified).
    void set_name(std::string name);
    void set_tenant(std::string tenant);
    void set_principal(std::string principal);
    void set_outcome(std::string outcome);
    /// Self usage so far, including this thread's CPU up to now.
    [[nodiscard]] Usage usage() const;
    /// Ends the transaction now and returns its record (the destructor then does nothing).
    /// Only valid while this scope is the thread's innermost one.
    std::optional<TransactionRecord> finish();

private:
    std::shared_ptr<detail::Transaction> tx_;
    detail::Transaction* previous_{nullptr};
};

/// Works for `handle`'s transaction on this thread (e.g. a pool worker running a chunk of the
/// transaction's parallel_for). An empty handle does nothing.
class AttachScope {
public:
    explicit AttachScope(Handle handle) noexcept;
    /// Also charges this thread's CPU since `since_cpu_ns` (a thread_cpu_ns() reading taken
    /// earlier on this thread, while it worked for no transaction) to `handle`: a pool worker
    /// uses it to bill the CPU it spent waiting for and waking into the job.
    AttachScope(Handle handle, std::uint64_t since_cpu_ns) noexcept;
    ~AttachScope();
    AttachScope(const AttachScope&) = delete;
    AttachScope& operator=(const AttachScope&) = delete;

private:
    detail::Transaction* tx_;
    detail::Transaction* previous_{nullptr};
};

struct RollupKey {
    std::string tenant;
    std::string kind;
    friend auto operator<=>(const RollupKey&, const RollupKey&) = default;
};

/// Aggregate of finished transactions of one (tenant, kind). Usage is `self` summed, so
/// rollups over different kinds add up without double counting; `inclusive_roots` sums the
/// inclusive usage of the root transactions among them (whole business transactions).
struct Rollup {
    std::uint64_t transactions{0};
    std::uint64_t roots{0};
    std::uint64_t wall_ns{0};
    Usage self;
    Usage inclusive_roots;
};

struct CollectorOptions {
    std::size_t recent_capacity{4096};  ///< Finished records kept for recent().
};

struct CollectorSnapshot {
    std::uint64_t finished{0};
    std::uint64_t live{0};
    Usage finished_self;                         ///< Sum of self usage of finished transactions.
    Usage live_self;                             ///< Usage so far of in-flight transactions.
    std::map<std::string, Usage, std::less<>> unattributed;  ///< By account.
    std::uint64_t process_cpu_ns{0};             ///< Process CPU since the collector was created.
    std::uint64_t uptime_ns{0};

    /// finished_self + live_self (+ unattributed when `with_unattributed`).
    [[nodiscard]] Usage total(bool with_unattributed) const;
};

class Collector {
public:
    explicit Collector(CollectorOptions options = {});
    ~Collector();
    Collector(const Collector&) = delete;
    Collector& operator=(const Collector&) = delete;

    [[nodiscard]] CollectorSnapshot snapshot() const;
    [[nodiscard]] std::map<RollupKey, Rollup> rollups() const;
    /// Finished records, oldest first (at most recent_capacity).
    [[nodiscard]] std::vector<TransactionRecord> recent() const;
    /// Live transactions with their usage so far (self and inclusive of finished children).
    [[nodiscard]] std::vector<TransactionRecord> live() const;

    /// Called with every finished record, on the finishing thread, outside the collector's
    /// lock. Exceptions are swallowed. Returns an id for remove_listener().
    using Listener = std::function<void(const TransactionRecord&)>;
    std::uint64_t add_listener(Listener listener);
    void remove_listener(std::uint64_t id);

    void charge_unattributed(std::string_view account, Metric metric, std::uint64_t amount);
    /// Clears finished records, rollups and unattributed usage (live transactions stay).
    void reset();

private:
    friend class TransactionScope;
    friend struct detail::Transaction;
    friend void charge(Metric, std::uint64_t, Collector*, std::string_view) noexcept;

    std::uint64_t next_id() noexcept { return next_id_.fetch_add(1, std::memory_order_relaxed); }
    void opened(const std::shared_ptr<detail::Transaction>& tx);
    void finished(detail::Transaction& tx, const TransactionRecord& record);

    CollectorOptions options_;
    std::atomic<std::uint64_t> next_id_{1};
    std::uint64_t created_ns_;
    std::uint64_t created_cpu_ns_;
    mutable std::mutex mutex_;
    std::map<std::uint64_t, std::weak_ptr<detail::Transaction>> live_;
    std::vector<TransactionRecord> recent_;
    std::size_t recent_head_{0};
    std::uint64_t finished_{0};
    Usage finished_self_;
    std::map<RollupKey, Rollup> rollups_;
    std::map<std::string, Usage, std::less<>> unattributed_;
    mutable std::mutex listeners_mutex_;
    std::shared_ptr<const std::map<std::uint64_t, Listener>> listeners_;
    std::uint64_t next_listener_{1};
};

}  // namespace blackbox::finops
