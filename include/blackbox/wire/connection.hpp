#pragma once

// Multiplexed CloudCaisson-RPC connections over one TCP socket, with credit-based flow control.
//
// Streams
//   - Each stream is an ordered, bidirectional sequence of messages. Streams opened by the
//     connecting side (client) use odd IDs, streams opened by the accepting side (server)
//     even IDs, both strictly increasing, so the two sides never collide.
//   - `end_of_stream` half-closes the sender's direction. A stream finishes when both
//     directions are closed, its frames are written and its inbox is drained; on_close
//     then reports no error.
//   - Messages are cut into frames of at most max_frame_payload bytes (`more` marks all
//     but the last) and reassembled by the receiver. Frames are written round-robin across
//     streams, so a stream with a deep queue or a huge message cannot starve the others.
//
// Flow control (credit)
//   - Every stream frame costs kHeaderSize + payload bytes of credit, against both a
//     per-stream and a per-connection send window. Both windows start at kInitialWindow;
//     receivers advertise larger windows (stream_window / connection_window) with credit
//     frames and return credit as data is consumed.
//   - A sender never exceeds its windows: when credit runs out, the stream's frames wait
//     (the stream is "blocked") until credit arrives. A peer that exceeds a window it was
//     granted is a protocol error.
//
// Backpressure
//   - Consumer side: without an on_message handler, a stream is in pull mode. Complete
//     messages queue in the stream's inbox (a ring buffer) and are taken with receive();
//     on_readable fires when the inbox goes from empty to non-empty. When the inbox reaches
//     stream_high_water bytes, the receiver stops returning credit for that stream; it
//     resumes once the inbox drains to stream_low_water. A fast producer therefore stalls
//     automatically behind a slow consumer, and a stream's inbox memory stays bounded by
//     roughly stream_high_water + stream_window. Connection-level credit is returned as soon
//     as a frame is accepted, so idle streams never hold back other streams; the connection
//     window bounds only bytes in flight. With on_message set (push mode), each message is
//     consumed as soon as the handler returns.
//   - Producer side: writable() is false once a stream's queued bytes reach
//     send_high_water; on_writable fires when they fall back to send_low_water. send()
//     rejects a message that would grow a non-empty queue beyond send_buffer_limit.
//
// Graceful draining
//   drain(timeout): send GOAWAY naming the last peer stream processed, stop opening streams,
//   drop frames for any newer peer stream (the GOAWAY already told the peer it was not
//   processed), let active streams finish, flush all writes, send FIN, then close once the
//   peer's FIN arrives. If that does not complete within `timeout`, the connection is
//   force-closed with timed_out. Nothing is written after FIN.
//   On receiving GOAWAY, a connection stops opening streams, fails its own streams above the
//   named ID with NetErrc::going_away (they were never processed: safe to retry elsewhere),
//   and drains itself, bounded by the peer's drain timeout.
//
// Protocol violations (malformed frames, frames on streams the peer never opened or after
// its end_of_stream, broken fragment sequences, window overruns) close the connection with
// NetErrc::protocol_error.
//
// All methods must be called on the reactor thread.

#include "blackbox/wire/buffer_slice.hpp"
#include "blackbox/wire/frame.hpp"
#include "blackbox/wire/frame_decoder.hpp"
#include "blackbox/wire/net.hpp"
#include "blackbox/wire/ring_buffer.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <system_error>
#include <vector>

namespace blackbox::wire {

struct SendOptions {
    bool end_of_stream{false};
    bool response{false};
    bool error{false};  ///< Requires response.
    /// Correlation ID to send; when absent the connection assigns the next unused one.
    std::optional<std::uint64_t> correlation_id;
};

struct Message {
    std::uint32_t stream_id{0};
    std::uint64_t correlation_id{0};
    FrameFlags flags;
    BufferSlice payload;

