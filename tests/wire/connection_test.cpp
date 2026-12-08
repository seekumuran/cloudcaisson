// Integration tests for multiplexed connections, stream lifecycles and graceful draining
// over real loopback TCP.

#include "blackbox/wire/connection.hpp"
#include "blackbox/wire/frame_decoder.hpp"

#include "wire_test_support.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace {

using namespace blackbox::wire;
using namespace std::chrono_literals;
using blackbox::wire::testing::bytes_of;

constexpr auto kTimeout = 10s;

BufferSlice text(std::string_view value) {
    return BufferSlice::adopt(bytes_of(value));
}

std::string as_string(const BufferSlice& slice) {
    std::string out;
    for (const std::byte b : slice.bytes()) {
        out.push_back(static_cast<char>(b));
    }
    return out;
}

SendOptions end_of_stream() {
    SendOptions options;
    options.end_of_stream = true;
    return options;
}

struct HeldRequest {
    std::shared_ptr<Stream> stream;
    Message message;
};

class ConnectionTest : public ::testing::Test {
protected:
    // Declared first so it is destroyed last.
    Reactor reactor;
    std::shared_ptr<Server> server;
    std::vector<std::shared_ptr<Connection>> server_connections;
    std::function<void(const std::shared_ptr<Stream>&)> server_streams;

    void start_server(ConnectionOptions options = {}) {
        std::error_code error;
        server = Server::listen(
            reactor, Endpoint{"127.0.0.1", 0}, options,
            [this](const std::shared_ptr<Connection>& connection) {
                server_connections.push_back(connection);
                connection->on_stream([this](const std::shared_ptr<Stream>& stream) {
                    if (server_streams) {
                        server_streams(stream);
                    }
                });
            },
            error);
        ASSERT_TRUE(server) << error.message();
    }

    std::shared_ptr<Connection> connect_client(ConnectionOptions options = {}) {
        std::shared_ptr<Connection> client;
        std::error_code result;
        bool done = false;
        const std::size_t accepted = server_connections.size();
        Connection::connect(reactor, server->local_endpoint(), options,
                            [&](std::error_code error, std::shared_ptr<Connection> connection) {
                                result = error;
                                client = std::move(connection);
                                done = true;
                            });
        EXPECT_TRUE(wait([&] { return done && server_connections.size() > accepted; }));
        EXPECT_FALSE(result) << result.message();
        return client;
    }

    // A raw socket connected to the server, for sending hand-crafted bytes.
    std::shared_ptr<TcpSocket> connect_raw() {
        std::shared_ptr<TcpSocket> socket;
        TcpSocket::connect(reactor, server->local_endpoint(), [&](std::error_code error, std::shared_ptr<TcpSocket> s) {
            EXPECT_FALSE(error) << error.message();
            socket = std::move(s);
        });
        EXPECT_TRUE(wait([&] { return socket != nullptr && !server_connections.empty(); }));
        return socket;
    }

    bool wait(const std::function<bool()>& done) { return reactor.run_until(done, kTimeout); }

    // Echo server: replies to every message with the same payload, ending its side when the
    // client ends its side.
    void echo_server() {
        server_streams = [](const std::shared_ptr<Stream>& stream) {
            stream->on_message([](Stream& s, const Message& message) {
                s.reply(message, message.payload, message.end_of_stream());
            });
        };
    }
};

// ------------------------------------------------------------------------------- request/response

