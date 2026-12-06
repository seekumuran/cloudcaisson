// Transport upgrade hook: the integration point for security handshakes (e.g. TLS). These
// tests use a toy token handshake and a wrapping Transport to exercise the seam without
// any external dependency.

#include "blackbox/wire/connection.hpp"

#include "wire_test_support.hpp"

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <string>

namespace {

using namespace blackbox::wire;
using namespace std::chrono_literals;
using blackbox::wire::testing::bytes_of;

constexpr auto kTimeout = 10s;
using Token = std::array<std::byte, 8>;

Token token(char fill) {
    Token value{};
    value.fill(static_cast<std::byte>(fill));
    return value;
}

std::string as_string(const BufferSlice& slice) {
    std::string out;
    for (const std::byte b : slice.bytes()) {
        out.push_back(static_cast<char>(b));
    }
    return out;
}

/// Forwards to a TcpSocket and counts the bytes it carries: a stand-in for a TLS stream.
class CountingTransport final : public Transport {
public:
    explicit CountingTransport(std::shared_ptr<TcpSocket> socket) : socket_(std::move(socket)) {}

    void read(std::span<std::byte> buffer, IoHandler handler) override {
        socket_->read(buffer, [this, handler = std::move(handler)](std::error_code error, std::size_t bytes) {
            bytes_read += bytes;
            handler(error, bytes);
        });
    }
    void write(std::vector<std::span<const std::byte>> buffers, IoHandler handler) override {
        socket_->write(std::move(buffers), [this, handler = std::move(handler)](std::error_code error, std::size_t bytes) {
            bytes_written += bytes;
            handler(error, bytes);
        });
    }
    void shutdown_send() noexcept override { socket_->shutdown_send(); }
    void close() noexcept override {
        closed = true;
        socket_->close();
    }
    [[nodiscard]] bool is_open() const noexcept override { return socket_->is_open(); }
    [[nodiscard]] Reactor& reactor() const noexcept override { return socket_->reactor(); }

    std::size_t bytes_read{0};
    std::size_t bytes_written{0};
    bool closed{false};

private:
    std::shared_ptr<TcpSocket> socket_;
};

// Reads exactly target->size() bytes, then calls `done`.
void read_exact(const std::shared_ptr<TcpSocket>& socket, const std::shared_ptr<Token>& target, std::size_t offset,
                std::function<void(std::error_code)> done) {
    socket->read(std::span<std::byte>(*target).subspan(offset),
                 [socket, target, offset, done = std::move(done)](std::error_code error, std::size_t bytes) {
                     if (error || bytes == 0) {
                         done(error ? error : make_error_code(NetErrc::connection_reset));
                         return;
                     }
                     if (offset + bytes < target->size()) {
                         read_exact(socket, target, offset + bytes, done);
                         return;
                     }
                     done({});
                 });
}

// Toy handshake: the client sends an 8-byte token; the server checks it and answers with
// one byte. Each side completes only after its last handshake write, so the connection's
// first write never overlaps a handshake write. Successful upgrades are recorded in `made`.
TransportUpgrade token_handshake(Token client_token, Token expected, std::vector<std::shared_ptr<CountingTransport>>* made) {
    return [client_token, expected, made](std::shared_ptr<TcpSocket> socket, ConnectionRole role, UpgradeDone done) {
        auto wrap = [made](std::shared_ptr<TcpSocket> s) {
            auto transport = std::make_shared<CountingTransport>(std::move(s));
            if (made != nullptr) {
                made->push_back(transport);
            }
            return transport;
        };
        if (role == ConnectionRole::client) {
            auto sent = std::make_shared<Token>(client_token);
            socket->write({std::span<const std::byte>(*sent)}, [socket, sent, done, wrap](std::error_code error, std::size_t) {
                if (error) {
                    done(error, nullptr);
                    return;
                }
                auto ack = std::make_shared<std::array<std::byte, 1>>();
                socket->read(*ack, [socket, ack, done, wrap](std::error_code read_error, std::size_t bytes) {
                    if (read_error || bytes != 1 || (*ack)[0] != std::byte{1}) {
                        done(read_error ? read_error : make_error_code(NetErrc::connection_refused), nullptr);
                        return;
                    }
                    done({}, wrap(socket));
                });
            });
            return;
        }
        auto received = std::make_shared<Token>();
        read_exact(socket, received, 0, [socket, received, expected, done, wrap](std::error_code error) {
            if (error) {
                done(error, nullptr);
                return;
            }
            if (*received != expected) {
                done(std::make_error_code(std::errc::permission_denied), nullptr);
                return;
            }
            auto ack = std::make_shared<std::array<std::byte, 1>>(std::array<std::byte, 1>{std::byte{1}});
            socket->write({std::span<const std::byte>(*ack)}, [socket, ack, done, wrap](std::error_code write_error, std::size_t) {
                if (write_error) {
                    done(write_error, nullptr);
                    return;
                }
                done({}, wrap(socket));
            });
        });
    };
}

class UpgradeTest : public ::testing::Test {
protected:
    Reactor reactor;  // first: destroyed last
    std::shared_ptr<Server> server;
    std::vector<std::shared_ptr<Connection>> server_connections;