    [[nodiscard]] bool end_of_stream() const noexcept { return flags.has(FrameFlag::end_of_stream); }
    [[nodiscard]] bool response() const noexcept { return flags.has(FrameFlag::response); }
    [[nodiscard]] bool error() const noexcept { return flags.has(FrameFlag::error); }
};

enum class ConnectionRole : std::uint8_t { client, server };
enum class ConnectionState : std::uint8_t {
    open,
    draining,  ///< No new streams; waiting for active streams to finish.
    closing,   ///< FIN sent; waiting for the peer's FIN.
    closed,
};

/// Completion for a TransportUpgrade: an error, or the transport to run the connection over.
using UpgradeDone = std::function<void(std::error_code, std::shared_ptr<Transport>)>;

/// Runs on every freshly connected (client) or accepted (server) TCP socket before the
/// CloudCaisson-RPC connection starts: the integration point for security handshakes such as
/// TLS. It must eventually call `done` once, with an error or with the transport to use
/// (the socket itself, or a Transport wrapping it). Calls after the upgrade timed out are
/// ignored and the late transport is closed.
using TransportUpgrade = std::function<void(std::shared_ptr<TcpSocket> socket, ConnectionRole role, UpgradeDone done)>;

struct ConnectionOptions {
    TransportUpgrade upgrade;                          ///< Empty: plain TCP.
    std::chrono::milliseconds upgrade_timeout{10'000}; ///< The socket is closed if the upgrade takes longer.
    DecoderLimits limits{};                     ///< Inbound frame limits.
    std::size_t read_chunk_size{64 * 1024};
    std::size_t max_concurrent_streams{256};    ///< Peer-initiated streams open at once.
    std::size_t max_frames_per_write{64};       ///< Frames gathered into one socket write.
    std::size_t max_bytes_per_write{512 * 1024};

    // Fragmentation. max_frame_payload is clamped to [1, kInitialWindow - kHeaderSize] so a
    // frame always fits an initial window; peers must accept frames of this size.
    std::uint32_t max_frame_payload{16 * 1024};
    std::size_t max_message_bytes{16u * 1024u * 1024u};  ///< Largest message sent or reassembled.

    // Receive windows advertised to the peer (clamped to [kInitialWindow, kMaxWindow]).
    std::uint32_t stream_window{256 * 1024};
    std::uint32_t connection_window{1024 * 1024};

    // Consumer backpressure watermarks, in credit bytes of queued inbox messages, per stream.
    // Inbox memory is bounded by about max_concurrent_streams x (stream_high_water +
    // stream_window); the connection window only bounds bytes in flight.
    std::size_t stream_high_water{256 * 1024};
    std::size_t stream_low_water{64 * 1024};

    // Producer backpressure, in queued payload bytes per stream.
    std::size_t send_high_water{1024 * 1024};
    std::size_t send_low_water{256 * 1024};
    std::size_t send_buffer_limit{16u * 1024u * 1024u};
};

struct ConnectionStats {
    std::uint64_t frames_sent{0};
    std::uint64_t frames_received{0};
    std::uint64_t bytes_sent{0};
    std::uint64_t bytes_received{0};
    std::uint64_t streams_opened{0};          ///< Locally initiated.
    std::uint64_t streams_accepted{0};        ///< Peer initiated and accepted.
    std::uint64_t streams_refused{0};         ///< Peer initiated and refused.
    std::uint64_t frames_dropped{0};          ///< Frames for finished, refused or post-GOAWAY streams.
    std::uint64_t goaways_sent{0};
    std::uint64_t goaways_received{0};
    std::uint64_t heartbeats_received{0};
    std::uint64_t credit_frames_sent{0};
    std::uint64_t credit_frames_received{0};
    std::uint64_t flow_control_stalls{0};     ///< Times a stream with queued data had no credit to send.
    std::uint64_t producer_suspensions{0};    ///< Times a stream stopped being writable().
    std::uint64_t sends_rejected{0};          ///< send() calls refused by send_buffer_limit.
    std::uint64_t messages_reassembled{0};    ///< Received messages that arrived in several fragments.
    std::size_t peak_stream_inbox_bytes{0};
    std::size_t peak_connection_inbox_bytes{0};
};

class Connection;

namespace detail {
struct OutboundFrame {
    std::array<std::byte, kHeaderSize> header{};
    BufferSlice payload;
};
struct OutboundMessage {
    BufferSlice payload;
    std::size_t offset{0};  ///< Payload bytes already cut into frames.
    FrameFlags flags;       ///< Flags of the final fragment.
    std::uint64_t correlation_id{0};
};
struct InboxEntry {
    Message message;
    std::size_t cost{0};  ///< Credit bytes the message consumed (headers + payload of all fragments).
};
struct PartialMessage {
    std::uint64_t correlation_id{0};
    FrameFlags kind;  ///< response/error bits every fragment must repeat.
    std::vector<BufferSlice> fragments;
    std::size_t bytes{0};
    std::size_t cost{0};
};
}  // namespace detail

class Stream : public std::enable_shared_from_this<Stream> {
public:
    using MessageHandler = std::function<void(Stream&, const Message&)>;
    using CloseHandler = std::function<void(Stream&, std::error_code)>;
    using EventHandler = std::function<void(Stream&)>;

