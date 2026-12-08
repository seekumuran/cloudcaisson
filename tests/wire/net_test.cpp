// Reactor and TCP socket tests over real loopback connections.

#include "blackbox/wire/net.hpp"

#include "blackbox/wire/crc32c.hpp"
#include "wire_test_support.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <random>
#include <thread>
#include <utility>

namespace {

using namespace blackbox::wire;
using namespace std::chrono_literals;
using blackbox::wire::testing::bytes_of;
using blackbox::wire::testing::random_bytes;

constexpr auto kTimeout = 10s;
const Endpoint kLoopback{"127.0.0.1", 0};

// A connected pair of sockets on one reactor.
struct SocketPair {
    std::shared_ptr<TcpListener> listener;
    std::shared_ptr<TcpSocket> client;
    std::shared_ptr<TcpSocket> server;
};

SocketPair connect_pair(Reactor& reactor) {
    SocketPair pair;
    std::error_code error;
    pair.listener = TcpListener::listen(reactor, kLoopback, error);
    EXPECT_TRUE(pair.listener) << error.message();
    if (!pair.listener) {
        return pair;
    }
    pair.listener->accept([&pair](std::error_code e, std::shared_ptr<TcpSocket> s) {
        EXPECT_FALSE(e) << e.message();
        pair.server = std::move(s);
    });
    TcpSocket::connect(reactor, pair.listener->local_endpoint(), [&pair](std::error_code e, std::shared_ptr<TcpSocket> s) {
        EXPECT_FALSE(e) << e.message();
        pair.client = std::move(s);
    });
    EXPECT_TRUE(reactor.run_until([&] { return pair.client && pair.server; }, kTimeout));
    return pair;
}

// ------------------------------------------------------------------------------------- Endpoint

TEST(Endpoint, ParsesAndCanonicalizes) {
    EXPECT_EQ(Endpoint::parse("127.0.0.1:8080"), (Endpoint{"127.0.0.1", 8080}));
    EXPECT_EQ(Endpoint::parse("localhost:1"), (Endpoint{"127.0.0.1", 1}));
    EXPECT_EQ(Endpoint::parse("[::1]:9000"), (Endpoint{"::1", 9000}));
    EXPECT_EQ(Endpoint::parse("[0:0:0:0:0:0:0:1]:5"), (Endpoint{"::1", 5}));
    EXPECT_EQ(Endpoint::parse("0.0.0.0:0"), (Endpoint{"0.0.0.0", 0}));
    for (const char* bad : {"", "127.0.0.1", "127.0.0.1:", "127.0.0.1:65536", "127.0.0.1:8o", "::1:80", "[::1]80",
                            "[::1", "example.com:80", "300.0.0.1:1"}) {
        EXPECT_FALSE(Endpoint::parse(bad).has_value()) << bad;
    }
    EXPECT_EQ((Endpoint{"::1", 80}).to_string(), "[::1]:80");
    EXPECT_EQ((Endpoint{"10.0.0.1", 80}).to_string(), "10.0.0.1:80");
}

TEST(NetError, CategoryMessages) {
    const std::error_code error = NetErrc::connection_refused;
    EXPECT_EQ(error.category().name(), std::string("blackbox.net"));
    EXPECT_EQ(error.message(), "connection refused");
    EXPECT_EQ(error, NetErrc::connection_refused);
}

// -------------------------------------------------------------------------------------- Reactor

TEST(Reactor, TimersFireInDeadlineOrderAndCanBeCancelled) {
    Reactor reactor;
    std::vector<char> fired;
    reactor.schedule_after(30ms, [&] { fired.push_back('a'); });
    reactor.schedule_after(10ms, [&] { fired.push_back('b'); });
    const TimerId cancelled = reactor.schedule_after(20ms, [&] { fired.push_back('c'); });
    EXPECT_TRUE(reactor.cancel_timer(cancelled));
    EXPECT_FALSE(reactor.cancel_timer(cancelled));
    ASSERT_TRUE(reactor.run_until([&] { return fired.size() == 2; }, kTimeout));
    EXPECT_EQ(fired, (std::vector<char>{'b', 'a'}));
}

TEST(Reactor, TimerHandlersMayScheduleAndCancelTimers) {
    Reactor reactor;
    int count = 0;
    TimerId later = 0;
    reactor.schedule_after(1ms, [&] {
        ++count;
        reactor.cancel_timer(later);
        reactor.schedule_after(1ms, [&] { ++count; });
    });
    later = reactor.schedule_after(5ms, [&] { count += 100; });
    ASSERT_TRUE(reactor.run_until([&] { return count >= 2; }, kTimeout));
    reactor.run_once(20ms);
    EXPECT_EQ(count, 2);
}

TEST(Reactor, PostIsThreadSafe) {
    Reactor reactor;
    int count = 0;  // only touched on the reactor thread
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&reactor, &count] {
            for (int i = 0; i < 250; ++i) {
                reactor.post([&count] { ++count; });
            }
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }
    ASSERT_TRUE(reactor.run_until([&] { return count == 1000; }, kTimeout));
}

