// CloudCaisson-RPC vs raw TCP: tail latency (p50/p99/p99.9) and throughput over loopback.
//
// The echo server runs on its own thread and reactor; the client runs on the benchmark
// thread. Both sides use the same IOCP reactor, so the comparison isolates the cost of the
// RPC layer (framing, CRC-32C, stream multiplexing, flow control) over a bare byte stream.
//
//   *_Latency     closed loop: one request in flight; every round trip is recorded.
//   *_Throughput  `depth` requests kept in flight (RPC: one per stream on `depth` streams;
//                 raw TCP: pipelined on one socket with batched gather writes). Round trips
//                 under load are recorded too.
//
// Counters: p50_us / p99_us / p999_us (round-trip percentiles), items_per_second (requests),
// bytes_per_second (payload bytes in both directions).

#include "blackbox/wire/connection.hpp"
#include "blackbox/wire/net.hpp"

#include <benchmark/benchmark.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <deque>
#include <memory>
#include <ratio>
#include <thread>
#include <vector>

namespace {

using namespace blackbox::wire;
using Clock = std::chrono::steady_clock;
constexpr auto kSetupTimeout = std::chrono::seconds(10);

// ------------------------------------------------------------------------------ statistics

double percentile(const std::vector<double>& sorted, double q) {
    if (sorted.empty()) {
        return 0.0;
    }
    const auto rank = static_cast<std::size_t>(std::ceil(q * static_cast<double>(sorted.size())));
    return sorted[std::clamp<std::size_t>(rank, 1, sorted.size()) - 1];
}

void report(benchmark::State& state, std::vector<double>& round_trips_ns, std::size_t payload_size) {
    std::sort(round_trips_ns.begin(), round_trips_ns.end());
    state.counters["p50_us"] = percentile(round_trips_ns, 0.50) / 1000.0;
    state.counters["p99_us"] = percentile(round_trips_ns, 0.99) / 1000.0;
    state.counters["p999_us"] = percentile(round_trips_ns, 0.999) / 1000.0;
    const auto requests = static_cast<std::int64_t>(round_trips_ns.size());
    state.SetItemsProcessed(requests);
    state.SetBytesProcessed(requests * static_cast<std::int64_t>(payload_size) * 2);
}

double elapsed_ns(Clock::time_point since) {
    return std::chrono::duration<double, std::nano>(Clock::now() - since).count();
}

BufferSlice make_payload(std::size_t size) {
    std::vector<std::byte> bytes(size);
    for (std::size_t i = 0; i < size; ++i) {
        bytes[i] = static_cast<std::byte>(i * 131u);
    }
    return BufferSlice::adopt(std::move(bytes));
}

// --------------------------------------------------------------------------- server thread

/// Runs a reactor on a background thread. `setup` runs on the calling thread before the
/// thread starts, creates the server objects and returns the endpoint to connect to.
class ServerThread {
public:
    template <typename Setup>
    explicit ServerThread(Setup&& setup) : endpoint_(setup(reactor_, objects_)) {
        thread_ = std::thread([this] { reactor_.run(); });
    }
    ~ServerThread() {
        reactor_.stop();
        thread_.join();
        objects_.clear();  // destroyed on this thread while the (stopped) reactor is alive
    }
    ServerThread(const ServerThread&) = delete;
    ServerThread& operator=(const ServerThread&) = delete;

    [[nodiscard]] const Endpoint& endpoint() const { return endpoint_; }

private:
    Reactor reactor_;
    std::vector<std::shared_ptr<void>> objects_;
    Endpoint endpoint_;
    std::thread thread_;
};

// Raw TCP echo: every byte read is written back.
struct RawEchoSession : std::enable_shared_from_this<RawEchoSession> {
    std::shared_ptr<TcpSocket> socket;
    std::vector<std::byte> buffer = std::vector<std::byte>(256 * 1024);

    void read_more() {
        socket->read(buffer, [self = shared_from_this()](std::error_code error, std::size_t bytes) {
            if (error || bytes == 0) {
                return;
            }
            self->socket->write({std::span<const std::byte>(self->buffer).first(bytes)},
                                [self](std::error_code write_error, std::size_t) {
                                    if (!write_error) {
                                        self->read_more();
                                    }
                                });
        });
    }
};

struct RawEchoServer {
    std::shared_ptr<TcpListener> listener;

