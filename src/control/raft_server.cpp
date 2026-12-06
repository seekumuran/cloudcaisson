#include "blackbox/control/raft_server.hpp"

#include "blackbox/control/raft_codec.hpp"
#include "blackbox/wire/buffer_slice.hpp"
#include "blackbox/wire/connection.hpp"
#include "blackbox/wire/net.hpp"

#include <atomic>
#include <deque>
#include <future>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <utility>

namespace blackbox::control {

namespace {

using Clock = std::chrono::steady_clock;
using Outcome = std::pair<std::error_code, Index>;

std::error_code canceled() { return std::make_error_code(std::errc::operation_canceled); }

}  // namespace

class RaftServer::Impl {
public:
    Impl(const RaftServerOptions& options, StateMachine& machine) : options_(options), machine_(machine) {}

    // Declared first: destroyed last, after every connection and timer that refers to it.
    wire::Reactor reactor_;
    std::atomic<bool> stopping_{false};

    RaftServerOptions options_;
    StateMachine& machine_;
    std::unique_ptr<RaftWal> wal_;
    std::unique_ptr<RaftNode> node_;
    Index applied_{0};
    Index snapshot_index_{0};
    std::error_code failure_;

    struct Pending {
        Term term{0};
        std::shared_ptr<std::promise<Outcome>> done;
    };
    std::map<Index, Pending> pending_;

    struct Peer {
        std::string address;
        std::shared_ptr<wire::Connection> connection;
        std::shared_ptr<wire::Stream> stream;
        bool connecting{false};
        Clock::time_point retry_at{};
        std::deque<std::vector<std::byte>> queue;
    };
    std::map<NodeId, Peer> peers_;
    std::set<NodeId> blocked_;
    std::shared_ptr<wire::Server> server_;
    std::string address_;
    wire::TimerId tick_timer_{0};
    std::thread thread_;

    mutable std::mutex status_mutex_;  // guards status_ (a copy published after every drain)
    RaftStatus status_;
    RaftServerStats stats_;            // reactor thread only

    // --- addresses -----------------------------------------------------------------------------
    void learn(const std::vector<Member>& members) {
        for (const Member& m : members) {
            if (m.id != options_.raft.id && !m.address.empty()) {
                set_address(m.id, m.address);
            }
        }
    }

    void learn_from(const LogEntry& entry) {
        std::vector<Member> members;
        if (entry.type == EntryType::config && !decode_members(entry.data, members)) {
            learn(members);
        }
    }

    void set_address(NodeId id, const std::string& address) {
        Peer& peer = peers_[id];
        if (peer.address == address) {
            return;
        }
        peer.address = address;
        if (peer.connection) {
            peer.connection->close();  // reconnect to the new address
            peer.connection.reset();
            peer.stream.reset();
        }
    }

    // --- outbound ------------------------------------------------------------------------------
    void send(const Message& message) {
        if (blocked_.contains(message.to)) {
            ++stats_.messages_dropped;
            return;
        }
        Peer& peer = peers_[message.to];
        if (peer.address.empty()) {
            ++stats_.messages_dropped;  // address not known yet
            return;
        }
        std::vector<std::byte> bytes = encode_message(message);
        if (peer.stream) {
            if (peer.stream->send(wire::BufferSlice::adopt(std::move(bytes)))) {
                ++stats_.messages_sent;
            } else {
                ++stats_.messages_dropped;  // backpressure or closing: Raft will retransmit
            }
            return;
        }
        peer.queue.push_back(std::move(bytes));
        while (peer.queue.size() > options_.max_queued_per_peer) {
            peer.queue.pop_front();
            ++stats_.messages_dropped;
        }
        connect(message.to, peer);
    }

    void connect(NodeId id, Peer& peer) {
        if (peer.connecting || peer.connection || Clock::now() < peer.retry_at) {
            return;
        }
        const auto endpoint = wire::Endpoint::parse(peer.address);
        if (!endpoint) {
            peer.queue.clear();
            return;
        }
        peer.connecting = true;
        const std::string address = peer.address;
        wire::Connection::connect(
            reactor_, *endpoint, wire::ConnectionOptions{},
            [this, id, address](std::error_code ec, std::shared_ptr<wire::Connection> connection) {
                if (stopping_) {
                    if (connection) {
                        connection->close();
                    }
                    return;
                }
                Peer& p = peers_[id];
                p.connecting = false;
                if (ec || !connection || p.address != address) {
                    if (connection) {
                        connection->close();
                    }
                    p.retry_at = Clock::now() + options_.reconnect_backoff;
                    stats_.messages_dropped += p.queue.size();
                    p.queue.clear();
                    return;
                }
                ++stats_.connects;
                std::weak_ptr<wire::Connection> weak = connection;
                connection->on_close([this, id, weak](std::error_code) {
                    if (stopping_) {
                        return;
                    }
                    Peer& closed = peers_[id];
                    if (closed.connection == weak.lock() || !closed.connection) {
                        closed.connection.reset();
                        closed.stream.reset();
                        closed.retry_at = Clock::now() + options_.reconnect_backoff;
                    }
                });
                p.connection = connection;
                p.stream = connection->open_stream();
                if (!p.stream) {
                    p.connection.reset();
                    return;
                }
                while (!p.queue.empty()) {
                    if (p.stream->send(wire::BufferSlice::adopt(std::move(p.queue.front())))) {
                        ++stats_.messages_sent;
                    } else {
                        ++stats_.messages_dropped;
                    }
                    p.queue.pop_front();
                }
            });
    }