TEST_F(ConnectionTest, RequestResponseOnOneStream) {
    server_streams = [](const std::shared_ptr<Stream>& stream) {
        stream->on_message([](Stream& s, const Message& message) {
            std::string upper = as_string(message.payload);
            std::transform(upper.begin(), upper.end(), upper.begin(), [](char c) { return static_cast<char>(std::toupper(c)); });
            s.reply(message, text(upper));
        });
    };
    start_server();
    auto client = connect_client();
    ASSERT_TRUE(client);

    auto stream = client->open_stream();
    ASSERT_TRUE(stream);
    EXPECT_EQ(stream->id(), 1u);
    std::optional<Message> response;
    std::optional<std::error_code> closed;
    stream->on_message([&](Stream&, const Message& message) { response = message; });
    stream->on_close([&](Stream&, std::error_code error) { closed = error; });
    const auto correlation = stream->send(text("hello"), end_of_stream());
    ASSERT_TRUE(correlation);

    ASSERT_TRUE(wait([&] { return closed.has_value(); }));
    ASSERT_TRUE(response);
    EXPECT_EQ(as_string(response->payload), "HELLO");
    EXPECT_TRUE(response->response());
    EXPECT_TRUE(response->end_of_stream());
    EXPECT_EQ(response->correlation_id, *correlation);
    EXPECT_FALSE(*closed);
    EXPECT_TRUE(stream->finished());
    EXPECT_EQ(client->active_streams(), 0u);
    ASSERT_TRUE(wait([&] { return server_connections[0]->active_streams() == 0; }));
}

TEST_F(ConnectionTest, StreamIdsUseRoleParity) {
    echo_server();
    start_server();
    auto client = connect_client();
    std::vector<std::uint32_t> client_ids;
    for (int i = 0; i < 3; ++i) {
        client_ids.push_back(client->open_stream()->id());
    }
    EXPECT_EQ(client_ids, (std::vector<std::uint32_t>{1, 3, 5}));

    // Server-initiated streams are even and reach the client's on_stream.
    std::vector<std::uint32_t> pushed;
    client->on_stream([&](const std::shared_ptr<Stream>& stream) {
        pushed.push_back(stream->id());
        stream->on_message([](Stream& s, const Message& message) { s.reply(message, text("ack")); });
    });
    auto& server_side = server_connections[0];
    std::vector<std::string> acks;
    for (int i = 0; i < 2; ++i) {
        auto stream = server_side->open_stream();
        stream->on_message([&](Stream&, const Message& message) { acks.push_back(as_string(message.payload)); });
        stream->send(text("push"), end_of_stream());
    }
    ASSERT_TRUE(wait([&] { return acks.size() == 2; }));
    EXPECT_EQ(pushed, (std::vector<std::uint32_t>{2, 4}));
}

// ----------------------------------------------------------------------------------- multiplexing

TEST_F(ConnectionTest, ManyConcurrentStreamsAreMultiplexedAndOrdered) {
    constexpr int kStreams = 100;
    constexpr int kMessages = 20;
    std::vector<std::uint32_t> arrival_order;
    server_streams = [&](const std::shared_ptr<Stream>& stream) {
        stream->on_message([&](Stream& s, const Message& message) {
            arrival_order.push_back(s.id());
            s.reply(message, message.payload, message.end_of_stream());
        });
    };
    start_server();
    auto client = connect_client();

    std::map<std::uint32_t, std::vector<std::string>> received;
    int finished = 0;
    for (int s = 0; s < kStreams; ++s) {
        auto stream = client->open_stream();
        stream->on_message([&](Stream& self, const Message& message) {
            received[self.id()].push_back(as_string(message.payload));
        });
        stream->on_close([&](Stream&, std::error_code error) {
            EXPECT_FALSE(error) << error.message();
            ++finished;
        });
        for (int m = 0; m < kMessages; ++m) {
            SendOptions options;
            options.end_of_stream = m == kMessages - 1;
            ASSERT_TRUE(stream->send(text(std::to_string(stream->id()) + ":" + std::to_string(m)), options));
        }
    }
    EXPECT_GT(client->pending_write_bytes(), 0u);
    ASSERT_TRUE(wait([&] { return finished == kStreams; }));

    ASSERT_EQ(received.size(), static_cast<std::size_t>(kStreams));
    for (const auto& [id, messages] : received) {
        ASSERT_EQ(messages.size(), static_cast<std::size_t>(kMessages));
        for (int m = 0; m < kMessages; ++m) {
            EXPECT_EQ(messages[static_cast<std::size_t>(m)], std::to_string(id) + ":" + std::to_string(m));
        }
    }
    // Round-robin scheduling interleaves the streams on the wire.
    const std::set<std::uint32_t> early(arrival_order.begin(), arrival_order.begin() + 200);
    EXPECT_GE(early.size(), 90u);
    EXPECT_EQ(client->pending_write_bytes(), 0u);
    EXPECT_EQ(client->stats().frames_sent - client->stats().credit_frames_sent, static_cast<std::uint64_t>(kStreams * kMessages));
    EXPECT_EQ(server_connections[0]->stats().frames_received - server_connections[0]->stats().credit_frames_received,
              static_cast<std::uint64_t>(kStreams * kMessages));
    EXPECT_EQ(client->stats().streams_opened, static_cast<std::uint64_t>(kStreams));
}