    void accept_next() {
        listener->accept([this](std::error_code error, std::shared_ptr<TcpSocket> socket) {
            if (error) {
                return;
            }
            auto session = std::make_shared<RawEchoSession>();
            session->socket = std::move(socket);
            session->read_more();
            accept_next();
        });
    }
};

Endpoint start_raw_server(Reactor& reactor, std::vector<std::shared_ptr<void>>& objects) {
    std::error_code error;
    auto server = std::make_shared<RawEchoServer>();
    server->listener = TcpListener::listen(reactor, Endpoint{"127.0.0.1", 0}, error);
    server->accept_next();
    objects.push_back(server);
    return server->listener->local_endpoint();
}

Endpoint start_rpc_server(Reactor& reactor, std::vector<std::shared_ptr<void>>& objects) {
    std::error_code error;
    auto server = Server::listen(
        reactor, Endpoint{"127.0.0.1", 0}, {},
        [](const std::shared_ptr<Connection>& connection) {
            connection->on_stream([](const std::shared_ptr<Stream>& stream) {
                stream->on_message([](Stream& s, const Message& message) { s.reply(message, message.payload, false); });
            });
        },
        error);
    objects.push_back(server);
    return server->local_endpoint();
}

// ------------------------------------------------------------------------------ raw client

std::shared_ptr<TcpSocket> connect_raw(Reactor& reactor, const Endpoint& endpoint) {
    std::shared_ptr<TcpSocket> socket;
    TcpSocket::connect(reactor, endpoint, [&](std::error_code, std::shared_ptr<TcpSocket> s) { socket = std::move(s); });
    reactor.run_until([&] { return socket != nullptr; }, kSetupTimeout);
    return socket;
}

// Pipelined raw-TCP client: keeps up to `depth` echoes in flight on one socket and
// attributes received bytes to requests in FIFO order.
class RawPipeline {
public:
    RawPipeline(std::shared_ptr<TcpSocket> socket, std::size_t payload_size)
        : socket_(std::move(socket)), payload_(make_payload(payload_size)), receive_buffer_(256 * 1024) {
        read_more();
    }

    void submit() {
        unsent_.push_back(Clock::now());
        ++submitted;
        pump_writes();
    }

    /// Tops the pipeline back up to `depth` outstanding requests.
    void refill(std::size_t depth) {
        while (submitted - completed < depth) {
            submit();
        }
    }

    std::vector<double> round_trips_ns;
    std::size_t submitted{0};
    std::size_t completed{0};

private:
    void pump_writes() {
        if (writing_ || unsent_.empty()) {
            return;
        }
        std::vector<std::span<const std::byte>> buffers;
        while (!unsent_.empty() && buffers.size() < 64) {
            buffers.push_back(payload_.bytes());
            in_flight_.push_back(unsent_.front());
            unsent_.pop_front();
        }
        writing_ = true;
        socket_->write(std::move(buffers), [this](std::error_code, std::size_t) {
            writing_ = false;
            pump_writes();
        });
    }

    void read_more() {
        socket_->read(receive_buffer_, [this](std::error_code error, std::size_t bytes) {
            if (error || bytes == 0) {
                return;
            }
            partial_ += bytes;
            while (partial_ >= payload_.size() && !in_flight_.empty()) {
                partial_ -= payload_.size();
                round_trips_ns.push_back(elapsed_ns(in_flight_.front()));
                in_flight_.pop_front();
                ++completed;
            }
            read_more();
        });
    }

