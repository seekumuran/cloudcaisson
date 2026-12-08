// Credit-based flow control, fragmentation and backpressure, including stress tests that
// pit fast producers against slow consumers over real loopback TCP.

#include "blackbox/wire/connection.hpp"

#include "blackbox/wire/crc32c.hpp"
#include "wire_test_support.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstring>
#include <memory>
#include <random>
#include <string>

namespace {

using namespace blackbox::wire;
using namespace std::chrono_literals;
using blackbox::wire::testing::bytes_of;

constexpr auto kTimeout = 30s;

// ------------------------------------------------------------------------------ frame rules

FrameHeader credit_header(std::uint32_t stream, std::uint64_t increment) {
    FrameHeader header;
    header.flags = FrameFlag::credit;
    header.stream_id = stream;
    header.correlation_id = increment;
    return header;
}

TEST(FlowFrames, CreditFramesRoundTrip) {
    for (const std::uint32_t stream : {0u, 7u}) {
        const EncodedFrame frame = encode_frame(credit_header(stream, 4096), {});
        ASSERT_TRUE(frame.ok()) << to_string(frame.error);
        const DecodeResult decoded = decode_frame(frame.bytes.bytes());
        ASSERT_EQ(decoded.status, DecodeStatus::frame);
        EXPECT_TRUE(decoded.frame.header.flags.has(FrameFlag::credit));
        EXPECT_EQ(decoded.frame.header.correlation_id, 4096u);
        EXPECT_EQ(decoded.frame.header.stream_id, stream);
    }
}

TEST(FlowFrames, CreditAndMoreRules) {
    FrameHeader with_response = credit_header(0, 1);
    with_response.flags |= FrameFlag::response;
    EXPECT_EQ(encode_frame(with_response, {}).error, WireError::invalid_flags);
    EXPECT_EQ(encode_frame(credit_header(0, 1), bytes_of("x")).error, WireError::invalid_credit);
    EXPECT_EQ(encode_frame(credit_header(0, 0), {}).error, WireError::invalid_credit);
    EXPECT_EQ(encode_frame(credit_header(0, std::uint64_t{kMaxWindow} + 1), {}).error, WireError::invalid_credit);
    EXPECT_TRUE(encode_frame(credit_header(0, kMaxWindow), {}).ok());

    FrameHeader fragment;
    fragment.stream_id = 1;
    fragment.flags = FrameFlag::more | FrameFlag::response;
    EXPECT_TRUE(encode_frame(fragment, bytes_of("part")).ok());
    fragment.flags = FrameFlag::more | FrameFlag::end_of_stream;
    EXPECT_EQ(encode_frame(fragment, bytes_of("part")).error, WireError::invalid_flags);
    fragment.stream_id = 0;
    fragment.flags = FrameFlag::more | FrameFlag::heartbeat;
    EXPECT_EQ(encode_frame(fragment, {}).error, WireError::invalid_flags);

    // A credit frame whose payload length was tampered with is rejected by the decoder.
    const EncodedFrame original = encode_frame(credit_header(3, 10), {});
    std::vector<std::byte> tampered(original.bytes.bytes().begin(), original.bytes.bytes().end());
    tampered[19] = std::byte{1};
    const DecodeResult result = decode_frame(tampered);
    EXPECT_EQ(result.error, WireError::invalid_credit);
    EXPECT_EQ(result.error_offset, layout::kPayloadLength);
}

// ----------------------------------------------------------------------------- test harness

// Sequence-numbered, self-verifying payloads.
BufferSlice numbered(std::uint64_t sequence, std::size_t size) {
    std::vector<std::byte> bytes(std::max<std::size_t>(size, sizeof(sequence)));
    std::memcpy(bytes.data(), &sequence, sizeof(sequence));
    for (std::size_t i = sizeof(sequence); i < bytes.size(); ++i) {
        bytes[i] = static_cast<std::byte>((sequence * 31 + i) & 0xFFu);
    }
    return BufferSlice::adopt(std::move(bytes));
}

std::uint64_t sequence_of(const BufferSlice& payload) {
    std::uint64_t sequence = 0;
    std::memcpy(&sequence, payload.data(), sizeof(sequence));
    return sequence;
}

bool intact(const BufferSlice& payload, std::uint64_t expected_sequence, std::size_t expected_size) {
    if (payload.size() != std::max<std::size_t>(expected_size, sizeof(std::uint64_t)) ||
        sequence_of(payload) != expected_sequence) {
        return false;
    }
    const auto bytes = payload.bytes();
    for (std::size_t i = sizeof(std::uint64_t); i < bytes.size(); ++i) {
        if (bytes[i] != static_cast<std::byte>((expected_sequence * 31 + i) & 0xFFu)) {
            return false;
        }
    }
    return true;
}

// Sends `total` messages as fast as backpressure allows: it stops when the stream is not
// writable and resumes from on_writable.
struct Producer {
    std::shared_ptr<Stream> stream;
    std::size_t total;
    std::function<std::size_t(std::size_t)> size_of;
    std::size_t sent{0};
    std::size_t pauses{0};
    std::size_t max_queued{0};

