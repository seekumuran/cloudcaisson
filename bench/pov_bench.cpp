// Proof-of-value benchmark driver for `make pov-benchmark` (python/pov orchestrates it).
//
// Every suite runs real CloudCaisson components over real CloudCaisson-RPC loopback connections and
// prints one line per measurement, "POV {json}", for python/pov to collect:
//
//   --suite scaling   N-node Raft cluster (RaftServer + RaftWal on disk or in memory), C
//                     closed-loop clients proposing unique writes to the leader for S seconds.
//                     A write counts when propose() returns: committed by a majority and applied
//                     on the leader. Reports throughput and latency percentiles, plus WAL
//                     records / syncs / bytes. N = 1 is the single-node baseline (same code path,
//                     one voter).
//   --suite failover  K trials on a fresh N-node cluster under client load: the leader is
//                     killed (its server stopped: sockets closed, nothing more sent) and we
//                     measure election time (a survivor leads and has committed in its term),
//                     write RTO (first acknowledged write after the kill), the restarted node's
//                     catch-up time from its own WAL, and RPO: acknowledged writes missing from
//                     any replica after convergence (must be 0), plus duplicates applied.
//   --suite swim      K trials of scheduler failover: 5 SWIM nodes, the orchestrator on node 1
//                     re-plans workloads when a node dies; RTO = kill -> committed new plan.
//
// Options: --nodes N --clients C --seconds S --payload B --wal disk|memory --trials K --seed X
//          --workdir DIR (scratch for disk WALs; default: system temp)

#include "blackbox/control/raft_server.hpp"
#include "blackbox/control/swim_server.hpp"
#include "blackbox/sched/orchestrator.hpp"
#include "blackbox/storage/lsm/file_system.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <numeric>
#include <optional>
#include <ratio>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace {

using namespace blackbox;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

// ---------------------------------------------------------------------------------- output

class Json {
public:
    Json& str(std::string_view key, std::string_view value) {
        sep(key);
        out_ += '"';
        for (const char c : value) {
            if (c == '"' || c == '\\') {
                out_ += '\\';
            }
            out_ += c;
        }
        out_ += '"';
        return *this;
    }
    Json& num(std::string_view key, double value) {
        sep(key);
        char buf[64];
        std::snprintf(buf, sizeof(buf), "%.3f", value);
        out_ += buf;
        return *this;
    }
    Json& integer(std::string_view key, std::uint64_t value) {
        sep(key);
        out_ += std::to_string(value);
        return *this;
    }
    Json& boolean(std::string_view key, bool value) {
        sep(key);
        out_ += value ? "true" : "false";
        return *this;
    }
    void emit() const {
        std::printf("POV {%s}\n", out_.c_str());
        std::fflush(stdout);
    }

private:
    void sep(std::string_view key) {
        if (!out_.empty()) {
            out_ += ',';
        }
        out_ += '"';
        out_ += key;
        out_ += "\":";
    }
    std::string out_;
};

double ms(Clock::duration d) { return std::chrono::duration<double, std::milli>(d).count(); }

double percentile(std::vector<double>& sorted, double p) {
    if (sorted.empty()) {
        return 0;
    }
    const auto rank = static_cast<std::size_t>(std::ceil(p / 100.0 * static_cast<double>(sorted.size())));
    return sorted[std::clamp<std::size_t>(rank, 1, sorted.size()) - 1];
}

// ---------------------------------------------------------------------------------- the replicated app

