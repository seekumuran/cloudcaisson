#include "blackbox/control/swim_server.hpp"

#include "blackbox/wire/buffer_slice.hpp"
#include "blackbox/wire/connection.hpp"
#include "blackbox/wire/net.hpp"

#include <atomic>
#include <deque>
#include <future>
#include <map>
#include <mutex>
#include <thread>

namespace blackbox::control {

namespace {
using Clock = std::chrono::steady_clock;
constexpr std::size_t kMaxQueuedPerPeer = 256;
}  // namespace

class SwimServer::Impl {
public:
    Impl(const SwimServerOptions& options, TelemetrySampler* sampler, SwimEventHandler on_event)
        : options_(options), sampler_(sampler), on_event_(std::move(on_event)) {}

    // Declared first: destroyed last, after the connections and timers that refer to it.
    wire::Reactor reactor_;
    std::atomic<bool> stopping_{false};

    SwimServerOptions options_;
    TelemetrySampler* sampler_;
    SwimEventHandler on_event_;
    std::unique_ptr<SwimNode> node_;
    std::shared_ptr<wire::Server> server_;
    std::string address_;
    std::thread thread_;
    std::uint64_t ticks_{0};

    struct Peer {
        std::string address;
        std::shared_ptr<wire::Connection> connection;
        std::shared_ptr<wire::Stream> stream;
        bool connecting{false};
        Clock::time_point retry_at{};
        std::deque<std::vector<std::byte>> queue;
    };
    std::map<NodeId, Peer> peers_;

    mutable std::mutex published_mutex_;  // guards members_ and stats_ copies
    std::vector<MemberInfo> members_;
    SwimServerStats stats_;
    SwimServerStats counters_;  // reactor thread only

    // --- outbound ------------------------------------------------------------------------------
    void send(const SwimMessage& m) {
        Peer& peer = peers_[m.to];
        if (!m.to_address.empty() && m.to_address != peer.address) {
            peer.address = m.to_address;  // learned (or moved): reconnect there
            if (peer.connection) {
                peer.connection->close();
                peer.connection.reset();
                peer.stream.reset();
            }
        }
        if (peer.address.empty()) {
            ++counters_.messages_dropped;
            return;
        }
        std::vector<std::byte> bytes = encode_swim_message(m);
        if (peer.stream) {
            if (peer.stream->send(wire::BufferSlice::adopt(std::move(bytes)))) {
                ++counters_.messages_sent;
            } else {
                ++counters_.messages_dropped;
            }
            return;
        }
        peer.queue.push_back(std::move(bytes));
        while (peer.queue.size() > kMaxQueuedPerPeer) {
            peer.queue.pop_front();
            ++counters_.messages_dropped;
        }
        connect(m.to, peer);
    }

    void connect(NodeId id, Peer& peer) {
        if (peer.connecting || peer.connection || Clock::now() < peer.retry_at) {
            if (!peer.connecting && !peer.connection) {
                counters_.messages_dropped += peer.queue.size();  // still backing off
                peer.queue.clear();
            }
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
                    counters_.messages_dropped += p.queue.size();
                    p.queue.clear();
                    return;
                }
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
                        ++counters_.messages_sent;
                    } else {
                        ++counters_.messages_dropped;
                    }
                    p.queue.pop_front();
                }
            });
    }

    // --- processing ----------------------------------------------------------------------------
    void flush() {
        for (const SwimMessage& m : node_->take_messages()) {
            send(m);
        }
        for (const SwimEvent& e : node_->take_events()) {
            if (on_event_) {
                on_event_(e);
            }
        }
        counters_.swim = node_->stats();
        const std::lock_guard lock(published_mutex_);
        members_ = node_->members();
        stats_ = counters_;
    }

    void receive(std::span<const std::byte> bytes) {
        if (stopping_) {
            return;
        }
        SwimMessage message;
        if (decode_swim_message(bytes, message) || node_->step(message)) {
            ++counters_.malformed;
            return;
        }
        ++counters_.messages_received;
        flush();
    }

    void sample_telemetry() {
        if (sampler_ == nullptr) {
            return;
        }
        Telemetry t;
        if (!sampler_->sample(t)) {
            node_->set_telemetry(t);
            ++counters_.telemetry_samples;
        }
    }

    void schedule_tick() {
        reactor_.schedule_after(options_.tick, [this] {
            if (stopping_) {
                return;
            }
            ++ticks_;
            if (options_.telemetry_every_ticks > 0 &&
                ticks_ % static_cast<std::uint64_t>(options_.telemetry_every_ticks) == 0) {
                sample_telemetry();
            }
            node_->tick();
            flush();
            schedule_tick();
        });
    }

    template <typename Fn>
    void on_reactor(Fn fn) {
        if (!thread_.joinable() || stopping_) {
            return;
        }
        auto done = std::make_shared<std::promise<void>>();
        std::future<void> future = done->get_future();
        reactor_.post([done, fn] {
            fn();
            done->set_value();
        });
        static_cast<void>(future.wait_for(std::chrono::seconds(10)));
    }
};

SwimServer::SwimServer(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
SwimServer::~SwimServer() { stop(); }

std::error_code SwimServer::start(const SwimServerOptions& options, TelemetrySampler* sampler,
                                  SwimEventHandler on_event, std::unique_ptr<SwimServer>& out) {
    auto impl = std::make_unique<Impl>(options, sampler, std::move(on_event));
    const auto endpoint = wire::Endpoint::parse(options.listen);
    if (!endpoint) {
        return ControlErrc::invalid_argument;
    }
    Impl* raw = impl.get();
    std::error_code ec;
    impl->server_ = wire::Server::listen(
        impl->reactor_, *endpoint, wire::ConnectionOptions{},
        [raw](const std::shared_ptr<wire::Connection>& connection) {
            connection->on_stream([raw](const std::shared_ptr<wire::Stream>& stream) {
                stream->on_message([raw](wire::Stream&, const wire::Message& message) {
                    raw->receive(message.payload.bytes());
                });
            });
        },
        ec);
    if (ec) {
        return ec;
    }
    impl->address_ = impl->server_->local_endpoint().to_string();
    SwimConfig config = options.swim;
    config.address = impl->address_;
    if (std::error_code create = SwimNode::create(config, impl->node_)) {
        return create;
    }
    impl->sample_telemetry();
    if (!options.seeds.empty()) {
        impl->node_->join(options.seeds);
    }
    impl->schedule_tick();
    impl->reactor_.post([raw] { raw->flush(); });
    impl->thread_ = std::thread([raw] { raw->reactor_.run(); });
    out.reset(new SwimServer(std::move(impl)));
    return {};
}

void SwimServer::stop() {
    Impl& s = *impl_;
    if (!s.thread_.joinable()) {
        return;
    }
    s.reactor_.post([&s] {
        s.stopping_ = true;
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

void SwimServer::leave() {
    Impl& s = *impl_;
    s.on_reactor([&s] {
        s.node_->leave();
        s.flush();
    });
}

void SwimServer::join(std::vector<Member> seeds) {
    Impl& s = *impl_;
    s.on_reactor([&s, seeds] {
        s.node_->join(seeds);
        s.flush();
    });
}

std::string SwimServer::address() const { return impl_->address_; }
NodeId SwimServer::id() const { return impl_->options_.swim.id; }

std::vector<MemberInfo> SwimServer::members() const {
    const std::lock_guard lock(impl_->published_mutex_);
    return impl_->members_;
}

SwimServerStats SwimServer::stats() const {
    const std::lock_guard lock(impl_->published_mutex_);
    return impl_->stats_;
}

}  // namespace blackbox::control