    // --- inbound -------------------------------------------------------------------------------
    void on_connection(const std::shared_ptr<wire::Connection>& connection) {
        connection->on_stream([this](const std::shared_ptr<wire::Stream>& stream) {
            stream->on_message([this](wire::Stream&, const wire::Message& message) {
                receive(message.payload.bytes());
            });
        });
    }

    void receive(std::span<const std::byte> bytes) {
        if (stopping_ || failure_) {
            return;
        }
        Message message;
        if (decode_message(bytes, message) || message.to != options_.raft.id) {
            ++stats_.malformed;
            return;
        }
        if (blocked_.contains(message.from)) {
            ++stats_.messages_dropped;
            return;
        }
        ++stats_.messages_received;
        if (node_->step(message)) {
            ++stats_.malformed;
        }
        drain();
    }

    // --- the Ready loop ------------------------------------------------------------------------
    void resolve(Index index, std::error_code ec) {
        const auto it = pending_.find(index);
        if (it != pending_.end()) {
            it->second.done->set_value({ec, index});
            pending_.erase(it);
        }
    }

    void fail(std::error_code ec) {
        failure_ = ec;
        for (auto& [index, p] : pending_) {
            p.done->set_value({ec, index});
        }
        pending_.clear();
        if (tick_timer_ != 0) {
            reactor_.cancel_timer(tick_timer_);
        }
    }

    void drain() {
        while (!failure_ && node_->has_ready()) {
            Ready ready = node_->take_ready();
            // 1. persist — nothing leaves this node before it is durable
            if (std::error_code ec = wal_->save(ready)) {
                fail(ec);
                return;
            }
            for (const LogEntry& e : ready.entries) {
                learn_from(e);
            }
            if (ready.snapshot) {
                learn(ready.snapshot->meta.members);
            }
            // 2. send
            for (const Message& m : ready.messages) {
                send(m);
            }
            // 3. apply
            if (ready.snapshot) {
                machine_.restore(ready.snapshot->data);
                applied_ = snapshot_index_ = ready.snapshot->meta.last_index;
                // Whether proposals inside the snapshot committed as ours is unknown here.
                while (!pending_.empty() && pending_.begin()->first <= applied_) {
                    resolve(pending_.begin()->first, ControlErrc::unavailable);
                }
            }
            for (const LogEntry& e : ready.committed_entries) {
                if (e.type == EntryType::normal) {
                    machine_.apply(e);
                } else if (e.type == EntryType::config) {
                    learn_from(e);
                }
                applied_ = e.index;
                const auto it = pending_.find(e.index);
                if (it != pending_.end()) {
                    resolve(e.index, it->second.term == e.term ? std::error_code{}
                                                               : make_error_code(ControlErrc::proposal_dropped));
                }
            }
            maybe_compact();
        }
        stats_.wal = wal_->stats();
        const std::lock_guard lock(status_mutex_);
        status_ = node_->status();
    }

    void maybe_compact() {
        if (applied_ < snapshot_index_ + options_.snapshot_threshold) {
            return;
        }
        Snapshot snapshot;
        if (node_->compact(applied_, machine_.snapshot(), &snapshot)) {
            return;
        }
        if (std::error_code ec = wal_->save_snapshot(snapshot)) {
            fail(ec);
            return;
        }
        snapshot_index_ = applied_;
        ++stats_.snapshots_taken;
    }

    void schedule_tick() {
        tick_timer_ = reactor_.schedule_after(options_.tick, [this] {
            if (stopping_ || failure_) {
                return;
            }
            node_->tick();
            drain();
            schedule_tick();
        });
    }

    /// Runs `read` on the reactor thread and returns its result; once the reactor has
    /// stopped, runs it directly (nothing else touches the state then).
    template <typename Read>
    auto on_reactor(Read read) -> decltype(read()) {
        using Result = decltype(read());
        if (!thread_.joinable() || stopping_) {
            return read();
        }
        auto done = std::make_shared<std::promise<Result>>();
        std::future<Result> future = done->get_future();
        reactor_.post([done, read] { done->set_value(read()); });
        try {
            if (future.wait_for(std::chrono::seconds(10)) == std::future_status::ready) {
                return future.get();
            }
        } catch (const std::future_error&) {
            // the reactor stopped with the read queued: fall through
        }
        return Result{};
    }