/// An append-only list of byte strings, with a set to detect duplicate application.
class ListMachine final : public control::StateMachine {
public:
    void apply(const control::LogEntry& entry) override {
        const std::lock_guard lock(mutex_);
        std::string v(reinterpret_cast<const char*>(entry.data.data()), entry.data.size());
        if (!(seen_.insert(v).second)) {
            ++duplicates_;
        }
        values_.push_back(std::move(v));
    }
    std::vector<std::byte> snapshot() override {
        const std::lock_guard lock(mutex_);
        std::vector<std::byte> out;
        for (const std::string& v : values_) {
            const auto n = static_cast<std::uint32_t>(v.size());
            for (int i = 0; i < 4; ++i) {
                out.push_back(static_cast<std::byte>((n >> (8 * i)) & 0xFF));
            }
            const auto* p = reinterpret_cast<const std::byte*>(v.data());
            out.insert(out.end(), p, p + v.size());
        }
        return out;
    }
    void restore(std::span<const std::byte> image) override {
        const std::lock_guard lock(mutex_);
        values_.clear();
        seen_.clear();
        for (std::size_t at = 0; at + 4 <= image.size();) {
            std::uint32_t n = 0;
            for (int i = 0; i < 4; ++i) {
                n |= static_cast<std::uint32_t>(image[at + static_cast<std::size_t>(i)]) << (8 * i);
            }
            at += 4;
            std::string v(reinterpret_cast<const char*>(image.data() + at), n);
            seen_.insert(v);
            values_.push_back(std::move(v));
            at += n;
        }
    }
    [[nodiscard]] std::set<std::string> seen() const {
        const std::lock_guard lock(mutex_);
        return seen_;
    }
    [[nodiscard]] std::uint64_t duplicates() const {
        const std::lock_guard lock(mutex_);
        return duplicates_;
    }

private:
    mutable std::mutex mutex_;
    std::vector<std::string> values_;
    std::set<std::string> seen_;
    std::uint64_t duplicates_{0};
};

// ---------------------------------------------------------------------------------- cluster

struct Options {
    std::string suite;
    std::uint32_t nodes{3};
    std::uint32_t clients{8};
    double seconds{3.0};
    std::uint32_t payload{128};
    std::string wal{"disk"};
    std::uint32_t trials{5};
    std::uint64_t seed{45};
    std::filesystem::path workdir{std::filesystem::temp_directory_path()};
};

class Cluster {
public:
    Cluster(std::uint32_t size, std::uint64_t seed, bool disk, const std::filesystem::path& root)
        : seed_(seed), disk_(disk), root_(root) {
        for (control::NodeId id = 1; id <= size; ++id) {
            voters_.push_back(id);
        }
        for (const control::NodeId id : voters_) {
            Node& n = nodes_[id];
            if (disk_) {
                const auto dir = root_ / ("node-" + std::to_string(id));
                std::filesystem::remove_all(dir);
                n.fs = std::make_unique<storage::lsm::DirectoryFileSystem>(dir);
            } else {
                n.fs = std::make_unique<storage::lsm::MemoryFileSystem>();
            }
            start(id);
        }
        exchange();
    }
    ~Cluster() {
        for (auto& [id, n] : nodes_) {
            if (auto s = server(id)) {
                s->stop();
            }
        }
        if (disk_) {
            std::error_code ec;
            std::filesystem::remove_all(root_, ec);
        }
    }

    /// Starts node `id`, or restarts it on its existing WAL after kill(). The old instance must
    /// no longer be in use (clients stopped): it is destroyed first, releasing its WAL lock.
    void start(control::NodeId id) {
        {
            std::vector<std::shared_ptr<control::RaftServer>> old;
            {
                const std::lock_guard lock(mutex_);
                old = std::move(graveyard_[id]);
                graveyard_.erase(id);
            }
        }
        Node& n = nodes_.at(id);
        n.machine = std::make_unique<ListMachine>();
        control::RaftServerOptions options;
        options.raft.id = id;
        options.raft.voters = voters_;
        options.raft.seed = seed_ * 131 + id;
        options.raft.election_ticks = 10;
        options.raft.max_entries_per_message = 256;
        options.tick = 10ms;
        options.snapshot_threshold = 4096;
        for (const auto& [peer, other] : nodes_) {
            if (auto s = server(peer); s && peer != id) {
                options.peers.push_back(control::Member{peer, s->address()});
            }
        }
        std::unique_ptr<control::RaftServer> created;
        if (const std::error_code ec = control::RaftServer::start(options, *n.fs, *n.machine, created)) {
            throw std::runtime_error("RaftServer::start(" + std::to_string(id) + "): " + ec.message());
        }
        const std::lock_guard lock(mutex_);
        n.server = std::shared_ptr<control::RaftServer>(std::move(created));
    }

