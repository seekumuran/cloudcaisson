#include "blackbox/chaos/sim.hpp"

#include "blackbox/control/raft.hpp"
#include "blackbox/control/raft_wal.hpp"
#include "blackbox/saga/engine.hpp"
#include "blackbox/saga/idempotency.hpp"

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace blackbox::chaos {
namespace {

using control::Index;
using control::LogEntry;
using control::Message;
using control::NodeId;
using control::RaftNode;
using control::Ready;
using control::Role;
using control::Term;

constexpr std::uint64_t kMsPerTick = 10;
constexpr std::size_t kMaxRecordedViolations = 64;
constexpr std::uint64_t kFnvOffset = 0xCBF2'9CE4'8422'2325u;
constexpr std::uint64_t kFnvPrime = 0x0000'0100'0000'01B3u;

// --- JSON lines ------------------------------------------------------------------------------

std::string escape(std::string_view text) {
    std::string out;
    out.reserve(text.size() + 2);
    out.push_back('"');
    for (const char c : text) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof buf, "\\u%04x", static_cast<unsigned>(static_cast<unsigned char>(c)));
                    out += buf;
                } else {
                    out.push_back(c);
                }
        }
    }
    out.push_back('"');
    return out;
}

class Json {
public:
    Json& num(std::string_view key, std::uint64_t v) { return raw(key, std::to_string(v)); }
    Json& snum(std::string_view key, std::int64_t v) { return raw(key, std::to_string(v)); }
    Json& str(std::string_view key, std::string_view v) { return raw(key, escape(v)); }
    Json& boolean(std::string_view key, bool v) { return raw(key, v ? "true" : "false"); }
    Json& raw(std::string_view key, std::string_view json) {
        text_ += text_.empty() ? "{" : ",";
        text_ += escape(key);
        text_ += ':';
        text_ += json;
        return *this;
    }
    [[nodiscard]] std::string done() const { return text_.empty() ? "{}" : text_ + "}"; }

private:
    std::string text_;
};

std::string hex64(std::uint64_t v) {
    char buf[17];
    std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(v));
    return buf;
}

std::string endpoint_json(std::uint64_t id) { return id == kWorker ? "\"worker\"" : std::to_string(id); }

std::vector<std::byte> bytes_of(std::string_view s) {
    const auto b = std::as_bytes(std::span(s.data(), s.size()));
    return {b.begin(), b.end()};
}

// --- The replicated bank -----------------------------------------------------------------------

struct Effect {
    std::string key;
    char kind{'F'};
    std::string account;
    std::int64_t delta{0};
};

struct KeyState {
    bool applied{false};  ///< The forward effect was applied.
    bool revoked{false};  ///< A revoke was decided (inverse applied, or the key fenced).
    bool fenced{false};   ///< Revoked before its forward effect: a late forward is refused.
};

struct Command {
    char kind{'F'};
    std::string key;
    std::string account;
    std::int64_t delta{0};

    [[nodiscard]] std::string encode() const {
        return std::string(1, kind) + "|" + key + "|" + account + "|" + std::to_string(delta);
    }
    static std::optional<Command> decode(std::span<const std::byte> data) {
        const std::string text(reinterpret_cast<const char*>(data.data()), data.size());
        const std::size_t a = text.find('|');
        const std::size_t b = a == std::string::npos ? a : text.find('|', a + 1);
        const std::size_t c = b == std::string::npos ? b : text.find('|', b + 1);
        if (c == std::string::npos || a != 1 || (text[0] != 'F' && text[0] != 'R')) {
            return std::nullopt;
        }
        Command cmd;
        cmd.kind = text[0];
        cmd.key = text.substr(a + 1, b - a - 1);
        cmd.account = text.substr(b + 1, c - b - 1);
        const std::string_view num(text.data() + c + 1, text.size() - c - 1);
        const auto r = std::from_chars(num.data(), num.data() + num.size(), cmd.delta);
        if (r.ec != std::errc{} || r.ptr != num.data() + num.size()) {
            return std::nullopt;
        }
        return cmd;
    }
};

class Bank {
public:
    Index applied{0};
    std::uint64_t hash{kFnvOffset};
    std::map<std::string, std::int64_t> balances;
    std::map<std::string, KeyState> keys;
    std::vector<Effect> ledger;

    void apply(const LogEntry& entry, bool non_idempotent) {
        mix(entry.index);
        mix(entry.term);
        mix(static_cast<std::uint64_t>(entry.type));
        for (const std::byte b : entry.data) {
            mix(static_cast<std::uint64_t>(b));
        }
        applied = entry.index;
        if (entry.type != control::EntryType::normal) {
            return;
        }
        const std::optional<Command> cmd = Command::decode(entry.data);
        if (!cmd) {
            return;
        }
        KeyState& st = keys[cmd->key];
        if (cmd->kind == 'F') {
            if (st.fenced || (st.applied && !non_idempotent)) {
                return;
            }
            st.applied = true;
        } else {
            if (st.revoked && !non_idempotent) {
                return;
            }
            st.revoked = true;
            if (!st.applied) {
                st.fenced = true;
                return;
            }
        }
        balances[cmd->account] += cmd->delta;
        ledger.push_back(Effect{cmd->key, cmd->kind, cmd->account, cmd->delta});
    }

    [[nodiscard]] bool done(char kind, const std::string& key) const {
        const auto it = keys.find(key);
        if (it == keys.end()) {
            return false;
        }
        return kind == 'F' ? (it->second.applied || it->second.fenced) : it->second.revoked;
    }

    [[nodiscard]] std::vector<std::byte> encode() const {
        std::vector<std::byte> out;
        const auto u64 = [&](std::uint64_t v) {
            for (int i = 0; i < 8; ++i) {
                out.push_back(static_cast<std::byte>((v >> (8 * i)) & 0xFFu));
            }
        };
        const auto str = [&](const std::string& s) {
            u64(s.size());
            for (const char c : s) {
                out.push_back(static_cast<std::byte>(c));
            }
        };
        u64(applied);
        u64(hash);
        u64(balances.size());
        for (const auto& [account, balance] : balances) {
            str(account);
            u64(static_cast<std::uint64_t>(balance));
        }
        u64(keys.size());
        for (const auto& [key, st] : keys) {
            str(key);
            out.push_back(static_cast<std::byte>((st.applied ? 1 : 0) | (st.revoked ? 2 : 0) | (st.fenced ? 4 : 0)));
        }
        u64(ledger.size());
        for (const Effect& e : ledger) {
            str(e.key);
            out.push_back(static_cast<std::byte>(e.kind));
            str(e.account);
            u64(static_cast<std::uint64_t>(e.delta));
        }
        return out;
    }