    void start() {
        stream->on_writable([this](Stream&) { pump(); });
        pump();
    }
    void pump() {
        while (sent < total && stream->writable()) {
            SendOptions options;
            options.end_of_stream = sent + 1 == total;
            const auto result = stream->send(numbered(sent, size_of(sent)), options);
            ASSERT_TRUE(result.has_value()) << "send failed for message " << sent;
            ++sent;
            max_queued = std::max(max_queued, stream->queued_bytes());
        }
        if (sent < total) {
            ++pauses;
        }
    }
    [[nodiscard]] bool done() const { return sent == total; }
};

// Pull-mode consumer that takes at most `per_tick` messages every `interval`.
struct SlowConsumer {
    Reactor& reactor;
    std::shared_ptr<Stream> stream;
    std::size_t per_tick;
    std::chrono::milliseconds interval;
    std::vector<Message> received;
    bool ticking{false};
    bool paused{false};

    void start() {
        stream->on_readable([this](Stream&) { arm(); });
    }
    void arm() {
        if (ticking || paused) {
            return;
        }
        ticking = true;
        reactor.schedule_after(interval, [this] { tick(); });
    }
    void tick() {
        ticking = false;
        for (std::size_t i = 0; i < per_tick; ++i) {
            auto message = stream->receive();
            if (!message) {
                break;
            }
            received.push_back(std::move(*message));
        }
        if (stream->inbox_size() > 0) {
            arm();
        }
    }
    void resume() {
        paused = false;
        if (stream->inbox_size() > 0) {
            arm();
        }
    }
    [[nodiscard]] bool got_end() const { return !received.empty() && received.back().end_of_stream(); }
};

class FlowControlTest : public ::testing::Test {
protected:
    Reactor reactor;  // first: destroyed last
    std::shared_ptr<Server> server;
    std::vector<std::shared_ptr<Connection>> server_connections;
    std::function<void(const std::shared_ptr<Stream>&)> server_streams;