TEST(Reactor, StopFromAnotherThreadWakesRun) {
    Reactor reactor;
    std::atomic<bool> ran{false};
    std::thread stopper([&] {
        std::this_thread::sleep_for(20ms);
        reactor.post([&] { ran = true; });
        reactor.stop();
    });
    reactor.run();  // blocks until stop()
    stopper.join();
    EXPECT_TRUE(ran);
}

TEST(Reactor, RunOnceTimesOutWhenIdle) {
    Reactor reactor;
    const auto start = std::chrono::steady_clock::now();
    EXPECT_EQ(reactor.run_once(20ms), 0u);
    EXPECT_LT(std::chrono::steady_clock::now() - start, 5s);
}

// ------------------------------------------------------------------------------------ TcpSocket

TEST(TcpSocket, ConnectAcceptAndEcho) {
    Reactor reactor;
    SocketPair pair = connect_pair(reactor);
    ASSERT_TRUE(pair.client && pair.server);
    EXPECT_EQ(pair.client->remote_endpoint(), pair.listener->local_endpoint());
    EXPECT_EQ(pair.server->remote_endpoint(), pair.client->local_endpoint());

    const std::vector<std::byte> message = bytes_of("ping over iocp");
    std::vector<std::byte> server_buffer(64);
    std::vector<std::byte> client_buffer(64);
    std::size_t echoed = 0;
    pair.server->read(server_buffer, [&](std::error_code error, std::size_t bytes) {
        ASSERT_FALSE(error);
        pair.server->write({std::span<const std::byte>(server_buffer).first(bytes)},
                           [](std::error_code e, std::size_t) { EXPECT_FALSE(e); });
    });
    pair.client->write({message}, [](std::error_code e, std::size_t n) {
        EXPECT_FALSE(e);
        EXPECT_EQ(n, 14u);
    });
    pair.client->read(client_buffer, [&](std::error_code error, std::size_t bytes) {
        EXPECT_FALSE(error);
        echoed = bytes;
    });
    ASSERT_TRUE(reactor.run_until([&] { return echoed > 0; }, kTimeout));
    EXPECT_TRUE(std::equal(message.begin(), message.end(), client_buffer.begin()));
}

TEST(TcpSocket, GatherWriteOfLargeData) {
    Reactor reactor;
    SocketPair pair = connect_pair(reactor);
    ASSERT_TRUE(pair.client && pair.server);
    std::mt19937_64 rng(5);
    const auto a = random_bytes(rng, 3 << 20);
    const auto b = random_bytes(rng, 17);
    const auto c = random_bytes(rng, 5 << 20);
    const std::uint32_t expected = crc32c_extend(crc32c_extend(crc32c(a), b), c);
    const std::size_t total = a.size() + b.size() + c.size();

    bool written = false;
    pair.client->write({a, b, c}, [&](std::error_code error, std::size_t bytes) {
        EXPECT_FALSE(error);
        EXPECT_EQ(bytes, total);
        written = true;
    });
    std::vector<std::byte> buffer(256 * 1024);
    std::size_t received = 0;
    std::uint32_t crc = 0;
    std::function<void()> read_more = [&] {
        pair.server->read(buffer, [&](std::error_code error, std::size_t bytes) {
            ASSERT_FALSE(error);
            crc = crc32c_extend(crc, std::span<const std::byte>(buffer).first(bytes));
            received += bytes;
            if (received < total && bytes > 0) {
                read_more();
            }
        });
    };
    read_more();
    ASSERT_TRUE(reactor.run_until([&] { return written && received == total; }, kTimeout));
    EXPECT_EQ(crc, expected);
}

TEST(TcpSocket, ShutdownSendDeliversEndOfStream) {
    Reactor reactor;
    SocketPair pair = connect_pair(reactor);
    ASSERT_TRUE(pair.client && pair.server);
    std::vector<std::byte> buffer(16);
    std::optional<std::size_t> result;
    pair.server->read(buffer, [&](std::error_code error, std::size_t bytes) {
        EXPECT_FALSE(error);
        result = bytes;
    });
    pair.client->shutdown_send();
    ASSERT_TRUE(reactor.run_until([&] { return result.has_value(); }, kTimeout));
    EXPECT_EQ(*result, 0u);
}