    [[nodiscard]] std::uint32_t id() const noexcept { return id_; }
    [[nodiscard]] bool locally_initiated() const noexcept { return local_; }
    [[nodiscard]] bool local_closed() const noexcept { return local_closed_; }
    [[nodiscard]] bool remote_closed() const noexcept { return remote_closed_; }
    [[nodiscard]] bool finished() const noexcept { return finished_; }

    /// Queues one message. Returns its correlation ID, or nullopt if the stream or
    /// connection can no longer send, the message exceeds max_message_bytes or the
    /// send_buffer_limit, or the flags are invalid.
    std::optional<std::uint64_t> send(BufferSlice payload, const SendOptions& options = {});
    /// Sends a response carrying `request.correlation_id`.
    std::optional<std::uint64_t> reply(const Message& request, BufferSlice payload, bool end_of_stream = true);
    /// Sends an error response (response | error | end_of_stream).
    std::optional<std::uint64_t> reply_error(const Message& request, BufferSlice payload);

    /// Push mode: the handler receives each message, which counts as consumed on return.
    void on_message(MessageHandler handler) { on_message_ = std::move(handler); }
    void on_close(CloseHandler handler) { on_close_ = std::move(handler); }

    // ---- pull mode (no on_message handler) ----
    /// Takes the oldest message from the inbox, returning its credit to the flow-control window.
    std::optional<Message> receive();
    /// Fires when the inbox goes from empty to non-empty (and once on registration if it is
    /// already non-empty). Drain with receive() until it returns nullopt.
    void on_readable(EventHandler handler);
    [[nodiscard]] std::size_t inbox_size() const noexcept { return inbox_.size(); }
    [[nodiscard]] std::size_t inbox_bytes() const noexcept { return inbox_bytes_; }

    // ---- producer backpressure ----
    /// False once queued_bytes() reaches send_high_water (or the stream cannot send).
    [[nodiscard]] bool writable() const noexcept;
    /// Fires when a stream that stopped being writable drains to send_low_water.
    void on_writable(EventHandler handler) { on_writable_ = std::move(handler); }
    /// Payload bytes queued but not yet written to the socket.
    [[nodiscard]] std::size_t queued_bytes() const noexcept { return queued_bytes_; }
    /// Remaining credit the peer granted for this stream.
    [[nodiscard]] std::uint64_t send_window() const noexcept { return send_window_; }

private:
    friend class Connection;
    Stream(std::weak_ptr<Connection> connection, std::uint32_t id, bool local) noexcept
        : connection_(std::move(connection)), id_(id), local_(local) {}

    std::weak_ptr<Connection> connection_;
    std::uint32_t id_;
    bool local_;
    bool local_closed_{false};
    bool remote_closed_{false};
    bool finished_{false};

    // Sending.
    bool scheduled_{false};       ///< In the connection's ready list.
    bool credit_blocked_{false};  ///< Has data but no credit.
    bool write_blocked_{false};   ///< Producer told to stop (queued >= send_high_water).
    bool first_frame_written_{false};
    bool bonus_credit_pending_{false};
    std::size_t in_flight_{0};
    std::size_t queued_bytes_{0};
    std::uint64_t send_window_{kInitialWindow};
    std::deque<detail::OutboundMessage> outbound_;

    // Receiving.
    std::uint64_t receive_window_{kInitialWindow};  ///< Credit the peer may still use.
    std::uint64_t unreturned_credit_{0};
    bool credit_paused_{false};
    RingBuffer<detail::InboxEntry> inbox_;
    std::size_t inbox_bytes_{0};
    std::optional<detail::PartialMessage> partial_;

    MessageHandler on_message_;
    CloseHandler on_close_;
    EventHandler on_readable_;
    EventHandler on_writable_;
};

class Connection : public std::enable_shared_from_this<Connection> {
public:
    using StreamHandler = std::function<void(const std::shared_ptr<Stream>&)>;
    using CloseHandler = std::function<void(std::error_code)>;
    using PingHandler = std::function<void(std::error_code, std::chrono::microseconds)>;
    using ConnectHandler = std::function<void(std::error_code, std::shared_ptr<Connection>)>;

    /// Wraps a connected transport. Call start() after installing handlers.
    [[nodiscard]] static std::shared_ptr<Connection> create(std::shared_ptr<Transport> transport, ConnectionRole role,
                                                            ConnectionOptions options = {});
    /// Connects over TCP, runs options.upgrade (if any), creates a client connection and
    /// starts it. Upgrade failures are reported with the upgrade's error code.
    static void connect(Reactor& reactor, const Endpoint& remote, ConnectionOptions options, ConnectHandler handler);