    void start_server(ConnectionOptions options) {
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

    std::shared_ptr<Connection> connect_client(ConnectionOptions options) {
        std::shared_ptr<Connection> client;
        Connection::connect(reactor, server->local_endpoint(), options,
                            [&](std::error_code error, std::shared_ptr<Connection> connection) {
                                EXPECT_FALSE(error) << error.message();
                                client = std::move(connection);
                            });
        EXPECT_TRUE(wait([&] { return client != nullptr && !server_connections.empty(); }));
        return client;
    }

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

    // Writes raw frames and waits for the server connection to close; returns its detail.
    std::string expect_protocol_error(const std::shared_ptr<TcpSocket>& raw, std::vector<std::byte> bytes) {
        auto owned = std::make_shared<std::vector<std::byte>>(std::move(bytes));
        std::optional<std::error_code> closed;
        server_connections.back()->on_close([&](std::error_code error) { closed = error; });
        raw->write({std::span<const std::byte>(*owned)}, [owned](std::error_code, std::size_t) {});
        EXPECT_TRUE(wait([&] { return closed.has_value(); }));
        EXPECT_EQ(closed, std::optional<std::error_code>(NetErrc::protocol_error));
        return server_connections.back()->close_detail();
    }
};

void append(std::vector<std::byte>& out, const FrameHeader& header, std::span<const std::byte> payload) {
    const EncodedFrame frame = encode_frame(header, payload);
    ASSERT_TRUE(frame.ok()) << to_string(frame.error);
    out.insert(out.end(), frame.bytes.bytes().begin(), frame.bytes.bytes().end());
}

// ------------------------------------------------------------------------------ fragmentation

TEST_F(FlowControlTest, MessagesAreFragmentedAndReassembled) {
    ConnectionOptions options;
    options.max_frame_payload = 1000;
    std::optional<Message> received;
    server_streams = [&](const std::shared_ptr<Stream>& stream) {
        stream->on_message([&](Stream&, const Message& message) { received = message; });
    };
    start_server(options);
    auto client = connect_client(options);
    auto stream = client->open_stream();
    SendOptions send;
    send.end_of_stream = true;
    const auto correlation = stream->send(numbered(42, 50'000), send);
    ASSERT_TRUE(correlation);
    ASSERT_TRUE(wait([&] { return received.has_value(); }));
    EXPECT_TRUE(intact(received->payload, 42, 50'000));
    EXPECT_EQ(received->correlation_id, *correlation);
    EXPECT_TRUE(received->end_of_stream());
    EXPECT_EQ(server_connections[0]->stats().messages_reassembled, 1u);
    ASSERT_TRUE(wait([&] { return client->pending_write_bytes() == 0; }));
    EXPECT_GE(client->stats().frames_sent - client->stats().credit_frames_sent, 50u);  // 50,000 bytes / 1,000
}

TEST_F(FlowControlTest, MessageLargerThanEveryWindowCompletes) {
    ConnectionOptions options;
    options.stream_window = kInitialWindow;
    options.connection_window = kInitialWindow;
    options.max_frame_payload = 8 * 1024;
    std::shared_ptr<Stream> server_stream;
    server_streams = [&](const std::shared_ptr<Stream>& stream) { server_stream = stream; };  // pull mode
    start_server(options);
    auto client = connect_client(options);
    auto stream = client->open_stream();
    ASSERT_TRUE(stream->send(numbered(7, 1 << 20)));
    ASSERT_TRUE(wait([&] { return server_stream && server_stream->inbox_size() == 1; }));
    const auto message = server_stream->receive();
    ASSERT_TRUE(message);
    EXPECT_TRUE(intact(message->payload, 7, 1 << 20));
    EXPECT_GT(client->stats().credit_frames_received, 10u) << "credit must flow during reassembly";
}

// ---------------------------------------------------------------- slow consumers (stress)

TEST_F(FlowControlTest, SlowConsumerSuspendsFastProducer) {
    ConnectionOptions options;
    options.stream_window = kInitialWindow;
    options.connection_window = 256 * 1024;
    options.stream_high_water = 32 * 1024;
    options.stream_low_water = 8 * 1024;
    options.max_frame_payload = 4 * 1024;
    options.send_high_water = 64 * 1024;
    options.send_low_water = 16 * 1024;
    constexpr std::size_t kMessages = 1500;
    constexpr std::size_t kSize = 2048;

    std::unique_ptr<SlowConsumer> consumer;
    server_streams = [&](const std::shared_ptr<Stream>& stream) {
        consumer = std::make_unique<SlowConsumer>(SlowConsumer{reactor, stream, 16, 1ms, {}});
        consumer->start();
    };
    start_server(options);
    auto client = connect_client(options);
    Producer producer{client->open_stream(), kMessages, [](std::size_t) { return kSize; }};
    producer.start();

    ASSERT_TRUE(wait([&] { return consumer && consumer->got_end(); }));
    ASSERT_EQ(consumer->received.size(), kMessages);
    for (std::size_t i = 0; i < kMessages; ++i) {
        ASSERT_TRUE(intact(consumer->received[i].payload, i, kSize)) << "message " << i;
    }

    const ConnectionStats& sender = client->stats();
    const ConnectionStats& receiver = server_connections[0]->stats();
    EXPECT_GT(producer.pauses, 0u) << "the producer never had to suspend";
    EXPECT_GT(sender.producer_suspensions, 0u);
    EXPECT_GT(sender.flow_control_stalls, 0u) << "the sender never ran out of credit";
    EXPECT_GT(receiver.credit_frames_sent, 5u);
    // The producer respected writable(): its queue never ran far past the high-water mark.
    EXPECT_LE(producer.max_queued, options.send_high_water + kSize);
    // Consumer memory stays bounded by high water + one window (+ the message that crossed it).
    EXPECT_LE(receiver.peak_stream_inbox_bytes, options.stream_high_water + options.stream_window + kHeaderSize + kSize);
    EXPECT_TRUE(wait([&] { return client->pending_write_bytes() == 0; }));
}

TEST_F(FlowControlTest, SlowStreamsDoNotThrottleFastStreams) {
    ConnectionOptions options;
    options.stream_window = kInitialWindow;
    options.connection_window = 4 * 1024 * 1024;
    options.stream_high_water = 16 * 1024;
    options.stream_low_water = 4 * 1024;
    options.send_high_water = 32 * 1024;
    options.send_low_water = 8 * 1024;
    constexpr std::size_t kStreams = 8;
    constexpr std::size_t kMessages = 300;
    constexpr std::size_t kSize = 1024;

    std::vector<std::unique_ptr<SlowConsumer>> slow;
    std::map<std::uint32_t, std::size_t> fast_counts;
    std::vector<std::uint32_t> finish_order;
    server_streams = [&](const std::shared_ptr<Stream>& stream) {
        const bool is_slow = ((stream->id() / 2) % 2) == 1;  // every other client stream
        stream->on_close([&](Stream& s, std::error_code error) {
            EXPECT_FALSE(error);
            finish_order.push_back(s.id());
        });
        if (is_slow) {
            slow.push_back(std::make_unique<SlowConsumer>(SlowConsumer{reactor, stream, 2, 1ms, {}}));
            slow.back()->start();
        } else {
            stream->on_message([&](Stream& s, const Message& message) {
                EXPECT_TRUE(intact(message.payload, fast_counts[s.id()]++, kSize));
                if (message.end_of_stream()) {
                    s.send({}, SendOptions{true, false, false, std::nullopt});
                }
            });
        }
    };
    start_server(options);
    auto client = connect_client(options);
    std::vector<std::unique_ptr<Producer>> producers;
    for (std::size_t i = 0; i < kStreams; ++i) {
        auto stream = client->open_stream();
        stream->on_message([](Stream& s, const Message& message) {
            if (message.end_of_stream() && !s.local_closed()) {
                s.send({}, SendOptions{true, false, false, std::nullopt});
            }
        });
        producers.push_back(std::make_unique<Producer>(Producer{stream, kMessages, [](std::size_t) { return kSize; }}));
        producers.back()->start();
    }
    // Fast streams finish (both directions closed) while slow consumers are still far behind.
    ASSERT_TRUE(wait([&] { return finish_order.size() >= kStreams / 2; }));
    for (std::size_t i = 0; i < kStreams / 2; ++i) {
        EXPECT_EQ(((finish_order[i] / 2) % 2), 0u) << "a slow stream finished before the fast ones";
    }
    for (const auto& consumer : slow) {
        EXPECT_LT(consumer->received.size(), kMessages);
        consumer->stream->on_message(nullptr);
    }
    // Let the slow consumers catch up, then close their streams too.
    for (const auto& consumer : slow) {
        consumer->per_tick = 1000;
    }
    ASSERT_TRUE(wait([&] {
        return std::all_of(slow.begin(), slow.end(), [](const auto& c) { return c->got_end(); });
    }));
    for (const auto& consumer : slow) {
        ASSERT_EQ(consumer->received.size(), kMessages);
        for (std::size_t i = 0; i < kMessages; ++i) {
            ASSERT_TRUE(intact(consumer->received[i].payload, i, kSize));
        }
    }
}

TEST_F(FlowControlTest, StreamWatermarksBoundTotalBufferedData) {
    ConnectionOptions options;
    options.stream_window = kInitialWindow;
    options.stream_high_water = 16 * 1024;
    options.stream_low_water = 4 * 1024;
    options.connection_window = 1024 * 1024;  // never the limit: buffering is bounded per stream
    constexpr std::size_t kStreams = 6;
    constexpr std::size_t kMessages = 100;  // ~104 KB per stream > high water + window (80 KB)
    constexpr std::size_t kSize = 1024;
    constexpr std::size_t kPerStreamBound = 16 * 1024 + kInitialWindow;

    std::vector<std::unique_ptr<SlowConsumer>> consumers;
    server_streams = [&](const std::shared_ptr<Stream>& stream) {
        consumers.push_back(std::make_unique<SlowConsumer>(SlowConsumer{reactor, stream, 1000, 1ms, {}, false, true}));
        consumers.back()->start();  // paused: nothing is consumed yet
    };
    start_server(options);
    auto client = connect_client(options);
    std::vector<std::unique_ptr<Producer>> producers;
    for (std::size_t i = 0; i < kStreams; ++i) {
        producers.push_back(
            std::make_unique<Producer>(Producer{client->open_stream(), kMessages, [](std::size_t) { return kSize; }}));
        producers.back()->start();
    }
    // With nothing consumed, every sender stalls on its own stream window.
    reactor.run_until([] { return false; }, 400ms);
    const auto& server_connection = server_connections[0];
    EXPECT_LE(server_connection->stats().peak_stream_inbox_bytes, kPerStreamBound);
    EXPECT_LE(server_connection->stats().peak_connection_inbox_bytes, kStreams * kPerStreamBound);
    EXPECT_LT(server_connection->inbox_bytes(), kStreams * kMessages * (kSize + kHeaderSize));
    EXPECT_GT(client->stats().flow_control_stalls, 0u);

    for (const auto& consumer : consumers) {
        consumer->resume();
    }
    ASSERT_TRUE(wait([&] {
        return consumers.size() == kStreams &&
               std::all_of(consumers.begin(), consumers.end(), [](const auto& c) { return c->got_end(); });
    }));
    for (const auto& consumer : consumers) {
        ASSERT_EQ(consumer->received.size(), kMessages);
    }
}

// Regression (docs/ARCHITECTURE.md, former known limitation 1): connection credit used to be
// withheld while the sum of all pull-mode inboxes was above a connection watermark, so a few
// idle streams starved every other stream. Reproduction from 2026-12-01 with default options:
// three idle streams (~1.33 MB buffered) stopped a healthy push stream at 687 of 1,000 messages.
TEST_F(FlowControlTest, IdleStreamsDoNotStallAHealthyPushStream) {
    const ConnectionOptions options;  // defaults, exactly as in the original reproduction
    constexpr std::size_t kIdleStreams = 4;
    constexpr std::size_t kIdleMessages = 600;  // 600 KB each: well past what a stream buffers
    constexpr std::size_t kHealthyMessages = 1000;
    constexpr std::size_t kSize = 1024;

    std::vector<std::shared_ptr<Stream>> idle;  // pull mode, never read until the very end
    std::size_t healthy_received = 0;
    bool healthy_intact = true;
    server_streams = [&](const std::shared_ptr<Stream>& stream) {
        if (idle.size() < kIdleStreams) {
            idle.push_back(stream);
            return;
        }
        stream->on_message([&](Stream&, const Message& message) {
            healthy_intact = healthy_intact && intact(message.payload, healthy_received, kSize);
            ++healthy_received;
        });
    };
    start_server(options);
    auto client = connect_client(options);

    std::vector<std::unique_ptr<Producer>> idle_producers;
    for (std::size_t i = 0; i < kIdleStreams; ++i) {
        idle_producers.push_back(std::make_unique<Producer>(
            Producer{client->open_stream(), kIdleMessages, [](std::size_t) { return kSize; }}));
        idle_producers.back()->start();
    }
    // Let the idle streams fill their inboxes until each one stops granting credit.
    const auto& server_connection = server_connections[0];
    ASSERT_TRUE(wait([&] { return server_connection->inbox_bytes() >= 3 * 400 * 1024; }))
        << "idle streams buffered only " << server_connection->inbox_bytes() << " bytes";
    reactor.run_until([] { return false; }, 100ms);
    ASSERT_GE(server_connection->inbox_bytes(), std::size_t{1024 * 1024})
        << "the scenario must exceed the old 1 MiB connection watermark";

    Producer healthy{client->open_stream(), kHealthyMessages, [](std::size_t) { return kSize; }};
    healthy.start();
    ASSERT_TRUE(wait([&] { return healthy_received == kHealthyMessages; }))
        << "healthy push stream stalled at " << healthy_received << " of " << kHealthyMessages;
    EXPECT_TRUE(healthy_intact);
    // The idle streams are still bounded by their own windows, and nothing was lost.
    for (const auto& stream : idle) {
        EXPECT_LE(stream->inbox_bytes(), options.stream_high_water + options.stream_window);
    }
    std::vector<std::unique_ptr<SlowConsumer>> drain;
    for (const auto& stream : idle) {
        drain.push_back(std::make_unique<SlowConsumer>(SlowConsumer{reactor, stream, 1000, 1ms, {}}));
        drain.back()->start();
        drain.back()->arm();
    }
    ASSERT_TRUE(wait([&] {
        return std::all_of(drain.begin(), drain.end(), [](const auto& c) { return c->got_end(); });
    }));
    for (const auto& consumer : drain) {
        ASSERT_EQ(consumer->received.size(), kIdleMessages);
    }
}

TEST_F(FlowControlTest, BidirectionalSlowConsumersDoNotDeadlock) {
    ConnectionOptions options;
    options.stream_window = kInitialWindow;
    options.connection_window = kInitialWindow;
    options.stream_high_water = 16 * 1024;
    options.stream_low_water = 4 * 1024;
    options.max_frame_payload = 2048;
    options.send_high_water = 32 * 1024;
    options.send_low_water = 8 * 1024;
    constexpr std::size_t kMessages = 400;
    constexpr std::size_t kSize = 4096;  // > max_frame_payload: every message is fragmented

    std::unique_ptr<SlowConsumer> server_consumer;
    std::unique_ptr<Producer> server_producer;
    server_streams = [&](const std::shared_ptr<Stream>& stream) {
        server_consumer = std::make_unique<SlowConsumer>(SlowConsumer{reactor, stream, 8, 1ms, {}});
        server_consumer->start();
        server_producer = std::make_unique<Producer>(Producer{stream, kMessages, [](std::size_t) { return kSize; }});
        server_producer->start();
    };
    start_server(options);
    auto client = connect_client(options);
    auto stream = client->open_stream();
    SlowConsumer client_consumer{reactor, stream, 8, 1ms, {}};
    client_consumer.start();
    Producer client_producer{stream, kMessages, [](std::size_t) { return kSize; }};
    client_producer.start();

    std::optional<std::error_code> closed;
    stream->on_close([&](Stream&, std::error_code error) { closed = error; });
    // Each side's stream finishes independently: the client's when it has sent everything and
    // drained its own inbox, the server's when its (slower) consumer has drained too.
    ASSERT_TRUE(wait([&] {
        return closed.has_value() && server_consumer && server_consumer->got_end() &&
               server_consumer->stream->finished();
    }));
    EXPECT_FALSE(*closed);
    ASSERT_EQ(client_consumer.received.size(), kMessages);
    ASSERT_EQ(server_consumer->received.size(), kMessages);
    for (std::size_t i = 0; i < kMessages; ++i) {
        ASSERT_TRUE(intact(client_consumer.received[i].payload, i, kSize));
        ASSERT_TRUE(intact(server_consumer->received[i].payload, i, kSize));
    }
    EXPECT_GT(client->stats().messages_reassembled, 0u);
}

TEST_F(FlowControlTest, RandomizedStress) {
    for (const std::uint64_t seed : {1ull, 2ull, 3ull}) {
        SCOPED_TRACE("seed " + std::to_string(seed));
        std::mt19937_64 rng(seed);
        auto pick = [&rng](std::size_t low, std::size_t high) {
            return std::uniform_int_distribution<std::size_t>(low, high)(rng);
        };
        ConnectionOptions options;
        options.max_frame_payload = static_cast<std::uint32_t>(pick(512, 16 * 1024));
        options.stream_window = static_cast<std::uint32_t>(pick(kInitialWindow, 512 * 1024));
        options.connection_window = static_cast<std::uint32_t>(pick(kInitialWindow, 1024 * 1024));
        options.stream_high_water = pick(4 * 1024, 128 * 1024);
        options.stream_low_water = options.stream_high_water / 4;
        options.send_high_water = pick(8 * 1024, 256 * 1024);
        options.send_low_water = options.send_high_water / 4;

        Reactor local_reactor;
        std::vector<std::unique_ptr<SlowConsumer>> consumers;
        std::error_code error;
        auto local_server = Server::listen(
            local_reactor, Endpoint{"127.0.0.1", 0}, options,
            [&](const std::shared_ptr<Connection>& connection) {
                connection->on_stream([&](const std::shared_ptr<Stream>& stream) {
                    consumers.push_back(std::make_unique<SlowConsumer>(
                        SlowConsumer{local_reactor, stream, pick(1, 32), std::chrono::milliseconds(pick(0, 2)), {}}));
                    consumers.back()->start();
                });
            },
            error);
        ASSERT_TRUE(local_server);
        std::shared_ptr<Connection> client;
        Connection::connect(local_reactor, local_server->local_endpoint(), options,
                            [&](std::error_code, std::shared_ptr<Connection> c) { client = std::move(c); });
        ASSERT_TRUE(local_reactor.run_until([&] { return client != nullptr; }, kTimeout));

        constexpr std::size_t kStreams = 4;
        constexpr std::size_t kMessages = 150;
        std::vector<std::vector<std::size_t>> sizes(kStreams);
        std::vector<std::unique_ptr<Producer>> producers;
        for (std::size_t s = 0; s < kStreams; ++s) {
            for (std::size_t m = 0; m < kMessages; ++m) {
                sizes[s].push_back(pick(0, 20'000));
            }
            producers.push_back(std::make_unique<Producer>(
                Producer{client->open_stream(), kMessages, [&sizes, s](std::size_t i) { return sizes[s][i]; }}));
            producers.back()->start();
        }
        ASSERT_TRUE(local_reactor.run_until(
            [&] {
                return consumers.size() == kStreams &&
                       std::all_of(consumers.begin(), consumers.end(), [](const auto& c) { return c->got_end(); });
            },
            kTimeout));
        for (const auto& consumer : consumers) {
            const std::size_t s = (consumer->stream->id() - 1) / 2;
            ASSERT_EQ(consumer->received.size(), kMessages);
            for (std::size_t m = 0; m < kMessages; ++m) {
                ASSERT_TRUE(intact(consumer->received[m].payload, m, sizes[s][m])) << "stream " << s << " message " << m;
            }
        }
        EXPECT_EQ(client->state(), ConnectionState::open);
        client->close();
        local_server->close();
    }
}

// ------------------------------------------------------------------------- producer API

TEST_F(FlowControlTest, WritableSignalsAndSendBufferLimit) {
    ConnectionOptions options;
    options.stream_window = kInitialWindow;
    options.stream_high_water = 4 * 1024;
    options.stream_low_water = 1024;
    options.send_high_water = 8 * 1024;
    options.send_low_water = 2 * 1024;
    options.send_buffer_limit = 32 * 1024;
    std::unique_ptr<SlowConsumer> consumer;
    server_streams = [&](const std::shared_ptr<Stream>& stream) {
        consumer = std::make_unique<SlowConsumer>(SlowConsumer{reactor, stream, 1000, 1ms, {}, false, true});
        consumer->start();
    };
    start_server(options);
    auto client = connect_client(options);
    auto stream = client->open_stream();
    int writable_events = 0;
    stream->on_writable([&](Stream&) { ++writable_events; });

    // Fill the window and the inbox; the stream's queue then grows until it is not writable.
    std::size_t sent = 0;
    ASSERT_TRUE(wait([&] {
        while (stream->writable()) {
            stream->send(numbered(sent++, 1024));
        }
        return client->stats().flow_control_stalls > 0;
    }));
    EXPECT_FALSE(stream->writable());
    // Each refill of the queue while credit still flowed is one suspension.
    EXPECT_GE(client->stats().producer_suspensions, 1u);

    // Ignoring writable(): sends succeed up to the hard limit, then are rejected.
    while (stream->send(numbered(sent, 1024))) {
        ++sent;
    }
    EXPECT_GE(client->stats().sends_rejected, 1u);
    EXPECT_LE(stream->queued_bytes(), options.send_buffer_limit);

    consumer->resume();
    ASSERT_TRUE(wait([&] { return writable_events >= 1 && consumer->received.size() == sent; }));
    EXPECT_TRUE(stream->writable());
    for (std::size_t i = 0; i < sent; ++i) {
        ASSERT_TRUE(intact(consumer->received[i].payload, i, 1024));
    }
}

TEST_F(FlowControlTest, OnReadableIsEdgeTriggeredAndFiresOnLateRegistration) {
    std::shared_ptr<Stream> server_stream;
    server_streams = [&](const std::shared_ptr<Stream>& stream) { server_stream = stream; };
    start_server({});
    auto client = connect_client({});
    auto stream = client->open_stream();
    for (int i = 0; i < 3; ++i) {
        stream->send(numbered(static_cast<std::uint64_t>(i), 64));
    }
    ASSERT_TRUE(wait([&] { return server_stream && server_stream->inbox_size() == 3; }));
    int fired = 0;
    server_stream->on_readable([&](Stream&) { ++fired; });  // already readable: fires once, deferred
    EXPECT_EQ(fired, 0);
    ASSERT_TRUE(wait([&] { return fired == 1; }));
    while (server_stream->receive()) {
    }
    stream->send(numbered(3, 64));
    stream->send(numbered(4, 64));
    ASSERT_TRUE(wait([&] { return server_stream->inbox_size() == 2; }));
    EXPECT_EQ(fired, 2) << "one event per empty -> non-empty transition";
}

// ------------------------------------------------------------------------- protocol faults

TEST_F(FlowControlTest, ExceedingTheStreamWindowIsAProtocolError) {
    ConnectionOptions options;
    options.stream_window = kInitialWindow;  // no bonus credit
    options.stream_high_water = 4 * 1024;    // credit pauses almost immediately
    std::shared_ptr<Stream> held;
    server_streams = [&](const std::shared_ptr<Stream>& stream) { held = stream; };  // never consumes
    start_server(options);
    auto raw = connect_raw();
    std::vector<std::byte> bytes;
    FrameHeader header;
    header.stream_id = 1;
    const std::vector<std::byte> payload(1000, std::byte{0x11});
    for (int i = 0; i < 80; ++i) {  // 80 * 1024 credit bytes > 64 KiB
        header.correlation_id = static_cast<std::uint64_t>(i + 1);
        append(bytes, header, payload);
    }
    const std::string detail = expect_protocol_error(raw, std::move(bytes));
    EXPECT_NE(detail.find("flow-control window of stream 1"), std::string::npos) << detail;
}

TEST_F(FlowControlTest, ExceedingTheConnectionWindowIsAProtocolError) {
    // Connection credit is returned as frames are accepted, so the only overrun a receiver can
    // prove is one that exceeds the window before any credit could have been granted: here a
    // single frame larger than the initial connection window.
    ConnectionOptions options;
    options.connection_window = kInitialWindow;
    std::shared_ptr<Stream> held;
    server_streams = [&](const std::shared_ptr<Stream>& stream) { held = stream; };
    start_server(options);
    auto raw = connect_raw();
    std::vector<std::byte> bytes;
    FrameHeader header;
    header.stream_id = 1;
    header.correlation_id = 1;
    const std::vector<std::byte> payload(kInitialWindow + 1024, std::byte{0x22});
    append(bytes, header, payload);
    const std::string detail = expect_protocol_error(raw, std::move(bytes));
    EXPECT_NE(detail.find("connection flow-control window"), std::string::npos) << detail;
}

TEST_F(FlowControlTest, CreditOverflowIsAProtocolError) {
    start_server({});
    auto raw = connect_raw();
    std::vector<std::byte> bytes;
    append(bytes, credit_header(0, kMaxWindow), {});
    const std::string detail = expect_protocol_error(raw, std::move(bytes));
    EXPECT_NE(detail.find("overflowed"), std::string::npos) << detail;
}

TEST_F(FlowControlTest, CreditForUnknownStreamsIsIgnored) {
    start_server({});
    auto raw = connect_raw();
    auto bytes = std::make_shared<std::vector<std::byte>>();
    append(*bytes, credit_header(99, 1000), {});
    bool written = false;
    raw->write({std::span<const std::byte>(*bytes)}, [&, bytes](std::error_code, std::size_t) { written = true; });
    ASSERT_TRUE(wait([&] { return written && server_connections[0]->stats().credit_frames_received == 1; }));
    reactor.run_once(20ms);
    EXPECT_EQ(server_connections[0]->state(), ConnectionState::open);
}

TEST_F(FlowControlTest, BrokenFragmentSequenceIsAProtocolError) {
    std::shared_ptr<Stream> held;
    server_streams = [&](const std::shared_ptr<Stream>& stream) { held = stream; };
    start_server({});
    auto raw = connect_raw();
    std::vector<std::byte> bytes;
    FrameHeader header;
    header.stream_id = 1;
    header.flags = FrameFlag::more;
    header.correlation_id = 5;
    append(bytes, header, bytes_of("first half"));
    header.correlation_id = 6;  // a different message before the first one finished
    header.flags = FrameFlags{};
    append(bytes, header, bytes_of("other"));
    const std::string detail = expect_protocol_error(raw, std::move(bytes));
    EXPECT_NE(detail.find("does not continue"), std::string::npos) << detail;
}

TEST_F(FlowControlTest, OversizedReassembledMessageIsAProtocolError) {
    ConnectionOptions server_options;
    server_options.max_message_bytes = 10'000;
    server_streams = [](const std::shared_ptr<Stream>& stream) {
        stream->on_message([](Stream&, const Message&) {});
    };
    start_server(server_options);
    ConnectionOptions client_options;
    client_options.max_frame_payload = 1000;
    auto client = connect_client(client_options);
    std::optional<std::error_code> closed;
    server_connections[0]->on_close([&](std::error_code error) { closed = error; });
    ASSERT_TRUE(client->open_stream()->send(numbered(1, 20'000)));
    ASSERT_TRUE(wait([&] { return closed.has_value(); }));
    EXPECT_EQ(*closed, NetErrc::protocol_error);
    EXPECT_NE(server_connections[0]->close_detail().find("max_message_bytes"), std::string::npos);
}

}  // namespace