    void exchange() {
        for (const auto& [id, n] : nodes_) {
            for (const auto& [peer, other] : nodes_) {
                auto a = server(id);
                auto b = server(peer);
                if (a && b && id != peer) {
                    a->set_peer_address(peer, b->address());
                }
            }
        }
    }

    /// Stops a node's server; the object stays alive (clients may still hold it) until the
    /// cluster is destroyed.
    void kill(control::NodeId id) {
        std::shared_ptr<control::RaftServer> s;
        {
            const std::lock_guard lock(mutex_);
            s = std::move(nodes_.at(id).server);
            graveyard_[id].push_back(s);
        }
        s->stop();
    }

    [[nodiscard]] std::shared_ptr<control::RaftServer> server(control::NodeId id) const {
        const std::lock_guard lock(mutex_);
        const auto it = nodes_.find(id);
        return it == nodes_.end() ? nullptr : it->second.server;
    }
    [[nodiscard]] const ListMachine& machine(control::NodeId id) const { return *nodes_.at(id).machine; }
    [[nodiscard]] const std::vector<control::NodeId>& ids() const noexcept { return voters_; }

    /// A leader other than `exclude`. With `serving`, only one that has committed everything it
    /// holds (true right after it committed its term's no-op on an idle cluster; under continuous
    /// load a leader almost always has entries in flight, so detection after a kill uses the
    /// role alone and write availability is measured by acknowledgements).
    std::optional<control::NodeId> leader(std::chrono::milliseconds timeout,
                                          std::optional<control::NodeId> exclude = std::nullopt,
                                          bool serving = true) const {
        const auto deadline = Clock::now() + timeout;
        do {
            for (const control::NodeId id : voters_) {
                auto s = server(id);
                if (!s || exclude == id) {
                    continue;
                }
                const control::RaftStatus st = s->status();
                if (st.role == control::Role::leader && (!serving || st.commit >= st.last_index)) {
                    return id;
                }
            }
            std::this_thread::sleep_for(1ms);
        } while (Clock::now() < deadline);
        return std::nullopt;
    }

    [[nodiscard]] control::RaftServerStats stats(control::NodeId id) const {
        auto s = server(id);
        return s ? s->stats() : control::RaftServerStats{};
    }

private:
    struct Node {
        std::unique_ptr<storage::lsm::FileSystem> fs;
        std::unique_ptr<ListMachine> machine;
        std::shared_ptr<control::RaftServer> server;
    };
    std::uint64_t seed_;
    bool disk_;
    std::filesystem::path root_;
    std::vector<control::NodeId> voters_;
    mutable std::mutex mutex_;
    std::map<control::NodeId, Node> nodes_;
    std::map<control::NodeId, std::vector<std::shared_ptr<control::RaftServer>>> graveyard_;
};

std::vector<std::byte> value_bytes(const std::string& id, std::uint32_t payload) {
    std::string v = id;
    v.push_back('|');
    while (v.size() < payload) {
        v.push_back(static_cast<char>('a' + (v.size() % 26)));
    }
    return {reinterpret_cast<const std::byte*>(v.data()), reinterpret_cast<const std::byte*>(v.data()) + v.size()};
}

struct Ack {
    std::string value;
    Clock::time_point at;
    control::NodeId node{0};
    double latency_us{0};
};

/// Closed-loop clients: each proposes unique values to the current leader until `stop`.
class Load {
public:
    Load(Cluster& cluster, std::uint32_t clients, std::uint32_t payload, std::string tag)
        : cluster_(cluster), payload_(payload), tag_(std::move(tag)) {
        for (std::uint32_t c = 0; c < clients; ++c) {
            threads_.emplace_back([this, c] { run(c); });
        }
    }
    ~Load() { stop(); }