TEST_F(ConnectionTest, BulkStreamDoesNotStarveOthers) {
    std::vector<std::uint32_t> arrival_order;
    server_streams = [&](const std::shared_ptr<Stream>& stream) {
        stream->on_message([&](Stream& s, const Message&) { arrival_order.push_back(s.id()); });
    };
    start_server();
    auto client = connect_client();
    auto bulk = client->open_stream();
    auto interactive = client->open_stream();
    const BufferSlice chunk = BufferSlice::adopt(std::vector<std::byte>(16 * 1024, std::byte{0x55}));
    for (int i = 0; i < 200; ++i) {
        ASSERT_TRUE(bulk->send(chunk));  // the same storage is framed 200 times without copying
    }
    ASSERT_TRUE(interactive->send(text("urgent")));
    ASSERT_TRUE(wait([&] { return arrival_order.size() == 201; }));
    const auto position = std::find(arrival_order.begin(), arrival_order.end(), interactive->id()) - arrival_order.begin();
    EXPECT_LE(position, 3) << "the interactive message waited behind the bulk stream";
}

TEST_F(ConnectionTest, LargeMessagesRoundTrip) {
    echo_server();
    start_server();
    auto client = connect_client();
    auto stream = client->open_stream();
    std::vector<std::byte> big(4 << 20);
    for (std::size_t i = 0; i < big.size(); ++i) {
        big[i] = static_cast<std::byte>(i * 7);
    }
    const BufferSlice payload = BufferSlice::adopt(big);
    std::optional<Message> echoed;
    stream->on_message([&](Stream&, const Message& message) { echoed = message; });
    ASSERT_TRUE(stream->send(payload, end_of_stream()));
    ASSERT_TRUE(wait([&] { return echoed.has_value(); }));
    EXPECT_TRUE(std::ranges::equal(echoed->payload.bytes(), big));
}

// -------------------------------------------------------------------------------------- refusals

TEST_F(ConnectionTest, ConcurrentStreamLimitRefusesExtraStreams) {
    std::vector<HeldRequest> held;
    server_streams = [&](const std::shared_ptr<Stream>& stream) {
        stream->on_message([&held, stream](Stream&, const Message& message) { held.push_back({stream, message}); });
    };
    ConnectionOptions options;
    options.max_concurrent_streams = 2;
    start_server(options);
    auto client = connect_client();

    std::vector<std::optional<Message>> replies(3);
    std::vector<std::shared_ptr<Stream>> streams;
    for (std::size_t i = 0; i < 3; ++i) {
        auto stream = client->open_stream();
        stream->on_message([&replies, i](Stream&, const Message& message) { replies[i] = message; });
        stream->send(text("work"));
        streams.push_back(stream);
    }
    ASSERT_TRUE(wait([&] { return replies[2].has_value() && held.size() == 2; }));
    EXPECT_TRUE(replies[2]->error());
    EXPECT_TRUE(replies[2]->end_of_stream());
    EXPECT_EQ(as_string(replies[2]->payload), "stream refused: concurrent stream limit reached");
    EXPECT_EQ(server_connections[0]->stats().streams_refused, 1u);

    // Finishing a held stream frees a slot.
    held[0].stream->reply(held[0].message, text("done"));
    streams[0]->send(text("bye"), end_of_stream());
    ASSERT_TRUE(wait([&] { return server_connections[0]->active_streams() == 1; }));
    std::optional<Message> fourth;
    auto next = client->open_stream();
    next->on_message([&](Stream&, const Message& message) { fourth = message; });
    next->send(text("work"));
    ASSERT_TRUE(wait([&] { return held.size() == 3; }));
    EXPECT_FALSE(fourth.has_value());
}