    ~Connection();
    Connection(const Connection&) = delete;
    Connection& operator=(const Connection&) = delete;

    /// Begins reading and advertises this side's connection window.
    void start();

    /// Opens a locally initiated stream; nullptr unless the connection is open.
    [[nodiscard]] std::shared_ptr<Stream> open_stream();
    /// Handler for peer-initiated streams (install stream handlers inside it). Without
    /// one, peer streams are refused.
    void on_stream(StreamHandler handler) { on_stream_ = std::move(handler); }
    /// Adds a handler run once when the connection closes: no error for a graceful close.
    void on_close(CloseHandler handler) { close_handlers_.push_back(std::move(handler)); }

    /// Sends a heartbeat; the handler receives the round-trip time.
    void ping(PingHandler handler);
    /// Graceful shutdown (see the header comment). `on_drained` runs when the connection
    /// has closed: no error if drained gracefully, timed_out if forced.
    void drain(std::chrono::milliseconds timeout, CloseHandler on_drained = {});
    /// Abortive close; every active stream's on_close receives `reason`.
    void close(std::error_code reason = make_error_code(NetErrc::connection_closed));

    [[nodiscard]] ConnectionState state() const noexcept { return state_; }
    [[nodiscard]] ConnectionRole role() const noexcept { return role_; }
    [[nodiscard]] const ConnectionOptions& options() const noexcept { return options_; }
    [[nodiscard]] std::size_t active_streams() const noexcept { return streams_.size(); }
    /// Payload bytes queued on all streams plus bytes currently being written.
    [[nodiscard]] std::size_t pending_write_bytes() const noexcept { return queued_payload_bytes_ + in_flight_bytes_; }
    /// Remaining connection-level credit the peer granted.
    [[nodiscard]] std::uint64_t send_window() const noexcept { return send_window_; }
    /// Credit bytes held in pull-mode inboxes across all streams.
    [[nodiscard]] std::size_t inbox_bytes() const noexcept { return inbox_bytes_; }
    [[nodiscard]] const ConnectionStats& stats() const noexcept { return stats_; }
    /// Why the connection closed (e.g. the frame error that caused a protocol_error).
    [[nodiscard]] const std::string& close_detail() const noexcept { return close_detail_; }
    /// The last stream ID named in the peer's GOAWAY, once one has arrived.
    [[nodiscard]] std::optional<std::uint32_t> peer_goaway_last_stream() const noexcept {
        return peer_goaway_last_stream_;
    }
    [[nodiscard]] std::error_code close_reason() const noexcept { return close_reason_; }

private:
    friend class Stream;

    struct InFlight {
        detail::OutboundFrame frame;
        std::uint32_t stream_id;
        bool owned_by_stream;
    };
    struct PendingPing {
        std::chrono::steady_clock::time_point sent;
        PingHandler handler;
    };

    Connection(std::shared_ptr<Transport> socket, ConnectionRole role, ConnectionOptions options);
    [[nodiscard]] std::shared_ptr<Stream> make_stream(std::uint32_t id, bool local);

    // Sending.
    std::optional<std::uint64_t> send_on(Stream& stream, BufferSlice payload, const SendOptions& options);
    void enqueue_control(FrameFlags flags, std::uint32_t stream_id, std::uint64_t correlation_id, BufferSlice payload,
                         bool flow_controlled);
    void enqueue_credit(std::uint32_t stream_id, std::uint64_t increment);
    void schedule(Stream& stream);
    void flush();
    bool cut_frame(Stream& stream);
    void on_write(std::error_code error, std::size_t bytes);
    void notify_writable();
    [[nodiscard]] bool outbound_idle() const noexcept;

    // Receiving.
    void read_next();
    void on_read(std::error_code error, std::size_t bytes, std::vector<std::byte> storage);
    void on_peer_eof();
    void handle_frame(Frame frame);
    void handle_credit(const FrameHeader& header);
    void handle_goaway(const FrameHeader& header);
    void send_goaway();
    /// Removes a stream that will never complete and reports `reason` to its close handler.
    void abandon_stream(const std::shared_ptr<Stream>& stream, std::error_code reason);
    // By value: callers may pass the map entry itself, which finishing a stream erases.
    void receive_fragment(std::shared_ptr<Stream> stream, Frame frame, std::size_t cost);
    void deliver(std::shared_ptr<Stream> stream, Message message, std::size_t cost);
    void consumed(Stream& stream, std::size_t cost);
    void return_stream_credit(Stream& stream);
    void return_connection_credit();