    static std::optional<Bank> decode(std::span<const std::byte> in) {
        std::size_t at = 0;
        bool ok = true;
        const auto u64 = [&]() -> std::uint64_t {
            if (in.size() - at < 8) {
                ok = false;
                return 0;
            }
            std::uint64_t v = 0;
            for (int i = 0; i < 8; ++i) {
                v |= static_cast<std::uint64_t>(in[at++]) << (8 * i);
            }
            return v;
        };
        const auto str = [&]() -> std::string {
            const std::uint64_t n = u64();
            if (!ok || in.size() - at < n) {
                ok = false;
                return {};
            }
            std::string s(reinterpret_cast<const char*>(in.data() + at), static_cast<std::size_t>(n));
            at += static_cast<std::size_t>(n);
            return s;
        };
        const auto byte = [&]() -> std::uint8_t {
            if (at >= in.size()) {
                ok = false;
                return 0;
            }
            return static_cast<std::uint8_t>(in[at++]);
        };
        Bank bank;
        bank.applied = u64();
        bank.hash = u64();
        for (std::uint64_t n = u64(); ok && n > 0; --n) {
            std::string account = str();
            bank.balances[account] = static_cast<std::int64_t>(u64());
        }
        for (std::uint64_t n = u64(); ok && n > 0; --n) {
            std::string key = str();
            const std::uint8_t f = byte();
            bank.keys[key] = KeyState{(f & 1) != 0, (f & 2) != 0, (f & 4) != 0};
        }
        for (std::uint64_t n = u64(); ok && n > 0; --n) {
            Effect e;
            e.key = str();
            e.kind = static_cast<char>(byte());
            e.account = str();
            e.delta = static_cast<std::int64_t>(u64());
            bank.ledger.push_back(std::move(e));
        }
        if (!ok || at != in.size()) {
            return std::nullopt;
        }
        return bank;
    }

private:
    void mix(std::uint64_t value) {
        for (int i = 0; i < 8; ++i) {
            hash ^= (value >> (8 * i)) & 0xFFu;
            hash *= kFnvPrime;
        }
    }
};

std::uint64_t entry_digest(const LogEntry& e) {
    std::uint64_t h = kFnvOffset;
    const auto mix = [&](std::uint64_t v) {
        for (int i = 0; i < 8; ++i) {
            h ^= (v >> (8 * i)) & 0xFFu;
            h *= kFnvPrime;
        }
    };
    mix(e.index);
    mix(e.term);
    mix(static_cast<std::uint64_t>(e.type));
    for (const std::byte b : e.data) {
        mix(static_cast<std::uint64_t>(b));
    }
    return h;
}

// --- Saga workload -------------------------------------------------------------------------------

struct PlannedSaga {
    std::string id;
    std::string from;
    std::string to;
    std::int64_t amount{0};
    bool reject{false};
    std::uint64_t start_at{0};
};

// --- The simulation ------------------------------------------------------------------------------