    void stop() {
        stop_ = true;
        for (std::thread& t : threads_) {
            if (t.joinable()) {
                t.join();
            }
        }
    }

    [[nodiscard]] std::vector<Ack> acks() const {
        const std::lock_guard lock(acks_mutex_);
        return acks_;
    }
    /// The earliest acknowledgement after `after` served by a node other than `except`.
    [[nodiscard]] std::optional<Clock::time_point> first_ack(Clock::time_point after, control::NodeId except) const {
        const std::lock_guard lock(acks_mutex_);
        std::optional<Clock::time_point> best;
        for (const Ack& a : acks_) {
            if (a.at > after && a.node != except && (!best || a.at < *best)) {
                best = a.at;
            }
        }
        return best;
    }
    [[nodiscard]] std::uint64_t errors() const noexcept { return errors_.load(); }
    [[nodiscard]] std::uint64_t attempts() const noexcept { return attempts_.load(); }

private:
    void run(std::uint32_t client) {
        control::NodeId hint = 0;
        std::uint64_t seq = 0;
        while (!stop_) {
            if (hint == 0) {
                const auto l = cluster_.leader(200ms, std::nullopt, false);
                hint = l.value_or(0);
                if (hint == 0) {
                    continue;
                }
            }
            auto server = cluster_.server(hint);
            if (!server) {
                hint = 0;
                continue;
            }
            const std::string id = tag_ + "-c" + std::to_string(client) + "-" + std::to_string(seq++);
            const auto bytes = value_bytes(id, payload_);
            const auto t0 = Clock::now();
            ++attempts_;
            const std::error_code ec = server->propose(bytes, 2000ms);
            const auto t1 = Clock::now();
            if (ec) {
                ++errors_;
                hint = 0;
                continue;
            }
            const std::lock_guard lock(acks_mutex_);
            acks_.push_back(Ack{std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size()), t1, hint,
                                std::chrono::duration<double, std::micro>(t1 - t0).count()});
        }
    }

    Cluster& cluster_;
    std::uint32_t payload_;
    std::string tag_;
    mutable std::mutex acks_mutex_;
    std::vector<Ack> acks_;
    std::vector<std::thread> threads_;
    std::atomic<bool> stop_{false};
    std::atomic<std::uint64_t> errors_{0};
    std::atomic<std::uint64_t> attempts_{0};
};

// ---------------------------------------------------------------------------------- suites

int suite_scaling(const Options& o) {
    const auto root = o.workdir / ("bb-pov-scaling-" + std::to_string(o.nodes) + "-" + std::to_string(o.clients));
    Cluster cluster(o.nodes, o.seed, o.wal == "disk", root);
    const auto leader = cluster.leader(10s);
    if (!leader) {
        std::fprintf(stderr, "no leader elected\n");
        return 1;
    }
    // Warm up (connections, allocator), then measure a fixed window.
    {
        Load warm(cluster, o.clients, o.payload, "warm");
        std::this_thread::sleep_for(500ms);
    }
    std::uint64_t syncs_before = 0;
    for (const control::NodeId id : cluster.ids()) {
        syncs_before += cluster.stats(id).wal.syncs;
    }
    const auto t0 = Clock::now();
    Load load(cluster, o.clients, o.payload, "w");
    std::this_thread::sleep_for(std::chrono::duration<double>(o.seconds));
    load.stop();
    const double elapsed = std::chrono::duration<double>(Clock::now() - t0).count();
    std::vector<double> lat;
    for (const Ack& a : load.acks()) {
        lat.push_back(a.latency_us);
    }
    std::sort(lat.begin(), lat.end());
    std::uint64_t syncs = 0;
    std::uint64_t messages = 0;
    for (const control::NodeId id : cluster.ids()) {
        const auto st = cluster.stats(id);
        syncs += st.wal.syncs;
        messages += st.messages_sent;
    }
    const double mean = lat.empty() ? 0 : std::accumulate(lat.begin(), lat.end(), 0.0) / static_cast<double>(lat.size());
    Json()
        .str("suite", "scaling")
        .integer("nodes", o.nodes)
        .integer("clients", o.clients)
        .integer("payload_bytes", o.payload)
        .str("wal", o.wal)
        .num("seconds", elapsed)
        .integer("writes", lat.size())
        .integer("errors", load.errors())
        .num("writes_per_s", static_cast<double>(lat.size()) / elapsed)
        .num("mean_us", mean)
        .num("p50_us", percentile(lat, 50))
        .num("p95_us", percentile(lat, 95))
        .num("p99_us", percentile(lat, 99))
        .num("max_us", lat.empty() ? 0 : lat.back())
        .integer("wal_syncs", syncs - syncs_before)
        .integer("messages_sent", messages)
        .emit();
    return 0;
}

