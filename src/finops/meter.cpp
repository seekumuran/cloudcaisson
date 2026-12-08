// bb-finops metering core: thread CPU clocks, per-thread attribution switching, transaction
// scopes and the collector.

#include "blackbox/finops/meter.hpp"

#include <algorithm>
#include <chrono>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <intrin.h>
#include <windows.h>
#else
#include <time.h>
#endif

namespace blackbox::finops {

namespace {

constexpr std::array<std::string_view, kMetricCount> kNames = {
    "cpu_ns",       "io_read_bytes", "io_write_bytes", "io_read_ops",   "io_write_ops",
    "io_syncs",     "net_rx_bytes",  "net_tx_bytes",   "prompt_tokens", "completion_tokens",
};

#if defined(_WIN32)
/// Invariant-TSC ticks per second, measured once against the performance counter. Windows
/// thread and process cycle times count at this rate.
std::uint64_t tsc_hz() noexcept {
    static const std::uint64_t hz = [] {
        LARGE_INTEGER frequency{};
        LARGE_INTEGER a{};
        LARGE_INTEGER b{};
        QueryPerformanceFrequency(&frequency);
        QueryPerformanceCounter(&a);
        const std::uint64_t t0 = __rdtsc();
        Sleep(25);
        QueryPerformanceCounter(&b);
        const std::uint64_t t1 = __rdtsc();
        const auto ticks = static_cast<std::uint64_t>(b.QuadPart - a.QuadPart);
        if (ticks == 0 || t1 <= t0) {
            return std::uint64_t{1'000'000'000};
        }
        __extension__ using u128 = unsigned __int128;
        return static_cast<std::uint64_t>(static_cast<u128>(t1 - t0) *
                                          static_cast<u128>(frequency.QuadPart) / ticks);
    }();
    return hz;
}

std::uint64_t cycles_to_ns(std::uint64_t cycles) noexcept {
    __extension__ using u128 = unsigned __int128;
    return static_cast<std::uint64_t>(static_cast<u128>(cycles) * 1'000'000'000u / tsc_hz());
}
#endif

}  // namespace

std::string_view metric_name(Metric metric) noexcept {
    const auto i = static_cast<std::size_t>(metric);
    return i < kNames.size() ? kNames[i] : std::string_view("unknown");
}

std::optional<Metric> parse_metric(std::string_view name) noexcept {
    for (std::size_t i = 0; i < kNames.size(); ++i) {
        if (kNames[i] == name) {
            return static_cast<Metric>(i);
        }
    }
    return std::nullopt;
}

Usage& Usage::operator+=(const Usage& other) noexcept {
    for (std::size_t i = 0; i < kMetricCount; ++i) {
        values[i] += other.values[i];
    }
    return *this;
}

bool Usage::empty() const noexcept {
    return std::all_of(values.begin(), values.end(), [](std::uint64_t v) { return v == 0; });
}

std::uint64_t thread_cpu_ns() noexcept {
#if defined(_WIN32)
    ULONG64 cycles = 0;
    QueryThreadCycleTime(GetCurrentThread(), &cycles);
    return cycles_to_ns(cycles);
#else
    timespec ts{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return static_cast<std::uint64_t>(ts.tv_sec) * 1'000'000'000u + static_cast<std::uint64_t>(ts.tv_nsec);
#endif
}

std::uint64_t process_cpu_ns() noexcept {
#if defined(_WIN32)
    ULONG64 cycles = 0;
    QueryProcessCycleTime(GetCurrentProcess(), &cycles);
    return cycles_to_ns(cycles);
#else
    timespec ts{};
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts);
    return static_cast<std::uint64_t>(ts.tv_sec) * 1'000'000'000u + static_cast<std::uint64_t>(ts.tv_nsec);
#endif
}

std::uint64_t monotonic_ns() noexcept {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

// ---------------------------------------------------------------------------------- Transaction

namespace detail {

struct Transaction : std::enable_shared_from_this<Transaction> {
    Collector* collector{nullptr};
    std::shared_ptr<Transaction> parent;
    std::uint64_t id{0};
    std::uint64_t root{0};
    std::uint32_t depth{0};
    std::uint64_t start_ns{0};

    mutable std::mutex info_mutex;
    std::string kind;
    std::string name;
    std::string tenant;
    std::string principal;
    std::string outcome;

    std::array<std::atomic<std::uint64_t>, kMetricCount> self{};
    std::array<std::atomic<std::uint64_t>, kMetricCount> children{};
    std::atomic<bool> closed{false};

    void add(Metric m, std::uint64_t amount) noexcept {
        if (amount == 0) {
            return;
        }
        if (closed.load(std::memory_order_acquire)) {
            try {
                collector->charge_unattributed("late", m, amount);
            } catch (...) {
                // Accounting must never throw into instrumented code.
            }
            return;
        }
        self[static_cast<std::size_t>(m)].fetch_add(amount, std::memory_order_relaxed);
    }

    [[nodiscard]] Usage load_self() const noexcept {
        Usage u;
        for (std::size_t i = 0; i < kMetricCount; ++i) {
            u.values[i] = self[i].load(std::memory_order_relaxed);
        }
        return u;
    }

    [[nodiscard]] Usage load_children() const noexcept {
        Usage u;
        for (std::size_t i = 0; i < kMetricCount; ++i) {
            u.values[i] = children[i].load(std::memory_order_relaxed);
        }
        return u;
    }

    [[nodiscard]] TransactionRecord record(const Usage& self_usage) const {
        TransactionRecord r;
        r.id = id;
        r.parent = parent ? parent->id : 0;
        r.root = root;
        r.depth = depth;
        {
            const std::lock_guard lock(info_mutex);
            r.kind = kind;
            r.name = name;
            r.tenant = tenant;
            r.principal = principal;
            r.outcome = outcome;
        }
        r.start_ns = start_ns;
        r.self = self_usage;
        r.inclusive = self_usage + load_children();
        return r;
    }
};

}  // namespace detail

namespace {

struct ThreadState {
    detail::Transaction* current{nullptr};
    std::uint64_t mark{0};  ///< thread_cpu_ns() when `current` last became current or was charged.
};

thread_local ThreadState t_state;

/// Charges the CPU since the mark to the current transaction and makes `next` current.
void switch_to(detail::Transaction* next) noexcept {
    if (t_state.current == nullptr && next == nullptr) {
        return;
    }
    const std::uint64_t now = thread_cpu_ns();
    if (t_state.current != nullptr && now > t_state.mark) {
        t_state.current->add(Metric::cpu_ns, now - t_state.mark);
    }
    t_state.current = next;
    t_state.mark = now;
}

}  // namespace

Handle current() noexcept { return Handle{t_state.current}; }

void charge(Metric metric, std::uint64_t amount, Collector* fallback, std::string_view account) noexcept {
    if (t_state.current != nullptr) {
        t_state.current->add(metric, amount);
        return;
    }
    if (fallback != nullptr && amount != 0) {
        try {
            fallback->charge_unattributed(account, metric, amount);
        } catch (...) {
            // Accounting must never throw into instrumented code.
        }
    }
}

// ---------------------------------------------------------------------------------- scopes

TransactionScope::TransactionScope(Collector* collector, std::string kind, std::string name, std::string tenant,
                                   std::string principal) {
    if (collector == nullptr) {
        return;
    }
    auto tx = std::make_shared<detail::Transaction>();
    tx->collector = collector;
    tx->id = collector->next_id();
    detail::Transaction* parent = t_state.current;
    if (parent != nullptr && parent->collector == collector) {
        tx->parent = parent->shared_from_this();
        tx->root = parent->root;
        tx->depth = parent->depth + 1;
        if (tenant.empty()) {
            const std::lock_guard lock(parent->info_mutex);
            tenant = parent->tenant;
        }
        if (principal.empty()) {
            const std::lock_guard lock(parent->info_mutex);
            principal = parent->principal;
        }
    } else {
        tx->root = tx->id;
    }
    tx->kind = std::move(kind);
    tx->name = std::move(name);
    tx->tenant = std::move(tenant);
    tx->principal = std::move(principal);
    tx->start_ns = monotonic_ns();
    collector->opened(tx);
    previous_ = t_state.current;
    switch_to(tx.get());
    tx_ = std::move(tx);
}

TransactionScope::~TransactionScope() {
    try {
        (void)finish();
    } catch (...) {
        // A destructor must not throw; the record is lost, the thread state is restored.
    }
}

std::uint64_t TransactionScope::id() const noexcept { return tx_ ? tx_->id : 0; }

void TransactionScope::set_name(std::string name) {
    if (tx_) {
        const std::lock_guard lock(tx_->info_mutex);
        tx_->name = std::move(name);
    }
}

void TransactionScope::set_tenant(std::string tenant) {
    if (tx_) {
        const std::lock_guard lock(tx_->info_mutex);
        tx_->tenant = std::move(tenant);
    }
}

void TransactionScope::set_principal(std::string principal) {
    if (tx_) {
        const std::lock_guard lock(tx_->info_mutex);
        tx_->principal = std::move(principal);
    }
}

void TransactionScope::set_outcome(std::string outcome) {
    if (tx_) {
        const std::lock_guard lock(tx_->info_mutex);
        tx_->outcome = std::move(outcome);
    }
}

Usage TransactionScope::usage() const {
    if (!tx_) {
        return {};
    }
    Usage u = tx_->load_self();
    if (t_state.current == tx_.get()) {
        const std::uint64_t now = thread_cpu_ns();
        u[Metric::cpu_ns] += now > t_state.mark ? now - t_state.mark : 0;
    }
    return u;
}

std::optional<TransactionRecord> TransactionScope::finish() {
    if (!tx_) {
        return std::nullopt;
    }
    std::shared_ptr<detail::Transaction> tx = std::move(tx_);
    // Charge this thread's CPU up to now to whichever transaction is current, then hand the
    // thread back to the previous one. That is right both in order (current is this one) and
    // after out-of-order destruction (current is a scope still open), which the header forbids
    // but which must not lose CPU time.
    switch_to(previous_);
    tx->closed.store(true, std::memory_order_release);
    TransactionRecord record = tx->record(tx->load_self());
    record.wall_ns = monotonic_ns() - tx->start_ns;
    if (tx->parent) {
        for (std::size_t i = 0; i < kMetricCount; ++i) {
            tx->parent->children[i].fetch_add(record.inclusive.values[i], std::memory_order_relaxed);
        }
    }
    tx->collector->finished(*tx, record);
    return record;
}

AttachScope::AttachScope(Handle handle) noexcept : tx_(handle.tx) {
    if (tx_ == nullptr) {
        return;
    }
    previous_ = t_state.current;
    switch_to(tx_);
}

AttachScope::AttachScope(Handle handle, std::uint64_t since_cpu_ns) noexcept : tx_(handle.tx) {
    if (tx_ == nullptr) {
        return;
    }
    previous_ = t_state.current;
    switch_to(tx_);
    if (previous_ == nullptr && since_cpu_ns < t_state.mark) {
        t_state.mark = since_cpu_ns;  // the idle stretch before the job belongs to it too
    }
}

AttachScope::~AttachScope() {
    if (tx_ == nullptr) {
        return;
    }
    switch_to(previous_);
}

// ---------------------------------------------------------------------------------- Collector

Usage CollectorSnapshot::total(bool with_unattributed) const {
    Usage u = finished_self + live_self;
    if (with_unattributed) {
        for (const auto& [account, usage] : unattributed) {
            u += usage;
        }
    }
    return u;
}

Collector::Collector(CollectorOptions options)
    : options_(options), created_ns_(monotonic_ns()), created_cpu_ns_(process_cpu_ns()),
      listeners_(std::make_shared<const std::map<std::uint64_t, Listener>>()) {
    options_.recent_capacity = std::max<std::size_t>(1, options_.recent_capacity);
}

Collector::~Collector() = default;

void Collector::opened(const std::shared_ptr<detail::Transaction>& tx) {
    const std::lock_guard lock(mutex_);
    live_.emplace(tx->id, tx);
}

void Collector::finished(detail::Transaction& tx, const TransactionRecord& record) {
    {
        const std::lock_guard lock(mutex_);
        live_.erase(tx.id);
        ++finished_;
        finished_self_ += record.self;
        Rollup& r = rollups_[RollupKey{record.tenant, record.kind}];
        ++r.transactions;
        r.wall_ns += record.wall_ns;
        r.self += record.self;
        if (record.parent == 0) {
            ++r.roots;
            r.inclusive_roots += record.inclusive;
        }
        if (recent_.size() < options_.recent_capacity) {
            recent_.push_back(record);
        } else {
            recent_[recent_head_] = record;
            recent_head_ = (recent_head_ + 1) % recent_.size();
        }
    }
    std::shared_ptr<const std::map<std::uint64_t, Listener>> listeners;
    {
        const std::lock_guard lock(listeners_mutex_);
        listeners = listeners_;
    }
    for (const auto& [id, listener] : *listeners) {
        try {
            listener(record);
        } catch (...) {
            // A failing exporter must not break the transaction that finished.
        }
    }
}

CollectorSnapshot Collector::snapshot() const {
    CollectorSnapshot s;
    std::vector<std::shared_ptr<detail::Transaction>> live;
    {
        const std::lock_guard lock(mutex_);
        s.finished = finished_;
        s.finished_self = finished_self_;
        s.unattributed = unattributed_;
        for (const auto& [id, weak] : live_) {
            if (auto tx = weak.lock()) {
                live.push_back(std::move(tx));
            }
        }
    }
    s.live = live.size();
    for (const auto& tx : live) {
        s.live_self += tx->load_self();
    }
    s.process_cpu_ns = process_cpu_ns() - created_cpu_ns_;
    s.uptime_ns = monotonic_ns() - created_ns_;
    return s;
}

std::map<RollupKey, Rollup> Collector::rollups() const {
    const std::lock_guard lock(mutex_);
    return rollups_;
}

std::vector<TransactionRecord> Collector::recent() const {
    const std::lock_guard lock(mutex_);
    std::vector<TransactionRecord> out;
    out.reserve(recent_.size());
    for (std::size_t i = 0; i < recent_.size(); ++i) {
        out.push_back(recent_[(recent_head_ + i) % recent_.size()]);
    }
    return out;
}

std::vector<TransactionRecord> Collector::live() const {
    std::vector<std::shared_ptr<detail::Transaction>> txs;
    {
        const std::lock_guard lock(mutex_);
        for (const auto& [id, weak] : live_) {
            if (auto tx = weak.lock()) {
                txs.push_back(std::move(tx));
            }
        }
    }
    const std::uint64_t now = monotonic_ns();
    std::vector<TransactionRecord> out;
    for (const auto& tx : txs) {
        TransactionRecord r = tx->record(tx->load_self());
        r.wall_ns = now - tx->start_ns;
        out.push_back(std::move(r));
    }
    return out;
}

std::uint64_t Collector::add_listener(Listener listener) {
    const std::lock_guard lock(listeners_mutex_);
    auto copy = std::make_shared<std::map<std::uint64_t, Listener>>(*listeners_);
    const std::uint64_t id = next_listener_++;
    copy->emplace(id, std::move(listener));
    listeners_ = std::move(copy);
    return id;
}

void Collector::remove_listener(std::uint64_t id) {
    const std::lock_guard lock(listeners_mutex_);
    auto copy = std::make_shared<std::map<std::uint64_t, Listener>>(*listeners_);
    copy->erase(id);
    listeners_ = std::move(copy);
}

void Collector::charge_unattributed(std::string_view account, Metric metric, std::uint64_t amount) {
    const std::lock_guard lock(mutex_);
    auto it = unattributed_.find(account);
    if (it == unattributed_.end()) {
        it = unattributed_.emplace(std::string(account), Usage{}).first;
    }
    it->second[metric] += amount;
}

void Collector::reset() {
    const std::lock_guard lock(mutex_);
    recent_.clear();
    recent_head_ = 0;
    finished_ = 0;
    finished_self_ = {};
    rollups_.clear();
    unattributed_.clear();
}

}  // namespace blackbox::finops