class Simulation {
public:
    explicit Simulation(const ChaosPlan& plan) : plan_(plan), net_rng_(plan.seed ^ 0x6E65'7477'6F72'6B21u) {
        Rng seeds(plan.seed);
        for (NodeId id = 1; id <= plan.nodes; ++id) {
            ids_.push_back(id);
        }
        for (const NodeId id : ids_) {
            Host& h = hosts_[id];
            h.id = id;
            h.config.id = id;
            h.config.voters = ids_;
            h.config.election_ticks = plan.election_ticks;
            h.config.heartbeat_ticks = plan.heartbeat_ticks;
            h.config.pre_vote = plan.pre_vote;
            h.config.seed = seeds.next() | 1u;  // 0 would mean std::random_device
            h.disk = std::make_unique<SimDisk>(seeds.next());
            h.fp = std::make_unique<FailPointSet>(seeds.next());
            h.disk->set_faults(disk_faults(plan.disk.faults));
        }
        worker_.disk = std::make_unique<SimDisk>(seeds.next());
        worker_.fp = std::make_unique<FailPointSet>(seeds.next());
        worker_.disk->set_faults(plan.disk.faults);
        drop_ppm_ = plan.network.drop_ppm;
        duplicate_ppm_ = plan.network.duplicate_ppm;
        min_delay_ = plan.network.min_delay;
        max_delay_ = plan.network.max_delay;

        Rng workload(plan.seed ^ 0x7361'6761'7321'2121u);
        for (std::uint32_t i = 0; i < plan.sagas.count; ++i) {
            PlannedSaga s;
            s.id = "s" + std::to_string(i);
            const std::uint64_t from = workload.below(plan.sagas.accounts);
            std::uint64_t to = workload.below(plan.sagas.accounts - 1);
            if (to >= from) {
                ++to;
            }
            s.from = "a" + std::to_string(from);
            s.to = "a" + std::to_string(to);
            s.amount = static_cast<std::int64_t>(workload.between(1, 100));
            s.reject = workload.chance(plan.sagas.fail_ppm);
            s.start_at = plan.sagas.first_start + static_cast<std::uint64_t>(i) * plan.sagas.start_every;
            planned_.push_back(std::move(s));
        }
        for (std::uint32_t a = 0; a < plan.sagas.accounts && plan.sagas.count > 0; ++a) {
            initial_balances_["a" + std::to_string(a)] = plan.sagas.initial_balance;
        }
        register_saga();
    }

    ChaosResult run() {
        trace(Json().str("ev", "plan").num("seed", plan_.seed).num("nodes", plan_.nodes).num("ticks", plan_.ticks)
                  .num("sagas", plan_.sagas.count));
        for (const NodeId id : ids_) {
            Host& h = hosts_[id];
            with_scope(h.fp.get(), [&] { start_node(h, /*fresh=*/true); });
        }
        start_worker();

        std::size_t next_fault = 0;
        for (now_ = 0; now_ < plan_.ticks; ++now_) {
            while (next_fault < plan_.faults.size() && plan_.faults[next_fault].at <= now_) {
                apply_fault(plan_.faults[next_fault++]);
            }
            tick();
        }
        settle();
        finish();
        return std::move(result_);
    }

private:
    struct Host {
        NodeId id{0};
        control::RaftConfig config;
        std::unique_ptr<SimDisk> disk;
        std::unique_ptr<FailPointSet> fp;
        std::unique_ptr<control::RaftWal> wal;
        std::unique_ptr<RaftNode> raft;
        Bank bank;
        bool up{false};
        bool auto_restart{false};
        std::uint64_t restart_at{0};
        bool leading{false};
    };

    struct Worker {
        std::unique_ptr<SimDisk> disk;
        std::unique_ptr<FailPointSet> fp;
        std::unique_ptr<saga::SagaEngine> engine;
        bool up{false};
        bool auto_restart{false};
        std::uint64_t restart_at{0};
        std::map<std::string, saga::SagaStatus> status;  // last traced status per saga
    };

    // --- helpers ---------------------------------------------------------------------------

    template <typename F>
    static void with_scope(FailPointSet* set, F&& f) {
        const FailPointScope scope(set);
        f();
    }

    [[nodiscard]] SimDiskFaults disk_faults(SimDiskFaults f) const {
        f.lying_fsync = plan_.has(Bug::lying_fsync);
        return f;
    }

    void trace(const Json& j) { result_.trace.push_back(j.done()); }
    [[nodiscard]] Json event(std::string_view name) const {
        Json j;
        j.num("t", now_).str("ev", name);
        return j;
    }

    void violation(std::string code, std::string detail) {
        trace(event("violation").str("code", code).str("detail", detail));
        if (result_.violations.size() < kMaxRecordedViolations) {
            result_.violations.push_back(ChaosViolation{std::move(code), std::move(detail), now_});
        }
        ++result_.violation_count;
    }

    [[nodiscard]] bool connected(std::uint64_t a, std::uint64_t b) const {
        if (a == b) {
            return true;
        }
        if (isolated_.contains(a) || isolated_.contains(b) || cut_.contains({a, b})) {
            return false;
        }
        if (group_of_.empty()) {
            return true;
        }
        const auto ga = group_of_.find(a);
        const auto gb = group_of_.find(b);
        return ga != group_of_.end() && gb != group_of_.end() && ga->second == gb->second;
    }

    // --- faults ----------------------------------------------------------------------------

    void apply_fault(const FaultEvent& f) {
        Json j = event("fault").str("kind", to_string(f.kind));
        switch (f.kind) {
            case FaultKind::partition: {
                group_of_.clear();
                std::string groups = "[";
                for (std::size_t g = 0; g < f.groups.size(); ++g) {
                    groups += g == 0 ? "[" : ",[";
                    for (std::size_t i = 0; i < f.groups[g].size(); ++i) {
                        group_of_[f.groups[g][i]] = static_cast<int>(g);
                        groups += (i == 0 ? "" : ",") + endpoint_json(f.groups[g][i]);
                    }
                    groups += "]";
                }
                j.raw("groups", groups + "]");
                break;
            }
            case FaultKind::heal:
                group_of_.clear();
                cut_.clear();
                isolated_.clear();
                break;
            case FaultKind::link_down:
                cut_.insert({f.from, f.to});
                j.raw("from", endpoint_json(f.from)).raw("to", endpoint_json(f.to));
                break;
            case FaultKind::link_up:
                cut_.erase({f.from, f.to});
                j.raw("from", endpoint_json(f.from)).raw("to", endpoint_json(f.to));
                break;
            case FaultKind::isolate:
                isolated_.insert(f.node);
                j.raw("node", endpoint_json(f.node));
                break;
            case FaultKind::crash:
            case FaultKind::crash_leader: {
                const std::uint64_t node = f.kind == FaultKind::crash ? f.node : current_leader();
                j.raw("node", endpoint_json(node)).num("restart_after", f.restart_after);
                trace(j);
                const bool again = f.restart_after != 0;
                if (node == kWorker) {
                    crash_worker("planned", again);
                    if (again) {
                        worker_.restart_at = now_ + f.restart_after;
                    }
                } else {
                    crash_node(hosts_[node], "planned", again);
                    if (again) {
                        hosts_[node].restart_at = now_ + f.restart_after;
                    }
                }
                return;
            }
            case FaultKind::partition_leader: {
                const std::uint64_t leader = current_leader();
                const std::size_t side = f.minority != 0 ? f.minority : (ids_.size() - 1) / 2;
                std::vector<std::uint64_t> minority{leader};
                std::vector<std::uint64_t> majority;
                for (const NodeId id : ids_) {
                    if (id != leader) {
                        (minority.size() < side ? minority : majority).push_back(id);
                    }
                }
                (f.worker_with_leader ? minority : majority).push_back(kWorker);
                group_of_.clear();
                std::string groups = "[";
                for (const auto* group : {&minority, &majority}) {
                    groups += group == &minority ? "[" : ",[";
                    for (std::size_t i = 0; i < group->size(); ++i) {
                        group_of_[(*group)[i]] = group == &minority ? 0 : 1;
                        groups += (i == 0 ? "" : ",") + endpoint_json((*group)[i]);
                    }
                    groups += "]";
                }
                j.num("leader", leader).raw("groups", groups + "]");
                break;
            }
            case FaultKind::restart:
                j.raw("node", endpoint_json(f.node));
                trace(j);
                if (f.node == kWorker) {
                    if (!worker_.up) {
                        start_worker();
                    }
                } else if (Host& h = hosts_[f.node]; !h.up) {
                    with_scope(h.fp.get(), [&] { start_node(h, false); });
                }
                return;
            case FaultKind::failpoint:
                fail_points(f.node).arm(f.point, f.spec);
                j.raw("node", endpoint_json(f.node)).str("point", f.point).str("action", to_string(f.spec.action))
                    .num("skip", f.spec.skip).num("times", f.spec.times).num("probability_ppm", f.spec.probability_ppm);
                break;
            case FaultKind::clear_failpoints:
                fail_points(f.node).clear();
                j.raw("node", endpoint_json(f.node));
                break;
            case FaultKind::disk:
                if (f.node == kWorker) {
                    worker_.disk->set_faults(f.disk);
                } else {
                    hosts_[f.node].disk->set_faults(disk_faults(f.disk));
                }
                j.raw("node", endpoint_json(f.node)).num("write_error_ppm", f.disk.write_error_ppm)
                    .num("sync_error_ppm", f.disk.sync_error_ppm).num("torn_write_ppm", f.disk.torn_write_ppm);
                break;
            case FaultKind::network:
                drop_ppm_ = f.drop_ppm;
                duplicate_ppm_ = f.duplicate_ppm;
                j.num("drop_ppm", f.drop_ppm).num("duplicate_ppm", f.duplicate_ppm);
                break;
        }
        trace(j);
    }

    /// The node that leads the highest term now; the lowest live id if none does (or 1).
    [[nodiscard]] NodeId current_leader() const {
        NodeId best = 0;
        Term best_term = 0;
        for (const NodeId id : ids_) {
            const Host& h = hosts_.at(id);
            if (h.up && h.raft->role() == Role::leader && (best == 0 || h.raft->term() > best_term)) {
                best = id;
                best_term = h.raft->term();
            }
        }
        if (best != 0) {
            return best;
        }
        for (const NodeId id : ids_) {
            if (hosts_.at(id).up) {
                return id;
            }
        }
        return ids_.front();
    }

    FailPointSet& fail_points(std::uint64_t node) { return node == kWorker ? *worker_.fp : *hosts_[node].fp; }

    // --- raft node lifecycle ---------------------------------------------------------------

    void start_node(Host& h, bool fresh) {
        control::PersistentState recovered;
        std::unique_ptr<control::RaftWal> wal;
        control::RaftWalOptions wal_options;
        wal_options.rewrite_bytes = 48u << 10;  // small, so rewrites (and their crash windows) happen
        try {
            if (std::error_code ec = control::RaftWal::open(*h.disk, wal_options, wal, recovered)) {
                fail_stop(h, "wal_open:" + ec.message());
                return;
            }
        } catch (const SimulatedCrash& crash) {
            fail_stop(h, "failpoint:" + crash.point);
            return;
        }
        if (plan_.has(Bug::forget_vote)) {
            recovered.hard_state.voted_for = control::kNoNode;
        }
        std::unique_ptr<RaftNode> raft;
        const std::error_code ec = fresh && recovered.entries.empty() && !recovered.snapshot &&
                                           recovered.hard_state == control::HardState{}
                                       ? RaftNode::create(h.config, raft)
                                       : RaftNode::restart(h.config, recovered, raft);
        if (ec) {
            violation("protocol_error", "node " + std::to_string(h.id) + " cannot restart: " + ec.message());
            fail_stop(h, "restart_failed");
            return;
        }
        h.wal = std::move(wal);
        h.raft = std::move(raft);
        h.bank = Bank{};
        if (recovered.snapshot) {
            if (std::optional<Bank> b = Bank::decode(recovered.snapshot->data)) {
                h.bank = std::move(*b);
            } else {
                violation("protocol_error", "node " + std::to_string(h.id) + " has an undecodable snapshot");
            }
        }
        h.up = true;
        h.auto_restart = false;
        h.leading = false;
        if (!fresh) {
            ++result_.stats.restarts;
            trace(event("restart").num("node", h.id).num("term", recovered.hard_state.term)
                      .num("commit", recovered.hard_state.commit).num("entries", recovered.entries.size()));
        }
    }

    /// A process dies: memory gone, disk reverts to what is durable.
    void crash_node(Host& h, std::string_view reason, bool auto_restart) {
        if (!h.up) {
            if (!auto_restart) {
                h.auto_restart = false;  // a planned crash of a down node keeps it down
            }
            return;
        }
        if (h.leading) {
            trace(event("stepdown").num("node", h.id).num("term", h.raft->term()).str("why", "crash"));
        }
        h.raft.reset();
        h.wal.reset();
        h.bank = Bank{};
        h.up = false;
        h.leading = false;
        h.auto_restart = auto_restart;
        h.restart_at = now_ + plan_.restart_delay;
        h.disk->power_loss(plan_.disk.torn_power_loss ? PowerLoss::torn : PowerLoss::clean);
        ++result_.stats.node_crashes;
        trace(event("crash").num("node", h.id).str("reason", reason).boolean("auto_restart", auto_restart));
    }

    /// Crash after an I/O error or an injected fault: the process restarts by itself.
    void fail_stop(Host& h, const std::string& reason) {
        if (h.up) {
            crash_node(h, reason, true);
            return;
        }
        h.auto_restart = true;
        h.restart_at = now_ + plan_.restart_delay;
        h.disk->power_loss(plan_.disk.torn_power_loss ? PowerLoss::torn : PowerLoss::clean);
        trace(event("restart_failed").num("node", h.id).str("reason", reason));
    }

    // --- the host loop: persist, send, apply -----------------------------------------------

    void process(Host& h) {
        with_scope(h.fp.get(), [&] {
            try {
                process_inner(h);
            } catch (const SimulatedCrash& crash) {
                crash_node(h, "failpoint:" + crash.point, true);
            }
        });
    }

    void process_inner(Host& h) {
        while (h.up && h.raft->has_ready()) {
            Ready ready = h.raft->take_ready();
            if (plan_.has(Bug::send_before_persist)) {
                send(ready.messages);
            }
            if (ready.hard_state || ready.snapshot || !ready.entries.empty()) {
                if (std::error_code ec = h.wal->save(ready)) {
                    crash_node(h, "io_error:" + ec.message(), true);
                    return;
                }
            }
            if (fail_point("raft.host.before_send")) {
                crash_node(h, "injected:raft.host.before_send", true);
                return;
            }
            if (!plan_.has(Bug::send_before_persist)) {
                send(ready.messages);
            }
            if (fail_point("raft.host.before_apply")) {
                crash_node(h, "injected:raft.host.before_apply", true);
                return;
            }
            if (ready.snapshot) {
                std::optional<Bank> b = Bank::decode(ready.snapshot->data);
                if (!b) {
                    violation("protocol_error", "node " + std::to_string(h.id) + " received an undecodable snapshot");
                } else {
                    h.bank = std::move(*b);
                    trace(event("restore").num("node", h.id).num("index", h.bank.applied).str("hash", hex64(h.bank.hash)));
                    record_applied(h.id, h.bank.applied, h.bank.hash);
                }
            }
            for (const LogEntry& entry : ready.committed_entries) {
                if (entry.index != h.bank.applied + 1) {
                    violation("state_machine_safety", "node " + std::to_string(h.id) + " applied index " +
                                                          std::to_string(entry.index) + " after " +
                                                          std::to_string(h.bank.applied));
                }
                h.bank.apply(entry, plan_.has(Bug::non_idempotent_apply));
                if (const auto cmd = Command::decode(entry.data); entry.type == control::EntryType::normal && cmd &&
                                                                  cmd->kind == 'F' && h.bank.keys[cmd->key].fenced &&
                                                                  fenced_traced_.insert(cmd->key).second) {
                    ++result_.stats.late_forwards_fenced;
                    trace(event("fenced").num("node", h.id).num("index", entry.index).str("key", cmd->key));
                }
                trace(event("apply").num("node", h.id).num("index", entry.index).num("term", entry.term)
                          .str("hash", hex64(h.bank.hash)));
                record_applied(h.id, entry.index, h.bank.hash);
                const auto [it, inserted] = committed_.try_emplace(entry.index, entry_digest(entry));
                if (!inserted && it->second != entry_digest(entry)) {
                    violation("state_machine_safety",
                              "two different entries applied at index " + std::to_string(entry.index));
                }
            }
            observe_role(h);
        }
        if (h.up) {
            observe_role(h);  // a step-down by check-quorum need not produce a Ready
        }
        maybe_compact(h);
    }

    void record_applied(NodeId id, Index index, std::uint64_t hash) {
        if (index == 0) {
            return;
        }
        max_applied_ = std::max(max_applied_, index);
        const auto [it, inserted] = applied_hash_.try_emplace(index, hash);
        if (!inserted && it->second != hash) {
            violation("state_machine_safety",
                      "node " + std::to_string(id) + " state after index " + std::to_string(index) + " is " +
                          hex64(hash) + ", others had " + hex64(it->second));
        }
    }

    void observe_role(Host& h) {
        const bool leading = h.raft->role() == Role::leader;
        if (leading == h.leading) {
            return;
        }
        h.leading = leading;
        const Term term = h.raft->term();
        if (!leading) {
            ++result_.stats.leader_stepdowns;
            trace(event("stepdown").num("node", h.id).num("term", term).str("why", "role"));
            return;
        }
        {
            // By Log Matching, the term of the leader's entry at the highest index applied anywhere
            // identifies its whole prefix: the trace carries it so python/chaos can re-check
            // Leader Completeness (0: that index is compacted into the leader's snapshot).
            std::vector<LogEntry> at;
            const Term term_at_applied =
                max_applied_ != 0 && !h.raft->entries(max_applied_, max_applied_ + 1, at) && !at.empty()
                    ? at.front().term
                    : 0;
            trace(event("leader").num("node", h.id).num("term", term).num("last_index", h.raft->status().last_index)
                      .num("applied_index", max_applied_).num("term_at_applied", term_at_applied));
        }
        const auto [it, inserted] = leader_of_term_.try_emplace(term, h.id);
        if (inserted) {
            ++result_.stats.leaders_elected;
        } else if (it->second != h.id) {
            violation("election_safety", "nodes " + std::to_string(it->second) + " and " + std::to_string(h.id) +
                                             " both led term " + std::to_string(term));
        }
        // Leader Completeness: every entry applied anywhere is in the new leader's log.
        const control::RaftStatus st = h.raft->status();
        if (st.last_index < max_applied_) {
            violation("leader_completeness", "leader " + std::to_string(h.id) + " of term " + std::to_string(term) +
                                                 " ends at " + std::to_string(st.last_index) + " but index " +
                                                 std::to_string(max_applied_) + " was applied");
        }
        for (const auto& [index, digest] : committed_) {
            if (index <= st.snapshot_index || index > st.last_index) {
                continue;
            }
            std::vector<LogEntry> mine;
            if (h.raft->entries(index, index + 1, mine) || mine.empty() || entry_digest(mine.front()) != digest) {
                violation("leader_completeness", "leader " + std::to_string(h.id) + " of term " +
                                                     std::to_string(term) + " has a different entry at " +
                                                     std::to_string(index));
                break;
            }
        }
    }

    void maybe_compact(Host& h) {
        if (!h.up || plan_.compact_every == 0) {
            return;
        }
        const control::RaftStatus st = h.raft->status();
        if (h.bank.applied < st.snapshot_index + plan_.compact_every || st.applied < h.bank.applied) {
            return;
        }
        control::Snapshot snapshot;
        if (h.raft->compact(h.bank.applied, h.bank.encode(), &snapshot)) {
            return;
        }
        ++result_.stats.compactions;
        if (std::error_code ec = h.wal->save_snapshot(snapshot)) {
            crash_node(h, "io_error:" + ec.message(), true);
        }
    }

    // --- network ---------------------------------------------------------------------------

    void send(std::vector<Message>& messages) {
        for (Message& m : messages) {
            ++result_.stats.messages_sent;
            enqueue(std::move(m));
        }
        messages.clear();
    }

    void enqueue(Message m) {
        const std::uint64_t delay = net_rng_.between(min_delay_, max_delay_);
        in_flight_.emplace(std::pair{now_ + delay, seq_++}, std::move(m));
    }

    void deliver() {
        while (!in_flight_.empty() && in_flight_.begin()->first.first <= now_) {
            Message m = std::move(in_flight_.begin()->second);
            in_flight_.erase(in_flight_.begin());
            if (net_rng_.chance(drop_ppm_)) {
                ++result_.stats.messages_dropped;
                continue;
            }
            if (net_rng_.chance(duplicate_ppm_)) {
                ++result_.stats.messages_duplicated;
                enqueue(m);  // a second copy, later: duplicates also reorder
            }
            Host& to = hosts_[m.to];
            if (!to.up || !connected(m.from, m.to)) {
                ++result_.stats.messages_blocked;
                continue;
            }
            if (m.type == control::MessageType::install_snapshot) {
                ++result_.stats.snapshots_sent;
            }
            ++result_.stats.messages_delivered;
            const std::error_code ec = to.raft->step(m);
            if (ec) {
                violation("protocol_error", "node " + std::to_string(m.to) + " rejected " + to_string(m.type) +
                                                " from " + std::to_string(m.from) + ": " + ec.message());
            }
            process(to);
        }
    }

    // --- one tick --------------------------------------------------------------------------

    void tick() {
        for (const NodeId id : ids_) {
            Host& h = hosts_[id];
            if (!h.up && h.auto_restart && now_ >= h.restart_at) {
                with_scope(h.fp.get(), [&] { start_node(h, false); });
            }
        }
        if (!worker_.up && worker_.auto_restart && now_ >= worker_.restart_at) {
            start_worker();
        }
        for (const NodeId id : ids_) {
            Host& h = hosts_[id];
            if (h.up) {
                h.raft->tick();
                process(h);
            }
        }
        deliver();
        deliver_requests();
        drive_worker();
        for (const NodeId id : ids_) {
            if (Host& h = hosts_[id]; h.up && h.raft->has_ready()) {
                process(h);  // proposals made by the worker this tick
            }
        }
        observe_split_brain();
        ++result_.stats.ticks;
    }

    void observe_split_brain() {
        std::uint64_t leaders = 0;
        std::string who;
        for (const NodeId id : ids_) {
            const Host& h = hosts_.at(id);
            if (h.up && h.raft->role() == Role::leader) {
                ++leaders;
                who += (who.empty() ? "" : ",") + std::to_string(id) + "@" + std::to_string(h.raft->term());
            }
        }
        result_.stats.max_concurrent_leaders = std::max(result_.stats.max_concurrent_leaders, leaders);
        if (leaders > 1) {
            ++result_.stats.split_brain_ticks;
            if (!split_brain_) {
                trace(event("split_brain").num("leaders", leaders).str("who", who));
            }
        }
        split_brain_ = leaders > 1;
    }

    // --- the saga worker -------------------------------------------------------------------

    void register_saga() {
        // Compensations retry forever (they must finish); forward steps give up after a bounded
        // budget, like a real deadline, and are compensated with compensate_on_failure -- while
        // their last request may still be in flight and commit later. The bank's fence makes that
        // late forward a no-op.
        const auto policy = saga::RetryPolicy{40, 2 * kMsPerTick, 2.0, 16 * kMsPerTick, 0.0};
        const auto forever = saga::RetryPolicy{1'000'000, 2 * kMsPerTick, 2.0, 16 * kMsPerTick, 0.0};
        saga::SagaDefinition def;
        def.name = "transfer";
        const auto step = [&](std::string name, char sign) {
            saga::SagaStep s;
            s.name = std::move(name);
            const std::string account_key = sign == '-' ? "from" : "to";
            s.action = [this, account_key, sign](const saga::StepContext& ctx) {
                return submit(ctx, 'F', account_key, sign == '-' ? -1 : 1);
            };
            s.compensation = [this, account_key, sign](const saga::StepContext& ctx) {
                return submit(ctx, 'R', account_key, sign == '-' ? 1 : -1);
            };
            s.retry = policy;
            s.compensation_retry = forever;
            s.compensate_on_failure = true;  // an abandoned forward may still commit later: fence it
            s.max_interruptions = 1'000;
            return s;
        };
        def.steps.push_back(step("debit", '-'));
        def.steps.push_back(step("credit", '+'));
        saga::SagaStep confirm;
        confirm.name = "confirm";
        confirm.action = [](const saga::StepContext& ctx) {
            const auto it = ctx.data.find("reject");
            return it != ctx.data.end() && it->second == "1" ? saga::StepOutcome::fatal("rejected by confirm")
                                                             : saga::StepOutcome::ok();
        };
        confirm.retry = forever;
        confirm.max_interruptions = 1'000;
        def.steps.push_back(std::move(confirm));
        static_cast<void>(registry_.add(std::move(def)));
    }

    /// One at-least-once attempt of an effect: done if a reachable node already applied it,
    /// otherwise propose it to a reachable leader and retry.
    saga::StepOutcome submit(const saga::StepContext& ctx, char kind, const std::string& account_key,
                             std::int64_t sign) {
        ++result_.stats.saga_attempts;
        const std::string key = std::string(ctx.saga_id) + "/" + std::string(ctx.step);
        const auto acct = ctx.data.find(account_key);
        const auto amount = ctx.data.find("amount");
        if (acct == ctx.data.end() || amount == ctx.data.end()) {
            return saga::StepOutcome::fatal("malformed saga data");
        }
        std::int64_t value = 0;
        static_cast<void>(std::from_chars(amount->second.data(), amount->second.data() + amount->second.size(), value));
        for (const NodeId id : ids_) {
            const Host& h = hosts_.at(id);
            if (!h.up || !connected(kWorker, id) || !connected(id, kWorker) || net_rng_.chance(drop_ppm_)) {
                continue;
            }
            if (h.bank.done(kind, key)) {
                return saga::StepOutcome::ok();
            }
        }
        Host* leader = nullptr;
        for (const NodeId id : ids_) {
            Host& h = hosts_[id];
            if (h.up && h.raft->role() == Role::leader && connected(kWorker, id) &&
                (leader == nullptr || h.raft->term() > leader->raft->term())) {
                leader = &h;
            }
        }
        if (leader == nullptr) {
            return saga::StepOutcome::retryable("no reachable leader");
        }
        // The request travels the network like any message: delayed, possibly dropped or
        // duplicated, and checked against partitions on arrival -- so it may land long after
        // this attempt (or the whole step) was given up.
        const Command cmd{kind, key, acct->second, sign * value};
        enqueue_request(leader->id, cmd.encode());
        return saga::StepOutcome::retryable("pending");
    }

    void enqueue_request(NodeId to, std::string command) {
        const std::uint64_t delay = net_rng_.between(min_delay_, max_delay_);
        requests_.emplace(std::pair{now_ + delay, seq_++}, ClientRequest{to, std::move(command)});
    }

    void deliver_requests() {
        while (!requests_.empty() && requests_.begin()->first.first <= now_) {
            ClientRequest r = std::move(requests_.begin()->second);
            requests_.erase(requests_.begin());
            if (net_rng_.chance(drop_ppm_)) {
                ++result_.stats.messages_dropped;
                continue;
            }
            if (net_rng_.chance(duplicate_ppm_)) {
                ++result_.stats.messages_duplicated;
                enqueue_request(r.to, r.command);
            }
            Host& h = hosts_[r.to];
            if (!h.up || !connected(kWorker, r.to) || h.raft->role() != Role::leader) {
                ++result_.stats.messages_blocked;
                continue;  // lost, or no longer the leader: the worker will retry
            }
            if (!h.raft->propose(bytes_of(r.command))) {
                ++result_.stats.proposals;
            }
        }
    }

    saga::SagaEngineOptions engine_options() {
        saga::SagaEngineOptions options;
        options.key_secret = bytes_of("bb-chaos worker secret");
        options.log.checkpoint_bytes = 32u << 10;  // small, so checkpoints (and their crash windows) happen
        options.on_event = [this](const saga::SagaEvent&, const saga::SagaInstance& instance) {
            const auto it = worker_.status.find(instance.id);
            if (it != worker_.status.end() && it->second == instance.status) {
                return;
            }
            worker_.status[instance.id] = instance.status;
            Json j = event("saga");
            j.str("id", instance.id).str("status", saga::to_string(instance.status));
            if (instance.status == saga::SagaStatus::compensating || instance.status == saga::SagaStatus::stuck) {
                j.str("failure", instance.failure);
            }
            trace(j);
        };
        return options;
    }

    void start_worker() {
        const FailPointScope scope(worker_.fp.get());
        clock_.set(now_ * kMsPerTick);
        std::unique_ptr<saga::SagaEngine> engine;
        try {
            if (std::error_code ec = saga::SagaEngine::open(*worker_.disk, registry_, clock_, engine_options(), engine)) {
                worker_fail_stop("open:" + ec.message());
                return;
            }
        } catch (const SimulatedCrash& crash) {
            worker_fail_stop("failpoint:" + crash.point);
            return;
        }
        const bool restart = worker_started_;
        worker_started_ = true;
        worker_.engine = std::move(engine);
        worker_.up = true;
        worker_.auto_restart = false;
        for (const auto& [id, instance] : worker_.engine->sagas()) {
            worker_.status[id] = instance.status;
        }
        if (restart) {
            ++result_.stats.restarts;
            trace(event("restart").str("node", "worker").num("sagas", worker_.engine->sagas().size()));
        }
    }

    void crash_worker(std::string_view reason, bool auto_restart) {
        if (!worker_.up) {
            if (!auto_restart) {
                worker_.auto_restart = false;
            }
            return;
        }
        worker_.engine.reset();
        worker_.up = false;
        worker_.auto_restart = auto_restart;
        worker_.restart_at = now_ + plan_.restart_delay;
        worker_.disk->power_loss(plan_.disk.torn_power_loss ? PowerLoss::torn : PowerLoss::clean);
        ++result_.stats.worker_crashes;
        trace(event("crash").str("node", "worker").str("reason", reason).boolean("auto_restart", auto_restart));
    }

    void worker_fail_stop(const std::string& reason) {
        if (worker_.up) {
            crash_worker(reason, true);
            return;
        }
        worker_.auto_restart = true;
        worker_.restart_at = now_ + plan_.restart_delay;
        worker_.disk->power_loss(plan_.disk.torn_power_loss ? PowerLoss::torn : PowerLoss::clean);
        trace(event("restart_failed").str("node", "worker").str("reason", reason));
    }

    void drive_worker() {
        if (!worker_.up) {
            return;
        }
        clock_.set(now_ * kMsPerTick);
        const FailPointScope scope(worker_.fp.get());
        try {
            for (const PlannedSaga& s : planned_) {
                if (s.start_at > now_ || worker_.engine->find(s.id) != nullptr) {
                    continue;
                }
                saga::SagaData input{{"from", s.from},
                                     {"to", s.to},
                                     {"amount", std::to_string(s.amount)},
                                     {"reject", s.reject ? "1" : "0"}};
                if (std::error_code ec = worker_.engine->start(s.id, "transfer", std::move(input))) {
                    crash_worker("start:" + ec.message(), true);
                    return;
                }
            }
            if (std::error_code ec = worker_.engine->poll()) {
                crash_worker("poll:" + ec.message(), true);
            }
        } catch (const SimulatedCrash& crash) {
            crash_worker("failpoint:" + crash.point, true);
        }
    }

    // --- settle and verdict ----------------------------------------------------------------

    [[nodiscard]] bool quiescent() const {
        if (!worker_.up) {
            return false;
        }
        for (const PlannedSaga& s : planned_) {
            const saga::SagaInstance* inst = worker_.engine->find(s.id);
            if (inst == nullptr || !saga::is_terminal(inst->status)) {
                return false;
            }
        }
        const Host* leader = nullptr;
        for (const NodeId id : ids_) {
            const Host& h = hosts_.at(id);
            if (!h.up) {
                return false;
            }
            if (h.raft->role() == Role::leader) {
                leader = &h;
            }
        }
        if (leader == nullptr) {
            return false;
        }
        const control::RaftStatus ls = leader->raft->status();
        if (ls.commit != ls.last_index) {
            return false;
        }
        for (const NodeId id : ids_) {
            const Host& h = hosts_.at(id);
            if (h.bank.applied != ls.commit || h.raft->leader() != leader->id) {
                return false;
            }
        }
        return true;
    }

    void settle() {
        trace(event("settle"));
        group_of_.clear();
        cut_.clear();
        isolated_.clear();
        drop_ppm_ = 0;
        duplicate_ppm_ = 0;
        min_delay_ = 1;  // a healed network is a healthy one: round trips well inside a timeout
        max_delay_ = 1;
        for (const NodeId id : ids_) {
            Host& h = hosts_[id];
            h.fp->clear();
            h.disk->set_faults(disk_faults(SimDiskFaults{}));
            if (!h.up) {
                with_scope(h.fp.get(), [&] { start_node(h, false); });
            }
        }
        worker_.fp->clear();
        worker_.disk->set_faults(SimDiskFaults{});
        if (!worker_.up) {
            start_worker();
        }
        const std::uint64_t begin = now_;
        for (; now_ < begin + plan_.settle_ticks; ++now_) {
            if (quiescent()) {
                result_.stats.settled = true;
                break;
            }
            tick();
        }
        result_.stats.settle_ticks = now_ - begin;
        if (!result_.stats.settled) {
            std::string open;
            if (worker_.up) {
                for (const PlannedSaga& s : planned_) {
                    const saga::SagaInstance* inst = worker_.engine->find(s.id);
                    if (inst == nullptr || !saga::is_terminal(inst->status)) {
                        open += (open.empty() ? "" : ",") + s.id + ":" +
                                (inst == nullptr ? std::string("unstarted") : std::string(saga::to_string(inst->status)));
                    }
                }
            }
            violation("liveness", "no quiescence after " + std::to_string(plan_.settle_ticks) +
                                      " settle ticks; open sagas: [" + open + "]");
        }
    }

    void finish() {
        // Gather stats from the devices and fail points.
        for (const NodeId id : ids_) {
            const Host& h = hosts_.at(id);
            add_disk_stats(h.disk->stats());
            result_.stats.failpoints_fired += h.fp->fired();
            result_.stats.commit_index = std::max(result_.stats.commit_index, h.up ? h.raft->status().commit : 0);
        }
        add_disk_stats(worker_.disk->stats());
        result_.stats.failpoints_fired += worker_.fp->fired();
        for (const NodeId id : ids_) {
            for (const FailPointFiring& f : hosts_.at(id).fp->firings()) {
                trace(Json().str("ev", "failpoint_fired").num("node", id).str("point", f.point)
                          .str("action", to_string(f.action)).num("hit", f.hit));
            }
        }
        for (const FailPointFiring& f : worker_.fp->firings()) {
            trace(Json().str("ev", "failpoint_fired").str("node", "worker").str("point", f.point)
                      .str("action", to_string(f.action)).num("hit", f.hit));
        }

        // Per-node final state, convergence and durability.
        const Bank* reference = nullptr;
        for (const NodeId id : ids_) {
            const Host& h = hosts_.at(id);
            if (!h.up) {
                continue;
            }
            std::string balances = "{";
            for (const auto& [account, balance] : h.bank.balances) {
                balances += (balances.size() == 1 ? "" : ",") + escape(account) + ":" + std::to_string(balance);
            }
            trace(Json().str("ev", "final").num("node", id).num("applied", h.bank.applied)
                      .num("commit", h.raft->status().commit).num("term", h.raft->term())
                      .str("hash", hex64(h.bank.hash)).raw("balances", balances + "}").num("ledger", h.bank.ledger.size()));
            if (reference == nullptr) {
                reference = &h.bank;
            } else if (h.bank.hash != reference->hash || h.bank.applied != reference->applied) {
                violation("convergence", "node " + std::to_string(id) + " ends at " + std::to_string(h.bank.applied) +
                                             "/" + hex64(h.bank.hash) + " but the first live node at " +
                                             std::to_string(reference->applied) + "/" + hex64(reference->hash));
            }
        }
        if (reference != nullptr && reference->applied < max_applied_) {
            violation("durability", "index " + std::to_string(max_applied_) + " was applied but the cluster ends at " +
                                        std::to_string(reference->applied));
        }

        // Saga outcomes, against the bank's ledger.
        if (reference != nullptr && plan_.sagas.count > 0) {
            for (const Effect& e : reference->ledger) {
                trace(Json().str("ev", "effect").str("key", e.key).str("kind", std::string(1, e.kind))
                          .str("account", e.account).snum("delta", e.delta));
            }
            check_sagas(*reference);
        }

        // Summary.
        const ChaosStats& s = result_.stats;
        saga::Sha256 sha;
        for (std::size_t i = 0; i < result_.trace.size(); ++i) {
            if (i != 0) {
                sha.update(std::string_view("\n"));
            }
            sha.update(std::string_view(result_.trace[i]));
        }
        const saga::Digest digest = sha.finish();
        result_.digest = saga::to_hex(digest);
        std::string violations = "[";
        for (std::size_t i = 0; i < result_.violations.size(); ++i) {
            const ChaosViolation& v = result_.violations[i];
            violations += (i == 0 ? "" : ",") +
                          Json().str("code", v.code).str("detail", v.detail).num("t", v.tick).done();
        }
        violations += "]";
        const std::string stats = Json()
                                      .num("ticks", s.ticks)
                                      .num("settle_ticks", s.settle_ticks)
                                      .boolean("settled", s.settled)
                                      .num("messages_sent", s.messages_sent)
                                      .num("messages_delivered", s.messages_delivered)
                                      .num("messages_dropped", s.messages_dropped)
                                      .num("messages_duplicated", s.messages_duplicated)
                                      .num("messages_blocked", s.messages_blocked)
                                      .num("leaders_elected", s.leaders_elected)
                                      .num("leader_stepdowns", s.leader_stepdowns)
                                      .num("max_concurrent_leaders", s.max_concurrent_leaders)
                                      .num("split_brain_ticks", s.split_brain_ticks)
                                      .num("node_crashes", s.node_crashes)
                                      .num("worker_crashes", s.worker_crashes)
                                      .num("restarts", s.restarts)
                                      .num("failpoints_fired", s.failpoints_fired)
                                      .num("disk_write_errors", s.disk_write_errors)
                                      .num("disk_sync_errors", s.disk_sync_errors)
                                      .num("power_losses", s.power_losses)
                                      .num("lost_bytes", s.lost_bytes)
                                      .num("torn_tail_bytes", s.torn_tail_bytes)
                                      .num("snapshots_sent", s.snapshots_sent)
                                      .num("compactions", s.compactions)
                                      .num("proposals", s.proposals)
                                      .num("commit_index", s.commit_index)
                                      .num("sagas_completed", s.sagas_completed)
                                      .num("sagas_compensated", s.sagas_compensated)
                                      .num("saga_attempts", s.saga_attempts)
                                      .num("late_forwards_fenced", s.late_forwards_fenced)
                                      .done();
        result_.trace.push_back(Json()
                                    .str("ev", "summary")
                                    .boolean("ok", result_.ok())
                                    .str("digest", result_.digest)
                                    .num("violation_count", result_.violation_count)
                                    .raw("violations", violations)
                                    .raw("stats", stats)
                                    .done());
    }

    void add_disk_stats(const SimDiskStats& d) {
        result_.stats.disk_write_errors += d.write_errors;
        result_.stats.disk_sync_errors += d.sync_errors;
        result_.stats.power_losses += d.power_losses;
        result_.stats.lost_bytes += d.lost_bytes;
        result_.stats.torn_tail_bytes += d.torn_tail_bytes;
    }

    void check_sagas(const Bank& bank) {
        // exactly_once: each (key, kind) at most once in the ledger.
        std::map<std::pair<std::string, char>, int> seen;
        for (const Effect& e : bank.ledger) {
            if (++seen[{e.key, e.kind}] == 2) {
                violation("exactly_once", std::string(e.kind == 'F' ? "forward" : "revoke") + " effect " + e.key +
                                              " applied more than once");
            }
        }
        // conservation
        std::int64_t total = 0;
        std::int64_t expected_total = 0;
        for (const auto& [account, balance] : initial_balances_) {
            expected_total += balance;
        }
        std::map<std::string, std::int64_t> actual = initial_balances_;
        for (const auto& [account, balance] : bank.balances) {
            actual[account] += balance;  // bank balances are deltas from the initial balance
        }
        for (const auto& [account, balance] : actual) {
            total += balance;
        }
        bool all_terminal = worker_.up;
        for (const PlannedSaga& s : planned_) {
            const saga::SagaInstance* inst = worker_.up ? worker_.engine->find(s.id) : nullptr;
            all_terminal = all_terminal && inst != nullptr && saga::is_terminal(inst->status);
        }
        // A transfer in flight has legitimately debited without crediting yet; money is only
        // conserved once every saga is terminal (an unfinished one is a liveness violation).
        if (all_terminal && total != expected_total) {
            violation("conservation", "total balance " + std::to_string(total) + ", expected " +
                                          std::to_string(expected_total));
        }
        // saga_atomicity: final balances are exactly what the saga outcomes imply.
        std::map<std::string, std::int64_t> expected = initial_balances_;
        for (const PlannedSaga& s : planned_) {
            const saga::SagaInstance* inst = worker_.up ? worker_.engine->find(s.id) : nullptr;
            const std::string status = inst == nullptr ? "unstarted" : std::string(saga::to_string(inst->status));
            trace(Json().str("ev", "saga_final").str("id", s.id).str("status", status).str("from", s.from)
                      .str("to", s.to).snum("amount", s.amount).boolean("reject", s.reject));
            if (inst == nullptr) {
                continue;
            }
            const int debit = seen[{s.id + "/debit", 'F'}] - seen[{s.id + "/debit", 'R'}];
            const int credit = seen[{s.id + "/credit", 'F'}] - seen[{s.id + "/credit", 'R'}];
            if (inst->status == saga::SagaStatus::completed) {
                ++result_.stats.sagas_completed;
                if (s.reject) {
                    violation("saga_atomicity", s.id + " completed although confirm rejects it");
                }
                if (debit != 1 || credit != 1) {
                    violation("saga_atomicity", s.id + " completed with net debit " + std::to_string(debit) +
                                                    ", credit " + std::to_string(credit));
                }
                expected[s.from] -= s.amount;
                expected[s.to] += s.amount;
            } else if (inst->status == saga::SagaStatus::compensated) {
                ++result_.stats.sagas_compensated;
                if (debit != 0 || credit != 0) {
                    violation("saga_atomicity", s.id + " compensated with net debit " + std::to_string(debit) +
                                                    ", credit " + std::to_string(credit));
                }
            }
        }
        for (const auto& [account, balance] : expected) {
            if (all_terminal && actual[account] != balance) {
                violation("saga_atomicity", "account " + account + " holds " + std::to_string(actual[account]) +
                                                ", saga outcomes imply " + std::to_string(balance));
            }
        }
    }

    const ChaosPlan& plan_;
    std::vector<NodeId> ids_;
    std::map<NodeId, Host> hosts_;
    Worker worker_;
    saga::SagaRegistry registry_;
    saga::ManualClock clock_;
    std::vector<PlannedSaga> planned_;
    std::map<std::string, std::int64_t> initial_balances_;

    Rng net_rng_;
    std::uint32_t drop_ppm_{0};
    std::uint32_t duplicate_ppm_{0};
    std::uint64_t min_delay_{1};
    std::uint64_t max_delay_{1};
    std::map<std::pair<std::uint64_t, std::uint64_t>, Message> in_flight_;
    struct ClientRequest {
        NodeId to{0};
        std::string command;
    };
    std::map<std::pair<std::uint64_t, std::uint64_t>, ClientRequest> requests_;
    std::set<std::string> fenced_traced_;
    std::uint64_t seq_{0};
    std::map<std::uint64_t, int> group_of_;
    std::set<std::pair<std::uint64_t, std::uint64_t>> cut_;
    std::set<std::uint64_t> isolated_;

    std::uint64_t now_{0};
    std::map<Term, NodeId> leader_of_term_;
    std::map<Index, std::uint64_t> applied_hash_;
    std::map<Index, std::uint64_t> committed_;
    Index max_applied_{0};
    bool split_brain_{false};
    bool worker_started_{false};

    ChaosResult result_;
};

}  // namespace

ChaosResult run_chaos(const ChaosPlan& plan) {
    Simulation sim(plan);
    return sim.run();
}

}  // namespace blackbox::chaos