int suite_failover(const Options& o) {
    int status = 0;
    for (std::uint32_t trial = 0; trial < o.trials; ++trial) {
        const auto root = o.workdir / ("bb-pov-failover-" + std::to_string(trial));
        Cluster cluster(o.nodes, o.seed + trial, o.wal == "disk", root);
        const auto leader = cluster.leader(10s);
        if (!leader) {
            std::fprintf(stderr, "trial %u: no leader\n", trial);
            return 1;
        }
        Load load(cluster, o.clients, o.payload, "t" + std::to_string(trial));
        std::this_thread::sleep_for(std::chrono::duration<double>(o.seconds / 2));

        // Kill whoever leads right now (leadership can move during the warm-up).
        const auto victim = cluster.leader(5s, std::nullopt, false);
        if (!victim) {
            std::fprintf(stderr, "trial %u: no leader before the kill\n", trial);
            return 1;
        }
        const auto killed_at = Clock::now();
        cluster.kill(*victim);
        const auto elected = cluster.leader(10s, *victim, false);
        const auto elected_at = Clock::now();
        // Write RTO: the first write acknowledged by a survivor after the kill.
        std::optional<Clock::time_point> first_ack;
        const auto give_up = killed_at + 10s;
        while (!(first_ack = load.first_ack(killed_at, *victim)) && Clock::now() < give_up) {
            std::this_thread::sleep_for(1ms);
        }
        std::this_thread::sleep_for(std::chrono::duration<double>(o.seconds / 2));
        load.stop();
        const std::vector<Ack> acks = load.acks();

        // Bring the old leader back on its own WAL; time its catch-up to the new leader.
        double rejoin_ms = -1;
        std::uint64_t target = 0;
        if (elected) {
            target = cluster.server(*elected)->status().commit;
        }
        const auto restarted_at = Clock::now();
        cluster.start(*victim);
        cluster.exchange();
        while (Clock::now() < restarted_at + 15s) {
            if (cluster.server(*victim)->status().applied >= target) {
                rejoin_ms = ms(Clock::now() - restarted_at);
                break;
            }
            std::this_thread::sleep_for(1ms);
        }
        // Converge: every replica applies everything committed, then check every acked write.
        std::uint64_t lost = 0;
        std::uint64_t duplicates = 0;
        const auto converge_deadline = Clock::now() + 15s;
        bool converged = false;
        while (!converged && Clock::now() < converge_deadline) {
            converged = true;
            std::uint64_t commit = 0;
            for (const control::NodeId id : cluster.ids()) {
                commit = std::max(commit, cluster.server(id)->status().commit);
            }
            for (const control::NodeId id : cluster.ids()) {
                converged = converged && cluster.server(id)->status().applied >= commit;
            }
            if (!converged) {
                std::this_thread::sleep_for(5ms);
            }
        }
        for (const control::NodeId id : cluster.ids()) {
            const std::set<std::string> seen = cluster.machine(id).seen();
            for (const Ack& a : acks) {
                if (!(seen.contains(a.value))) {
                    ++lost;
                }
            }
            duplicates += cluster.machine(id).duplicates();
        }
        const bool recovered = elected.has_value() && first_ack.has_value();
        status = recovered && lost == 0 && duplicates == 0 ? status : 2;
        Json()
            .str("suite", "failover")
            .integer("trial", trial)
            .integer("nodes", o.nodes)
            .integer("clients", o.clients)
            .str("wal", o.wal)
            .integer("killed_leader", *victim)
            .integer("new_leader", elected.value_or(0))
            .boolean("recovered", recovered)
            .num("election_ms", elected ? ms(elected_at - killed_at) : -1)
            .num("write_rto_ms", first_ack ? ms(*first_ack - killed_at) : -1)
            .num("rejoin_ms", rejoin_ms)
            .integer("acked_writes", acks.size())
            .integer("lost_acked_writes", lost)
            .integer("duplicate_applies", duplicates)
            .boolean("converged", converged)
            .integer("client_errors", load.errors())
            .emit();
    }
    return status;
}