TEST_F(ConnectionTest, EndpointWithoutStreamHandlerRefusesStreams) {
    start_server();
    auto client = connect_client();  // no client->on_stream
    auto pushed = server_connections[0]->open_stream();
    std::optional<Message> refusal;
    pushed->on_message([&](Stream&, const Message& message) { refusal = message; });
    pushed->send(text("unsolicited"));
    ASSERT_TRUE(wait([&] { return refusal.has_value(); }));
    EXPECT_TRUE(refusal->error());
    EXPECT_EQ(as_string(refusal->payload), "stream refused: this endpoint does not accept streams");
}

// --------------------------------------------------------------------------------------- draining

TEST_F(ConnectionTest, GracefulDrainLetsActiveStreamsFinish) {
    std::vector<HeldRequest> held;
    server_streams = [&](const std::shared_ptr<Stream>& stream) {
        stream->on_message([&held, stream](Stream&, const Message& message) { held.push_back({stream, message}); });
    };
    start_server();
    auto client = connect_client();
    std::optional<std::error_code> client_closed;
    client->on_close([&](std::error_code error) { client_closed = error; });

    std::map<std::uint32_t, std::string> responses;
    std::map<std::uint32_t, std::error_code> stream_results;
    auto open_request = [&](std::string_view body) {
        auto stream = client->open_stream();
        stream->on_message([&](Stream& s, const Message& message) { responses[s.id()] = as_string(message.payload); });
        stream->on_close([&](Stream& s, std::error_code error) { stream_results[s.id()] = error; });
        stream->send(text(body), end_of_stream());
        return stream;
    };
    for (int i = 0; i < 3; ++i) {
        open_request("request");
    }
    ASSERT_TRUE(wait([&] { return held.size() == 3; }));

    std::optional<std::error_code> drained;
    server->drain(5s, [&](std::error_code error) { drained = error; });
    EXPECT_FALSE(server->accepting());
    EXPECT_EQ(server_connections[0]->state(), ConnectionState::draining);
    EXPECT_FALSE(server_connections[0]->open_stream()) << "no new streams while draining";

    // A stream the client opens now races the server's GOAWAY: the server drops it, and the
    // GOAWAY tells the client it was not processed (retryable), while the three active ones
    // carry on. The client stops opening streams too.
    auto late = open_request("late");
    ASSERT_TRUE(wait([&] { return stream_results.count(late->id()) == 1; }));
    EXPECT_EQ(stream_results[late->id()], NetErrc::going_away);
    EXPECT_EQ(responses.count(late->id()), 0u);
    ASSERT_TRUE(client->peer_goaway_last_stream().has_value());
    EXPECT_EQ(*client->peer_goaway_last_stream(), 5u);
    EXPECT_EQ(client->state(), ConnectionState::draining);
    EXPECT_FALSE(client->open_stream()) << "no new streams after the peer's GOAWAY";
    EXPECT_FALSE(drained.has_value());

    for (auto& request : held) {
        request.stream->reply(request.message, text("finished"));
    }
    ASSERT_TRUE(wait([&] { return drained.has_value() && client_closed.has_value(); }));
    EXPECT_FALSE(*drained) << drained->message();
    EXPECT_FALSE(*client_closed) << client_closed->message();
    EXPECT_EQ(client->close_reason(), std::error_code{});
    for (std::uint32_t id : {1u, 3u, 5u}) {
        EXPECT_EQ(responses[id], "finished");
        EXPECT_FALSE(stream_results[id]) << "stream " << id;
    }
    EXPECT_EQ(server->connection_count(), 0u);
}