    std::shared_ptr<TcpSocket> socket_;
    BufferSlice payload_;
    std::vector<std::byte> receive_buffer_;
    std::deque<Clock::time_point> unsent_;
    std::deque<Clock::time_point> in_flight_;
    std::size_t partial_{0};
    bool writing_{false};
};

// ------------------------------------------------------------------------------ rpc client

std::shared_ptr<Connection> connect_rpc(Reactor& reactor, const Endpoint& endpoint) {
    std::shared_ptr<Connection> connection;
    Connection::connect(reactor, endpoint, {},
                        [&](std::error_code, std::shared_ptr<Connection> c) { connection = std::move(c); });
    reactor.run_until([&] { return connection != nullptr; }, kSetupTimeout);
    return connection;
}

// ------------------------------------------------------------------------------ benchmarks

void BM_Latency_RawTcp(benchmark::State& state) {
    const auto size = static_cast<std::size_t>(state.range(0));
    ServerThread server(start_raw_server);
    Reactor reactor;
    auto socket = connect_raw(reactor, server.endpoint());
    RawPipeline client(socket, size);
    for (auto _ : state) {
        const std::size_t target = client.completed + 1;
        client.submit();
        reactor.run_until([&] { return client.completed == target; }, kSetupTimeout);
    }
    report(state, client.round_trips_ns, size);
    socket->close();
}

void BM_Latency_BlackboxRpc(benchmark::State& state) {
    const auto size = static_cast<std::size_t>(state.range(0));
    ServerThread server(start_rpc_server);
    Reactor reactor;
    auto connection = connect_rpc(reactor, server.endpoint());
    auto stream = connection->open_stream();
    const BufferSlice payload = make_payload(size);
    bool answered = false;
    stream->on_message([&](Stream&, const Message& message) {
        answered = message.payload.size() == size;
    });
    std::vector<double> round_trips;
    for (auto _ : state) {
        answered = false;
        const auto start = Clock::now();
        stream->send(payload);
        reactor.run_until([&] { return answered; }, kSetupTimeout);
        round_trips.push_back(elapsed_ns(start));
    }
    report(state, round_trips, size);
    connection->close();
}

void BM_Throughput_RawTcp(benchmark::State& state) {
    const auto size = static_cast<std::size_t>(state.range(0));
    const auto depth = static_cast<std::size_t>(state.range(1));
    ServerThread server(start_raw_server);
    Reactor reactor;
    auto socket = connect_raw(reactor, server.endpoint());
    RawPipeline client(socket, size);
    client.refill(depth);
    for (auto _ : state) {
        const std::size_t target = client.completed + 1;
        reactor.run_until([&] { return client.completed >= target; }, kSetupTimeout);
        client.refill(depth);  // several may have completed in one batch: keep `depth` in flight
    }
    report(state, client.round_trips_ns, size);
    socket->close();
}

void BM_Throughput_BlackboxRpc(benchmark::State& state) {
    const auto size = static_cast<std::size_t>(state.range(0));
    const auto depth = static_cast<std::size_t>(state.range(1));
    ServerThread server(start_rpc_server);
    Reactor reactor;
    auto connection = connect_rpc(reactor, server.endpoint());
    const BufferSlice payload = make_payload(size);
    std::vector<double> round_trips;
    std::size_t completed = 0;
    struct InFlight {
        std::shared_ptr<Stream> stream;
        Clock::time_point sent;
    };
    std::vector<InFlight> streams(depth);
    for (auto& entry : streams) {
        entry.stream = connection->open_stream();
        entry.stream->on_message([&entry, &round_trips, &completed, &payload](Stream& s, const Message&) {
            round_trips.push_back(elapsed_ns(entry.sent));
            ++completed;
            entry.sent = Clock::now();
            s.send(payload);  // keep this stream's slot busy
        });
        entry.sent = Clock::now();
        entry.stream->send(payload);
    }
    for (auto _ : state) {
        const std::size_t target = completed + 1;
        reactor.run_until([&] { return completed >= target; }, kSetupTimeout);
    }
    report(state, round_trips, size);
    connection->close();
}

BENCHMARK(BM_Latency_RawTcp)->Arg(64)->Arg(1024)->Arg(16 * 1024)->UseRealTime();
BENCHMARK(BM_Latency_BlackboxRpc)->Arg(64)->Arg(1024)->Arg(16 * 1024)->UseRealTime();
BENCHMARK(BM_Throughput_RawTcp)->Args({64, 16})->Args({64, 64})->Args({16 * 1024, 16})->UseRealTime();
BENCHMARK(BM_Throughput_BlackboxRpc)->Args({64, 16})->Args({64, 64})->Args({16 * 1024, 16})->UseRealTime();

}  // namespace