    void start_server(ConnectionOptions options) {
        std::error_code error;
        server = Server::listen(
            reactor, Endpoint{"127.0.0.1", 0}, options,
            [this](const std::shared_ptr<Connection>& connection) {
                server_connections.push_back(connection);
                connection->on_stream([](const std::shared_ptr<Stream>& stream) {
                    stream->on_message([](Stream& s, const Message& message) { s.reply(message, message.payload); });
                });
            },
            error);
        ASSERT_TRUE(server) << error.message();
    }

    std::pair<std::error_code, std::shared_ptr<Connection>> connect(ConnectionOptions options) {
        std::optional<std::pair<std::error_code, std::shared_ptr<Connection>>> result;
        Connection::connect(reactor, server->local_endpoint(), options,
                            [&](std::error_code error, std::shared_ptr<Connection> connection) {
                                result.emplace(error, std::move(connection));
                            });
        EXPECT_TRUE(reactor.run_until([&] { return result.has_value(); }, kTimeout));
        return result.value_or(std::pair<std::error_code, std::shared_ptr<Connection>>{});
    }

    std::shared_ptr<TcpSocket> connect_raw() {
        std::shared_ptr<TcpSocket> socket;
        TcpSocket::connect(reactor, server->local_endpoint(), [&](std::error_code, std::shared_ptr<TcpSocket> s) { socket = s; });
        EXPECT_TRUE(reactor.run_until([&] { return socket != nullptr; }, kTimeout));
        return socket;
    }