    template <typename Call>
    Outcome run_call(Call call, std::chrono::milliseconds timeout) {
        auto done = std::make_shared<std::promise<Outcome>>();
        std::future<Outcome> future = done->get_future();
        reactor_.post([this, done, call] {
            if (stopping_) {
                done->set_value({canceled(), 0});
                return;
            }
            if (failure_) {
                done->set_value({failure_, 0});
                return;
            }
            Index index = 0;
            if (std::error_code ec = call(index)) {
                done->set_value({ec, 0});
                return;
            }
            pending_[index] = Pending{node_->term(), done};
            drain();
        });
        if (future.wait_for(timeout) != std::future_status::ready) {
            return {std::make_error_code(std::errc::timed_out), 0};
        }
        try {
            return future.get();
        } catch (const std::future_error&) {
            return {canceled(), 0};  // the reactor shut down with the call queued
        }
    }
};

// ----------------------------------------------------------------------------------------------
// RaftServer
// ----------------------------------------------------------------------------------------------

RaftServer::RaftServer(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

RaftServer::~RaftServer() { stop(); }

std::error_code RaftServer::start(const RaftServerOptions& options, storage::lsm::FileSystem& wal_dir,
                                  StateMachine& machine, std::unique_ptr<RaftServer>& out) {
    auto impl = std::make_unique<Impl>(options, machine);
    PersistentState recovered;
    if (std::error_code ec = RaftWal::open(wal_dir, options.wal, impl->wal_, recovered)) {
        return ec;
    }
    if (recovered.snapshot) {
        machine.restore(recovered.snapshot->data);
        impl->applied_ = impl->snapshot_index_ = recovered.snapshot->meta.last_index;
        impl->learn(recovered.snapshot->meta.members);
    }
    for (const LogEntry& e : recovered.entries) {
        impl->learn_from(e);
    }
    impl->learn(options.peers);
    if (std::error_code ec = RaftNode::restart(options.raft, recovered, impl->node_)) {
        return ec;
    }
    const auto endpoint = wire::Endpoint::parse(options.listen);
    if (!endpoint) {
        return ControlErrc::invalid_argument;
    }
    Impl* raw = impl.get();
    std::error_code ec;
    impl->server_ = wire::Server::listen(
        impl->reactor_, *endpoint, wire::ConnectionOptions{},
        [raw](const std::shared_ptr<wire::Connection>& connection) { raw->on_connection(connection); }, ec);
    if (ec) {
        return ec;
    }
    impl->address_ = impl->server_->local_endpoint().to_string();
    impl->status_ = impl->node_->status();
    impl->schedule_tick();
    impl->reactor_.post([raw] { raw->drain(); });  // replay committed entries from the WAL
    impl->thread_ = std::thread([raw] { raw->reactor_.run(); });
    out.reset(new RaftServer(std::move(impl)));
    return {};
}

void RaftServer::stop() {
    Impl& s = *impl_;
    if (!s.thread_.joinable()) {
        return;
    }
    s.reactor_.post([&s] {
        s.stopping_ = true;
        for (auto& [index, p] : s.pending_) {
            p.done->set_value({canceled(), index});
        }
        s.pending_.clear();
        for (auto& [id, peer] : s.peers_) {
            if (peer.connection) {
                peer.connection->close();
            }
        }
        if (s.server_) {
            s.server_->close();
        }
        s.reactor_.stop();
    });
    s.thread_.join();
}

std::string RaftServer::address() const { return impl_->address_; }

std::error_code RaftServer::propose(std::span<const std::byte> command, std::chrono::milliseconds timeout,
                                    Index* index) {
    std::vector<std::byte> data(command.begin(), command.end());
    Impl& s = *impl_;
    const Outcome outcome =
        s.run_call([&s, data](Index& at) { return s.node_->propose(data, &at); }, timeout);
    if (index != nullptr) {
        *index = outcome.second;
    }
    return outcome.first;
}

std::error_code RaftServer::change_membership(std::vector<Member> members, std::chrono::milliseconds timeout) {
    Impl& s = *impl_;
    return s.run_call([&s, members](Index& at) { return s.node_->propose_membership(members, &at); }, timeout)
        .first;
}

void RaftServer::campaign() {
    Impl& s = *impl_;
    s.reactor_.post([&s] {
        if (!s.stopping_ && !s.failure_) {
            s.node_->campaign();
            s.drain();
        }
    });
}

void RaftServer::set_peer_address(NodeId id, std::string address) {
    Impl& s = *impl_;
    s.reactor_.post([&s, id, address = std::move(address)] {
        if (!s.stopping_) {
            s.set_address(id, address);
        }
    });
}

void RaftServer::block_peer(NodeId peer, bool blocked) {
    Impl& s = *impl_;
    // Synchronous, so the partition is in force when this returns.
    static_cast<void>(s.on_reactor([&s, peer, blocked] {
        if (blocked) {
            s.blocked_.insert(peer);
        } else {
            s.blocked_.erase(peer);
        }
        return true;
    }));
}

RaftStatus RaftServer::status() const {
    const std::lock_guard lock(impl_->status_mutex_);
    return impl_->status_;
}

RaftServerStats RaftServer::stats() const {
    Impl& s = *impl_;
    return s.on_reactor([&s] { return s.stats_; });
}

std::error_code RaftServer::error() const {
    Impl& s = *impl_;
    return s.on_reactor([&s] { return s.failure_; });
}

}  // namespace blackbox::control