    // Lifecycle.
    void maybe_finish_stream(std::shared_ptr<Stream> stream);
    void maybe_complete_close();
    void terminate(std::error_code reason, std::string detail);
    [[nodiscard]] bool is_local_id(std::uint32_t id) const noexcept;

    Reactor& reactor_;
    std::shared_ptr<Transport> socket_;
    ConnectionRole role_;
    ConnectionOptions options_;
    FrameDecoder decoder_;
    ConnectionState state_{ConnectionState::open};
    bool started_{false};
    bool reading_{false};
    bool peer_eof_{false};
    bool fin_sent_{false};
    bool write_in_progress_{false};

    std::map<std::uint32_t, std::shared_ptr<Stream>> streams_;
    std::size_t peer_streams_open_{0};
    std::uint64_t next_local_stream_id_;
    std::uint32_t last_peer_stream_id_{0};
    std::optional<std::uint32_t> peer_goaway_last_stream_;
    std::uint64_t next_correlation_id_{1};

    // Sending state.
    std::deque<detail::OutboundFrame> control_queue_;  ///< Credit and heartbeats: never flow controlled.
    std::deque<detail::OutboundFrame> refusal_queue_;  ///< Stream refusals: connection-level credit.
    std::deque<std::uint32_t> ready_streams_;
    std::vector<InFlight> in_flight_;
    std::size_t queued_payload_bytes_{0};
    std::size_t in_flight_bytes_{0};
    std::uint64_t send_window_{kInitialWindow};

    // Receiving state.
    std::uint64_t receive_window_{kInitialWindow};
    std::uint64_t unreturned_credit_{0};
    std::size_t inbox_bytes_{0};  ///< Sum of the streams' inboxes (statistics only).

    std::map<std::uint64_t, PendingPing> pings_;
    std::optional<TimerId> drain_timer_;
    StreamHandler on_stream_;
    std::vector<CloseHandler> close_handlers_;
    std::vector<CloseHandler> drain_handlers_;
    std::error_code close_reason_;
    std::string close_detail_;
    ConnectionStats stats_;
};

/// Accepts connections and drains them together.
class Server : public std::enable_shared_from_this<Server> {
public:
    using ConnectionHandler = std::function<void(const std::shared_ptr<Connection>&)>;
    using DrainHandler = std::function<void(std::error_code)>;

    /// Listens on `local`; `on_connection` runs for each accepted connection before it
    /// starts (install on_stream there). Returns nullptr and sets `error` on failure.
    [[nodiscard]] static std::shared_ptr<Server> listen(Reactor& reactor, const Endpoint& local, ConnectionOptions options,
                                                        ConnectionHandler on_connection, std::error_code& error);
    ~Server();
    Server(const Server&) = delete;
    Server& operator=(const Server&) = delete;

    [[nodiscard]] Endpoint local_endpoint() const { return local_endpoint_; }
    [[nodiscard]] std::size_t connection_count() const noexcept { return connections_.size(); }
    [[nodiscard]] bool accepting() const noexcept { return accepting_; }
    /// Accepted sockets whose transport upgrade failed or timed out (they never became connections).
    [[nodiscard]] std::uint64_t upgrade_failures() const noexcept { return upgrade_failures_; }
    [[nodiscard]] std::error_code last_upgrade_error() const noexcept { return last_upgrade_error_; }

    /// Stops accepting and drains every connection. `on_drained` runs once all connections
    /// have closed: no error if all drained gracefully, timed_out if any was forced.
    void drain(std::chrono::milliseconds timeout, DrainHandler on_drained);
    /// Stops accepting and closes every connection abortively.
    void close();

private:
    Server(Reactor& reactor, std::shared_ptr<TcpListener> listener, ConnectionOptions options,
           ConnectionHandler on_connection);
    void accept_next();
    void adopt(std::shared_ptr<Transport> transport);
    void on_connection_closed(Connection* connection, std::error_code reason);
    void finish_drain_if_done();

    Reactor& reactor_;
    std::shared_ptr<TcpListener> listener_;
    Endpoint local_endpoint_;
    ConnectionOptions options_;
    ConnectionHandler on_connection_;
    std::map<Connection*, std::shared_ptr<Connection>> connections_;
    bool accepting_{true};
    bool draining_{false};
    bool drain_forced_{false};
    std::vector<DrainHandler> drain_handlers_;
    std::uint64_t upgrade_failures_{0};
    std::error_code last_upgrade_error_;
};

}  // namespace blackbox::wire