TEST_F(ConnectionTest, DrainTimeoutForcesClose) {
    std::vector<HeldRequest> held;
    server_streams = [&](const std::shared_ptr<Stream>& stream) {
        stream->on_message([&held, stream](Stream&, const Message& message) { held.push_back({stream, message}); });
    };
    start_server();
    auto client = connect_client();
    auto stream = client->open_stream();
    std::optional<std::error_code> stream_result;
    stream->on_close([&](Stream&, std::error_code error) { stream_result = error; });
    stream->send(text("never answered"), end_of_stream());
    ASSERT_TRUE(wait([&] { return held.size() == 1; }));

    std::optional<std::error_code> server_stream_result;
    held[0].stream->on_close([&](Stream&, std::error_code error) { server_stream_result = error; });
    std::optional<std::error_code> drained;
    server->drain(100ms, [&](std::error_code error) { drained = error; });
    ASSERT_TRUE(wait([&] { return drained.has_value() && stream_result.has_value(); }));
    EXPECT_EQ(*drained, NetErrc::timed_out);
    EXPECT_EQ(server_stream_result, std::optional<std::error_code>(NetErrc::timed_out));
    EXPECT_TRUE(*stream_result) << "the client's stream was cut off";
    EXPECT_EQ(server_connections[0]->close_reason(), NetErrc::timed_out);
}

TEST_F(ConnectionTest, ClientInitiatedDrainOfIdleConnection) {
    start_server();
    auto client = connect_client();
    std::optional<std::error_code> server_closed;
    server_connections[0]->on_close([&](std::error_code error) { server_closed = error; });
    std::optional<std::error_code> drained;
    client->drain(5s, [&](std::error_code error) { drained = error; });
    EXPECT_EQ(client->open_stream(), nullptr);
    ASSERT_TRUE(wait([&] { return drained.has_value() && server_closed.has_value(); }));
    EXPECT_FALSE(*drained);
    EXPECT_FALSE(*server_closed);
    EXPECT_EQ(client->state(), ConnectionState::closed);

    // Draining an already-closed connection reports the original outcome.
    std::optional<std::error_code> again;
    client->drain(1s, [&](std::error_code error) { again = error; });
    ASSERT_TRUE(wait([&] { return again.has_value(); }));
    EXPECT_FALSE(*again);
}

TEST_F(ConnectionTest, DrainingServerWithNoConnectionsCompletesImmediately) {
    start_server();
    std::optional<std::error_code> drained;
    server->drain(1s, [&](std::error_code error) { drained = error; });
    ASSERT_TRUE(wait([&] { return drained.has_value(); }));
    EXPECT_FALSE(*drained);
}

// ------------------------------------------------------------------------------ failures & faults