TEST(TcpSocket, CloseAbortsPendingRead) {
    Reactor reactor;
    SocketPair pair = connect_pair(reactor);
    ASSERT_TRUE(pair.client && pair.server);
    std::vector<std::byte> buffer(16);
    std::error_code result;
    bool done = false;
    pair.server->read(buffer, [&](std::error_code error, std::size_t) {
        result = error;
        done = true;
    });
    pair.server->close();
    EXPECT_FALSE(done) << "handlers never run inline";
    ASSERT_TRUE(reactor.run_until([&] { return done; }, kTimeout));
    EXPECT_EQ(result, NetErrc::operation_aborted);
    EXPECT_FALSE(pair.server->is_open());
}

TEST(TcpSocket, OneReadAndOneWriteAtATime) {
    Reactor reactor;
    SocketPair pair = connect_pair(reactor);
    ASSERT_TRUE(pair.client && pair.server);
    std::vector<std::byte> first(8);
    std::vector<std::byte> second(8);
    std::error_code result;
    pair.server->read(first, [](std::error_code, std::size_t) {});
    pair.server->read(second, [&](std::error_code error, std::size_t) { result = error; });
    ASSERT_TRUE(reactor.run_until([&] { return static_cast<bool>(result); }, kTimeout));
    EXPECT_EQ(result, NetErrc::operation_in_progress);

    pair.server->close();
    std::error_code closed;
    pair.server->read(first, [&](std::error_code error, std::size_t) { closed = error; });
    ASSERT_TRUE(reactor.run_until([&] { return static_cast<bool>(closed); }, kTimeout));
    // The first read's abort and this one both complete; this one reports the closed socket.
    EXPECT_TRUE(closed == NetErrc::not_connected || closed == NetErrc::operation_in_progress) << closed.message();
}

TEST(TcpSocket, ConnectionRefused) {
    Reactor reactor;
    std::error_code error;
    Endpoint closed_port;
    {
        auto listener = TcpListener::listen(reactor, kLoopback, error);
        ASSERT_TRUE(listener);
        closed_port = listener->local_endpoint();
    }
    std::error_code result;
    bool done = false;
    TcpSocket::connect(reactor, closed_port, [&](std::error_code e, std::shared_ptr<TcpSocket> s) {
        result = e;
        EXPECT_EQ(s, nullptr);
        done = true;
    });
    ASSERT_TRUE(reactor.run_until([&] { return done; }, kTimeout));
    EXPECT_EQ(result, NetErrc::connection_refused) << result.message();
}

TEST(TcpSocket, InvalidEndpointFailsAsynchronously) {
    Reactor reactor;
    bool done = false;
    TcpSocket::connect(reactor, Endpoint{"not-an-address", 80}, [&](std::error_code e, std::shared_ptr<TcpSocket>) {
        EXPECT_EQ(e, NetErrc::invalid_argument);
        done = true;
    });
    EXPECT_FALSE(done);
    ASSERT_TRUE(reactor.run_until([&] { return done; }, kTimeout));
}

TEST(TcpListener, AddressInUseAndAbortedAccept) {
    Reactor reactor;
    std::error_code error;
    auto first = TcpListener::listen(reactor, kLoopback, error);
    ASSERT_TRUE(first);
    auto second = TcpListener::listen(reactor, first->local_endpoint(), error);
    EXPECT_EQ(second, nullptr);
    EXPECT_EQ(error, NetErrc::address_in_use) << error.message();

    std::error_code accept_error;
    bool done = false;
    first->accept([&](std::error_code e, std::shared_ptr<TcpSocket>) {
        accept_error = e;
        done = true;
    });
    first->close();
    ASSERT_TRUE(reactor.run_until([&] { return done; }, kTimeout));
    EXPECT_EQ(accept_error, NetErrc::operation_aborted);
}

TEST(Reactor, DestructionWithPendingOperationsIsSafe) {
    std::shared_ptr<TcpSocket> survivor;
    {
        Reactor reactor;
        SocketPair pair = connect_pair(reactor);
        ASSERT_TRUE(pair.client && pair.server);
        auto buffer = std::make_shared<std::vector<std::byte>>(32);
        pair.server->read(*buffer, [buffer](std::error_code, std::size_t) {
            ADD_FAILURE() << "handlers must not run during reactor destruction";
        });
        pair.listener->accept([](std::error_code, std::shared_ptr<TcpSocket>) {
            ADD_FAILURE() << "handlers must not run during reactor destruction";
        });
        EXPECT_GE(reactor.pending_operations(), 2u);
        survivor = pair.client;
    }
    EXPECT_FALSE(survivor->is_open());  // closed by the reactor; destroying it later is safe
}

}  // namespace