constexpr std::uint64_t kGiB = 1ull << 30;

sched::Workload work(std::string name, std::uint64_t millicores, std::uint64_t mem_gib, std::uint32_t replicas,
                     contracts::FailoverStrategy failover = contracts::FailoverStrategy::restart,
                     std::uint32_t standbys = 0) {
    sched::Workload w;
    w.service = std::move(name);
    w.demand.cpu_millicores = millicores;
    w.demand.memory_bytes = mem_gib * kGiB;
    w.replicas = replicas;
    w.placement.replicas = replicas;
    w.failover = failover;
    w.standbys = standbys;
    return w;
}

int suite_swim(const Options& o) {
    int status = 0;
    for (std::uint32_t trial = 0; trial < o.trials; ++trial) {
        constexpr control::NodeId kNodes = 5;
        sched::Orchestrator orchestrator;
        for (control::NodeId id = 1; id <= kNodes; ++id) {
            sched::NodeSpec spec;
            spec.id = id;
            spec.capacity.cpu_millicores = 32'000;
            spec.capacity.memory_bytes = 128 * kGiB;
            orchestrator.add_node(spec);
        }
        orchestrator.deploy({
            work("postgres", 8000, 32, 1, contracts::FailoverStrategy::standby, 1),
            work("feature-store", 4000, 16, 2),
            work("gateway", 2000, 8, 3),
            work("cache", 2000, 16, 2),
            work("search", 6000, 24, 2, contracts::FailoverStrategy::standby, 1),
            work("workers", 3000, 8, 4),
        });
        std::map<control::NodeId, std::unique_ptr<control::SwimServer>> servers;
        for (control::NodeId id = 1; id <= kNodes; ++id) {
            control::SwimServerOptions options;
            options.swim.id = id;
            options.swim.protocol_period_ticks = 4;
            options.swim.ack_timeout_ticks = 1;
            options.swim.suspicion_multiplier = 2;
            options.swim.push_pull_periods = 5;
            options.swim.tombstone_ticks = 10'000;
            options.swim.seed = (o.seed + trial) * 31 + id;
            options.tick = 5ms;
            options.telemetry_every_ticks = 0;
            if (id > 1) {
                options.seeds = {control::Member{1, servers.at(1)->address()}};
            }
            control::SwimEventHandler handler;
            if (id == 1) {
                handler = orchestrator.swim_handler();
            }
            std::unique_ptr<control::SwimServer> server;
            if (control::SwimServer::start(options, nullptr, handler, server)) {
                std::fprintf(stderr, "swim start failed\n");
                return 1;
            }
            servers[id] = std::move(server);
        }
        const auto formed_deadline = Clock::now() + 15s;
        auto all_alive = [&] {
            for (const auto& [id, server] : servers) {
                const auto members = server->members();
                if (std::count_if(members.begin(), members.end(), [](const control::MemberInfo& m) {
                        return m.state == control::MemberState::alive;
                    }) != static_cast<long>(servers.size())) {
                    return false;
                }
            }
            return true;
        };
        while (!all_alive() && Clock::now() < formed_deadline) {
            std::this_thread::sleep_for(10ms);
        }
        std::this_thread::sleep_for(300ms);
        // Kill a node that hosts something (never the orchestrator's node 1).
        control::NodeId victim = 0;
        for (control::NodeId candidate = 2 + (o.seed + trial) % (kNodes - 1);
             victim == 0; candidate = candidate % kNodes + 1) {
            if (candidate == 1) {
                continue;
            }
            for (const auto& [key, at] : orchestrator.assignments()) {
                if (at == candidate) {
                    victim = candidate;
                }
            }
        }
        const auto killed_at = Clock::now();
        servers.at(victim)->stop();
        while (orchestrator.failovers().empty() && Clock::now() < killed_at + 10s) {
            std::this_thread::sleep_for(1ms);
        }
        const auto records = orchestrator.failovers();
        const bool ok = !records.empty() && records.back().node == victim;
        status = ok ? status : 2;
        Json j;
        j.str("suite", "swim").integer("trial", trial).integer("nodes", kNodes).integer("victim", victim).boolean(
            "recovered", ok);
        if (ok) {
            const sched::FailoverRecord& r = records.back();
            j.num("rto_ms", ms(r.committed_at - killed_at))
                .num("decision_us", std::chrono::duration<double, std::micro>(r.report.decision_time).count())
                .integer("displaced", r.report.displaced)
                .integer("lost", r.report.lost)
                .integer("violations", orchestrator.violations().size());
        }
        j.emit();
        for (auto& [id, server] : servers) {
            server->stop();
        }
    }
    return status;
}