// Regression (docs/ARCHITECTURE.md, former known limitation 2): a new peer stream arriving after
// the drain's FIN used to be answered with a refusal written to the shut-down socket, closing
// the connection with a write error instead of gracefully.
TEST_F(ConnectionTest, StreamArrivingAfterDrainFinIsDroppedAndCloseStaysGraceful) {
    server_streams = [](const std::shared_ptr<Stream>&) {};
    start_server();
    auto raw = connect_raw();
    std::optional<std::error_code> server_closed;
    server_connections[0]->on_close([&](std::error_code error) { server_closed = error; });

    // Drain an idle connection: GOAWAY, then FIN at once.
    server->drain(5s, [](std::error_code) {});

    // Read everything the server sends until its FIN (end of stream).
    std::vector<std::byte> received;
    std::vector<std::byte> chunk(4096);
    bool eof = false;
    std::function<void()> read_more = [&] {
        raw->read(chunk, [&](std::error_code error, std::size_t bytes) {
            if (error || bytes == 0) {
                eof = true;
                return;
            }
            received.insert(received.end(), chunk.begin(), chunk.begin() + static_cast<std::ptrdiff_t>(bytes));
            read_more();
        });
    };
    read_more();
    ASSERT_TRUE(wait([&] { return eof; }));

    // The server announced the drain (after its initial credit grant): a GOAWAY naming no
    // processed peer stream.
    FrameDecoder decoder;
    decoder.feed(BufferSlice::copy_of(received));
    std::vector<FrameHeader> goaways;
    for (StreamDecodeResult result = decoder.next(); result.status == DecodeStatus::frame; result = decoder.next()) {
        if (result.frame.header.flags.has(FrameFlag::goaway)) {
            goaways.push_back(result.frame.header);
        }
    }
    ASSERT_EQ(goaways.size(), 1u);
    EXPECT_EQ(goaways[0].correlation_id, 0u);

    // Now, after the FIN, the peer opens a stream anyway, then finishes its side.
    FrameHeader header;
    header.stream_id = 1;
    header.correlation_id = 1;
    const EncodedFrame frame = encode_frame(header, bytes_of("too late"));
    bool written = false;
    raw->write({frame.bytes.bytes()}, [&](std::error_code, std::size_t) { written = true; });
    ASSERT_TRUE(wait([&] { return written && server_connections[0]->stats().frames_dropped == 1; }));
    raw->shutdown_send();

    ASSERT_TRUE(wait([&] { return server_closed.has_value(); }));
    EXPECT_FALSE(*server_closed) << server_connections[0]->close_detail();
    EXPECT_EQ(server_connections[0]->close_detail(), "closed gracefully");
    EXPECT_EQ(server_connections[0]->stats().streams_refused, 0u);
    EXPECT_EQ(server_connections[0]->stats().goaways_sent, 1u);
}

TEST_F(ConnectionTest, GarbageBytesAreAProtocolError) {
    start_server();
    auto raw = connect_raw();
    std::optional<std::error_code> server_closed;
    server_connections[0]->on_close([&](std::error_code error) { server_closed = error; });
    const auto request = bytes_of("GET / HTTP/1.1\r\n\r\n");
    raw->write({request}, [](std::error_code, std::size_t) {});
    ASSERT_TRUE(wait([&] { return server_closed.has_value(); }));
    EXPECT_EQ(*server_closed, NetErrc::protocol_error);
    EXPECT_NE(server_connections[0]->close_detail().find("magic"), std::string::npos)
        << server_connections[0]->close_detail();
}

TEST_F(ConnectionTest, FrameOnUnopenedLocalStreamIsAProtocolError) {
    start_server();
    auto raw = connect_raw();
    std::optional<std::error_code> server_closed;
    server_connections[0]->on_close([&](std::error_code error) { server_closed = error; });
    FrameHeader header;
    header.stream_id = 2;  // even = server-initiated, but the server never opened it
    header.correlation_id = 1;
    const EncodedFrame frame = encode_frame(header, bytes_of("x"));
    raw->write({frame.bytes.bytes()}, [](std::error_code, std::size_t) {});
    ASSERT_TRUE(wait([&] { return server_closed.has_value(); }));
    EXPECT_EQ(*server_closed, NetErrc::protocol_error);
    EXPECT_NE(server_connections[0]->close_detail().find("never opened"), std::string::npos);
}

TEST_F(ConnectionTest, FrameAfterEndOfStreamIsAProtocolError) {
    std::vector<HeldRequest> held;
    server_streams = [&](const std::shared_ptr<Stream>& stream) {
        stream->on_message([&held, stream](Stream&, const Message& message) { held.push_back({stream, message}); });
    };
    start_server();
    auto raw = connect_raw();
    std::optional<std::error_code> server_closed;
    server_connections[0]->on_close([&](std::error_code error) { server_closed = error; });
    FrameHeader header;
    header.stream_id = 1;
    header.flags = FrameFlag::end_of_stream;
    const EncodedFrame first = encode_frame(header, bytes_of("last"));
    header.flags = FrameFlags{};
    const EncodedFrame second = encode_frame(header, bytes_of("one more"));
    raw->write({first.bytes.bytes(), second.bytes.bytes()}, [](std::error_code, std::size_t) {});
    ASSERT_TRUE(wait([&] { return server_closed.has_value(); }));
    EXPECT_EQ(*server_closed, NetErrc::protocol_error);
    EXPECT_EQ(held.size(), 1u);
    EXPECT_NE(server_connections[0]->close_detail().find("after end_of_stream"), std::string::npos);
}