    bool wait(const std::function<bool()>& done) { return reactor.run_until(done, kTimeout); }
};

TEST_F(UpgradeTest, UpgradedTransportsCarryRpcTraffic) {
    std::vector<std::shared_ptr<CountingTransport>> server_side;
    std::vector<std::shared_ptr<CountingTransport>> client_side;
    ConnectionOptions server_options;
    server_options.upgrade = token_handshake({}, token('k'), &server_side);
    start_server(server_options);
    ConnectionOptions client_options;
    client_options.upgrade = token_handshake(token('k'), {}, &client_side);
    auto [error, client] = connect(client_options);
    ASSERT_FALSE(error) << error.message();
    ASSERT_TRUE(client);

    auto stream = client->open_stream();
    std::optional<std::string> echoed;
    stream->on_message([&](Stream&, const Message& message) { echoed = as_string(message.payload); });
    stream->send(BufferSlice::adopt(bytes_of("over the upgraded transport")), SendOptions{true, false, false, std::nullopt});
    ASSERT_TRUE(wait([&] { return echoed.has_value(); }));
    EXPECT_EQ(*echoed, "over the upgraded transport");
    ASSERT_EQ(server_side.size(), 1u);
    ASSERT_EQ(client_side.size(), 1u);
    EXPECT_GT(client_side[0]->bytes_written, 0u) << "the connection ran over the wrapping transport";
    EXPECT_GT(server_side[0]->bytes_read, 0u);
    EXPECT_EQ(server->upgrade_failures(), 0u);
}

TEST_F(UpgradeTest, RejectedUpgradeNeverBecomesAConnection) {
    ConnectionOptions server_options;
    server_options.upgrade = token_handshake({}, token('k'), nullptr);
    start_server(server_options);
    ConnectionOptions client_options;
    client_options.upgrade = token_handshake(token('x'), {}, nullptr);
    auto [error, client] = connect(client_options);
    EXPECT_TRUE(error) << "the client sees the rejection";
    EXPECT_EQ(client, nullptr);
    ASSERT_TRUE(wait([&] { return server->upgrade_failures() == 1; }));
    EXPECT_EQ(server->last_upgrade_error(), std::make_error_code(std::errc::permission_denied));
    EXPECT_TRUE(server_connections.empty());
    EXPECT_EQ(server->connection_count(), 0u);
}

TEST_F(UpgradeTest, StalledUpgradeTimesOutAndClosesTheSocket) {
    ConnectionOptions server_options;
    server_options.upgrade = token_handshake({}, token('k'), nullptr);
    server_options.upgrade_timeout = 100ms;
    start_server(server_options);
    auto raw = connect_raw();  // connects but never sends the token
    std::optional<std::size_t> eof;
    std::vector<std::byte> buffer(16);
    raw->read(buffer, [&](std::error_code, std::size_t bytes) { eof = bytes; });
    ASSERT_TRUE(wait([&] { return server->upgrade_failures() == 1 && eof.has_value(); }));
    EXPECT_EQ(server->last_upgrade_error(), NetErrc::timed_out);
    EXPECT_EQ(*eof, 0u);
    EXPECT_TRUE(server_connections.empty());
}

TEST_F(UpgradeTest, UpgradeFinishingAfterDrainIsDiscarded) {
    UpgradeDone pending;
    std::shared_ptr<TcpSocket> pending_socket;
    ConnectionOptions server_options;
    server_options.upgrade = [&](std::shared_ptr<TcpSocket> socket, ConnectionRole, UpgradeDone done) {
        pending_socket = std::move(socket);
        pending = std::move(done);  // completed by the test later
    };
    start_server(server_options);
    auto raw = connect_raw();
    ASSERT_TRUE(wait([&] { return static_cast<bool>(pending); }));

    std::optional<std::error_code> drained;
    server->drain(1s, [&](std::error_code error) { drained = error; });
    ASSERT_TRUE(wait([&] { return drained.has_value(); }));
    EXPECT_FALSE(*drained);

    pending({}, pending_socket);  // the handshake finishes after the drain
    EXPECT_FALSE(pending_socket->is_open()) << "a late upgrade must not start a connection";
    EXPECT_TRUE(server_connections.empty());
}

TEST_F(UpgradeTest, SuccessWithoutTransportIsAFailure) {
    ConnectionOptions server_options;
    server_options.upgrade = [](std::shared_ptr<TcpSocket>, ConnectionRole, UpgradeDone done) { done({}, nullptr); };
    start_server(server_options);
    auto raw = connect_raw();
    ASSERT_TRUE(wait([&] { return server->upgrade_failures() == 1; }));
    EXPECT_EQ(server->last_upgrade_error(), NetErrc::invalid_argument);
}

TEST_F(UpgradeTest, CompletionAfterTimeoutIsIgnoredAndClosed) {
    UpgradeDone pending;
    std::shared_ptr<TcpSocket> pending_socket;
    ConnectionOptions server_options;
    server_options.upgrade_timeout = 50ms;
    server_options.upgrade = [&](std::shared_ptr<TcpSocket> socket, ConnectionRole, UpgradeDone done) {
        pending_socket = std::move(socket);
        pending = std::move(done);
    };
    start_server(server_options);
    auto raw = connect_raw();
    ASSERT_TRUE(wait([&] { return server->upgrade_failures() == 1; }));
    EXPECT_EQ(server->last_upgrade_error(), NetErrc::timed_out);

    auto late = std::make_shared<CountingTransport>(pending_socket);
    pending({}, late);
    EXPECT_TRUE(late->closed);
    pending({}, late);  // reporting twice is harmless
    EXPECT_EQ(server->upgrade_failures(), 1u);
    EXPECT_TRUE(server_connections.empty());
}

TEST_F(UpgradeTest, ClientUpgradeErrorReachesConnectHandler) {
    start_server({});
    ConnectionOptions client_options;
    client_options.upgrade = [](std::shared_ptr<TcpSocket>, ConnectionRole role, UpgradeDone done) {
        EXPECT_EQ(role, ConnectionRole::client);
        done(std::make_error_code(std::errc::protocol_not_supported), nullptr);
    };
    auto [error, client] = connect(client_options);
    EXPECT_EQ(error, std::make_error_code(std::errc::protocol_not_supported));
    EXPECT_EQ(client, nullptr);
}

}  // namespace