void disable_power_throttling() {
#if defined(_WIN32)
    PROCESS_POWER_THROTTLING_STATE state{};
    state.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    state.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
    state.StateMask = 0;
    SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &state, sizeof(state));
#endif
}

}  // namespace

int main(int argc, char** argv) {
    disable_power_throttling();
    Options o;
    for (int i = 1; i + 1 < argc; i += 2) {
        const std::string key = argv[i];
        const std::string value = argv[i + 1];
        try {
            if (key == "--suite") o.suite = value;
            else if (key == "--nodes") o.nodes = static_cast<std::uint32_t>(std::stoul(value));
            else if (key == "--clients") o.clients = static_cast<std::uint32_t>(std::stoul(value));
            else if (key == "--seconds") o.seconds = std::stod(value);
            else if (key == "--payload") o.payload = static_cast<std::uint32_t>(std::stoul(value));
            else if (key == "--wal") o.wal = value;
            else if (key == "--trials") o.trials = static_cast<std::uint32_t>(std::stoul(value));
            else if (key == "--seed") o.seed = std::stoull(value);
            else if (key == "--workdir") o.workdir = value;
            else {
                std::fprintf(stderr, "unknown option %s\n", key.c_str());
                return 64;
            }
        } catch (const std::exception&) {
            std::fprintf(stderr, "bad value for %s: %s\n", key.c_str(), value.c_str());
            return 64;
        }
    }
    if ((argc - 1) % 2 != 0 || (o.wal != "disk" && o.wal != "memory") || o.nodes == 0 || o.nodes > 9 ||
        o.clients == 0 || o.seconds <= 0 || o.payload < 16 || o.trials == 0) {
        std::fprintf(stderr, "usage: blackbox_pov_bench --suite scaling|failover|swim [--nodes N] [--clients C] "
                             "[--seconds S] [--payload B] [--wal disk|memory] [--trials K] [--seed X] [--workdir D]\n");
        return 64;
    }
    try {
        if (o.suite == "scaling") {
            return suite_scaling(o);
        }
        if (o.suite == "failover") {
            return suite_failover(o);
        }
        if (o.suite == "swim") {
            return suite_swim(o);
        }
    } catch (const std::exception& e) {
        std::fprintf(stderr, "pov bench: %s\n", e.what());
        return 1;
    }
    std::fprintf(stderr, "unknown suite '%s'\n", o.suite.c_str());
    return 64;
}