TEST_F(ConnectionTest, OversizedFrameIsAProtocolError) {
    echo_server();
    ConnectionOptions small;
    small.limits.max_payload_bytes = 1024;
    start_server(small);
    auto client = connect_client();
    std::optional<std::error_code> server_closed;
    server_connections[0]->on_close([&](std::error_code error) { server_closed = error; });
    auto stream = client->open_stream();
    ASSERT_TRUE(stream->send(BufferSlice::adopt(std::vector<std::byte>(2048))));
    ASSERT_TRUE(wait([&] { return server_closed.has_value(); }));
    EXPECT_EQ(*server_closed, NetErrc::protocol_error);
    EXPECT_NE(server_connections[0]->close_detail().find("exceeds"), std::string::npos);
}

TEST_F(ConnectionTest, AbortiveCloseFailsPeerStreams) {
    std::vector<HeldRequest> held;
    server_streams = [&](const std::shared_ptr<Stream>& stream) {
        stream->on_message([&held, stream](Stream&, const Message& message) { held.push_back({stream, message}); });
    };
    start_server();
    auto client = connect_client();
    auto stream = client->open_stream();
    std::optional<std::error_code> client_stream_result;
    stream->on_close([&](Stream&, std::error_code error) { client_stream_result = error; });
    stream->send(text("pending"));
    ASSERT_TRUE(wait([&] { return held.size() == 1; }));
    std::optional<std::error_code> server_stream_result;
    held[0].stream->on_close([&](Stream&, std::error_code error) { server_stream_result = error; });

    client->close();
    EXPECT_EQ(client_stream_result, std::optional<std::error_code>(NetErrc::connection_closed));
    EXPECT_FALSE(stream->send(text("too late")).has_value());
    ASSERT_TRUE(wait([&] { return server_stream_result.has_value(); }));
    EXPECT_TRUE(*server_stream_result);
}

TEST_F(ConnectionTest, SendRulesAreEnforced) {
    start_server();
    auto client = connect_client();
    auto stream = client->open_stream();
    SendOptions invalid;
    invalid.error = true;  // error requires response
    EXPECT_FALSE(stream->send(text("x"), invalid).has_value());
    ConnectionOptions defaults;
    EXPECT_FALSE(stream->send(BufferSlice::adopt(std::vector<std::byte>(defaults.limits.max_payload_bytes + 1))));
    ASSERT_TRUE(stream->send(text("last"), end_of_stream()));
    EXPECT_TRUE(stream->local_closed());
    EXPECT_FALSE(stream->send(text("after end")).has_value());

    SendOptions explicit_id;
    explicit_id.correlation_id = 4242;
    auto other = client->open_stream();
    EXPECT_EQ(other->send(text("tagged"), explicit_id), std::optional<std::uint64_t>(4242));
}

TEST_F(ConnectionTest, PingMeasuresRoundTrip) {
    start_server();
    auto client = connect_client();
    std::optional<std::error_code> result;
    std::chrono::microseconds rtt{-1};
    client->ping([&](std::error_code error, std::chrono::microseconds measured) {
        result = error;
        rtt = measured;
    });
    ASSERT_TRUE(wait([&] { return result.has_value(); }));
    EXPECT_FALSE(*result);
    EXPECT_GE(rtt.count(), 0);
    EXPECT_EQ(server_connections[0]->stats().heartbeats_received, 1u);
    EXPECT_EQ(client->stats().heartbeats_received, 1u);
}

}  // namespace
