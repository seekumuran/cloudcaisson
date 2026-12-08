#include "blackbox/wire/connection.hpp"

#include <algorithm>
#include <cstring>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace blackbox::wire {

namespace {

constexpr std::uint64_t kMaxStreamId = 0xFFFF'FFFFu;
constexpr auto kEndOfStreamBit = static_cast<unsigned>(FrameFlag::end_of_stream);
constexpr auto kMessageKindBits = static_cast<unsigned>(FrameFlag::response) | static_cast<unsigned>(FrameFlag::error);

BufferSlice text_payload(std::string_view text) {
    std::vector<std::byte> bytes(text.size());
    std::transform(text.begin(), text.end(), bytes.begin(), [](char c) { return static_cast<std::byte>(c); });
    return BufferSlice::adopt(std::move(bytes));
}

std::error_code abort_reason(std::error_code reason) {
    return reason ? reason : make_error_code(NetErrc::connection_closed);
}

ConnectionOptions normalized(ConnectionOptions options) {
    options.max_frame_payload =
        std::clamp<std::uint32_t>(options.max_frame_payload, 1, kInitialWindow - static_cast<std::uint32_t>(kHeaderSize));
    options.stream_window = std::clamp(options.stream_window, kInitialWindow, kMaxWindow);
    options.connection_window = std::clamp(options.connection_window, kInitialWindow, kMaxWindow);
    options.stream_low_water = std::min(options.stream_low_water, options.stream_high_water);
    options.send_low_water = std::min(options.send_low_water, options.send_high_water);
    options.max_frames_per_write = std::max<std::size_t>(options.max_frames_per_write, 1);
    options.read_chunk_size = std::max(options.read_chunk_size, kHeaderSize);
    return options;
}

FrameFlags message_kind(FrameFlags flags) {
    return FrameFlags::from_bits(static_cast<std::uint8_t>(flags.bits() & kMessageKindBits));
}

// Runs options.upgrade on `socket` (or passes the socket through when there is none) and
// calls `done` exactly once: with the upgraded transport, the upgrade's error, timed_out,
// or invalid_argument if the hook reported success without a transport.
void run_upgrade(Reactor& reactor, std::shared_ptr<TcpSocket> socket, ConnectionRole role,
                 const ConnectionOptions& options, UpgradeDone done) {
    if (!options.upgrade) {
        done({}, std::move(socket));
        return;
    }
    struct State {
        UpgradeDone done;
        bool finished{false};
        TimerId timer{0};
    };
    auto state = std::make_shared<State>();
    state->done = std::move(done);
    state->timer = reactor.schedule_after(options.upgrade_timeout, [state, socket] {
        if (state->finished) {
            return;
        }
        state->finished = true;
        socket->close();
        state->done(NetErrc::timed_out, nullptr);
    });
    options.upgrade(socket, role, [state, socket, &reactor](std::error_code error, std::shared_ptr<Transport> transport) {
        if (state->finished) {
            if (transport) {
                transport->close();  // too late: the upgrade already timed out (or reported twice)
            }
            return;
        }
        state->finished = true;
        reactor.cancel_timer(state->timer);
        if (!error && !transport) {
            error = NetErrc::invalid_argument;
        }
        if (error) {
            if (transport) {
                transport->close();
            }
            socket->close();
        }
        state->done(error, error ? nullptr : std::move(transport));
    });
}

}  // namespace

// ---------------------------------------------------------------------------------------- Stream

std::optional<std::uint64_t> Stream::send(BufferSlice payload, const SendOptions& options) {
    const auto connection = connection_.lock();
    if (!connection) {
        return std::nullopt;
    }
    return connection->send_on(*this, std::move(payload), options);
}

std::optional<std::uint64_t> Stream::reply(const Message& request, BufferSlice payload, bool end_of_stream) {
    SendOptions options;
    options.response = true;
    options.end_of_stream = end_of_stream;
    options.correlation_id = request.correlation_id;
    return send(std::move(payload), options);
}

std::optional<std::uint64_t> Stream::reply_error(const Message& request, BufferSlice payload) {
    SendOptions options;
    options.response = true;
    options.error = true;
    options.end_of_stream = true;
    options.correlation_id = request.correlation_id;
    return send(std::move(payload), options);
}

std::optional<Message> Stream::receive() {
    if (inbox_.empty()) {
        return std::nullopt;
    }
    detail::InboxEntry entry = inbox_.pop();
    inbox_bytes_ -= std::min(inbox_bytes_, entry.cost);
    if (const auto connection = connection_.lock()) {
        connection->consumed(*this, entry.cost);
    }
    return std::move(entry.message);
}

void Stream::on_readable(EventHandler handler) {
    on_readable_ = std::move(handler);
    if (!on_readable_ || inbox_.empty()) {
        return;
    }
    if (const auto connection = connection_.lock()) {
        connection->reactor_.post([weak = weak_from_this()] {
            const auto self = weak.lock();
            if (self && self->on_readable_ && !self->inbox_.empty()) {
                self->on_readable_(*self);
            }
        });
    }
}

bool Stream::writable() const noexcept {
    const auto connection = connection_.lock();
    if (!connection || finished_ || local_closed_) {
        return false;
    }
    const ConnectionState state = connection->state();
    if (state == ConnectionState::closed || state == ConnectionState::closing) {
        return false;
    }
    return queued_bytes_ < connection->options().send_high_water;
}

// ------------------------------------------------------------------------------------ Connection

Connection::Connection(std::shared_ptr<Transport> socket, ConnectionRole role, ConnectionOptions options)
    : reactor_(socket->reactor()),
      socket_(std::move(socket)),
      role_(role),
      options_(normalized(options)),
      decoder_(options_.limits),
      next_local_stream_id_(role == ConnectionRole::client ? 1 : 2) {}

Connection::~Connection() {
    // A handler that captures its own stream (stream->on_message([stream] ...)) keeps that
    // stream alive through a cycle: the stream owns the handler. terminate() and stream
    // completion break such cycles by dropping the handlers; a connection destroyed while
    // streams are still open must do the same, or those streams leak. Handlers are discarded,
    // never invoked, here.
    for (auto& [id, stream] : streams_) {
        stream->on_message_ = nullptr;
        stream->on_readable_ = nullptr;
        stream->on_writable_ = nullptr;
        stream->on_close_ = nullptr;
    }
    if (socket_) {
        socket_->close();
    }
}

std::shared_ptr<Connection> Connection::create(std::shared_ptr<Transport> socket, ConnectionRole role,
                                               ConnectionOptions options) {
    return std::shared_ptr<Connection>(new Connection(std::move(socket), role, options));
}

void Connection::connect(Reactor& reactor, const Endpoint& remote, ConnectionOptions options, ConnectHandler handler) {
    TcpSocket::connect(reactor, remote,
                       [&reactor, options, handler = std::move(handler)](std::error_code error,
                                                                         std::shared_ptr<TcpSocket> socket) {
                           if (error) {
                               handler(error, nullptr);
                               return;
                           }
                           run_upgrade(reactor, std::move(socket), ConnectionRole::client, options,
                                       [options, handler](std::error_code upgrade_error,
                                                          std::shared_ptr<Transport> transport) {
                                           if (upgrade_error) {
                                               handler(upgrade_error, nullptr);
                                               return;
                                           }
                                           auto connection = create(std::move(transport), ConnectionRole::client, options);
                                           connection->start();
                                           handler({}, connection);
                                       });
                       });
}

bool Connection::is_local_id(std::uint32_t id) const noexcept {
    return (id & 1u) == (role_ == ConnectionRole::client ? 1u : 0u);
}

void Connection::start() {
    if (started_ || state_ == ConnectionState::closed) {
        return;
    }
    started_ = true;
    if (options_.connection_window > kInitialWindow) {
        receive_window_ = options_.connection_window;
        enqueue_credit(0, options_.connection_window - kInitialWindow);
    }
    read_next();
}

std::shared_ptr<Stream> Connection::make_stream(std::uint32_t id, bool local) {
    std::shared_ptr<Stream> stream(new Stream(weak_from_this(), id, local));
    stream->receive_window_ = options_.stream_window;
    stream->bonus_credit_pending_ = options_.stream_window > kInitialWindow;
    return stream;
}

std::shared_ptr<Stream> Connection::open_stream() {
    if (state_ != ConnectionState::open || next_local_stream_id_ > kMaxStreamId) {
        return nullptr;
    }
    const auto id = static_cast<std::uint32_t>(next_local_stream_id_);
    next_local_stream_id_ += 2;
    auto stream = make_stream(id, true);
    streams_.emplace(id, stream);
    ++stats_.streams_opened;
    return stream;
}

void Connection::ping(PingHandler handler) {
    if (state_ == ConnectionState::closed || state_ == ConnectionState::closing) {
        reactor_.post([handler = std::move(handler)] {
            handler(NetErrc::connection_closed, std::chrono::microseconds(0));
        });
        return;
    }
    const std::uint64_t correlation = next_correlation_id_++;
    pings_.emplace(correlation, PendingPing{std::chrono::steady_clock::now(), std::move(handler)});
    enqueue_control(FrameFlag::heartbeat, 0, correlation, {}, false);
}

void Connection::drain(std::chrono::milliseconds timeout, CloseHandler on_drained) {
    if (state_ == ConnectionState::closed) {
        if (on_drained) {
            reactor_.post([on_drained = std::move(on_drained), reason = close_reason_] { on_drained(reason); });
        }
        return;
    }
    if (on_drained) {
        drain_handlers_.push_back(std::move(on_drained));
    }
    if (state_ == ConnectionState::open) {
        state_ = ConnectionState::draining;
        send_goaway();
        drain_timer_ = reactor_.schedule_after(timeout, [weak = weak_from_this()] {
            if (const auto self = weak.lock()) {
                self->drain_timer_.reset();
                self->terminate(NetErrc::timed_out, "drain did not complete in time");
            }
        });
    }
    maybe_complete_close();
}

void Connection::close(std::error_code reason) {
    terminate(reason, "closed locally");
}

// --------------------------------------------------------------------------------------- sending

std::optional<std::uint64_t> Connection::send_on(Stream& stream, BufferSlice payload, const SendOptions& options) {
    if (state_ == ConnectionState::closed || state_ == ConnectionState::closing || stream.finished_ ||
        stream.local_closed_ || payload.size() > options_.max_message_bytes) {
        return std::nullopt;
    }
    if (stream.queued_bytes_ > 0 && stream.queued_bytes_ + payload.size() > options_.send_buffer_limit) {
        ++stats_.sends_rejected;
        return std::nullopt;
    }
    FrameFlags flags;
    if (options.end_of_stream) {
        flags |= FrameFlag::end_of_stream;
    }
    if (options.response) {
        flags |= FrameFlag::response;
    }
    if (options.error) {
        flags |= FrameFlag::error;
    }
    FrameHeader probe;
    probe.stream_id = stream.id_;
    probe.flags = flags;
    if (validate_header(probe) != WireError::none) {
        return std::nullopt;
    }
    const std::uint64_t correlation = options.correlation_id.value_or(next_correlation_id_);
    if (!options.correlation_id) {
        ++next_correlation_id_;
    }
    const std::size_t size = payload.size();
    stream.outbound_.push_back(detail::OutboundMessage{std::move(payload), 0, flags, correlation});
    stream.queued_bytes_ += size;
    queued_payload_bytes_ += size;
    if (options.end_of_stream) {
        stream.local_closed_ = true;
    }
    if (!stream.write_blocked_ && stream.queued_bytes_ >= options_.send_high_water) {
        stream.write_blocked_ = true;
        ++stats_.producer_suspensions;
    }
    schedule(stream);
    flush();
    return correlation;
}

void Connection::enqueue_control(FrameFlags flags, std::uint32_t stream_id, std::uint64_t correlation_id,
                                 BufferSlice payload, bool flow_controlled) {
    if (fin_sent_) {
        return;  // the send side is shut down: nothing may follow FIN
    }
    FrameHeader header;
    header.flags = flags;
    header.stream_id = stream_id;
    header.correlation_id = correlation_id;
    const EncodedHeader encoded = encode_header(header, payload.bytes());
    if (!encoded.ok()) {
        throw std::logic_error("bb-wire: internally generated control frame is invalid: " +
                               std::string(to_string(encoded.error)));
    }
    auto& queue = flow_controlled ? refusal_queue_ : control_queue_;
    queue.push_back(detail::OutboundFrame{encoded.bytes, std::move(payload)});
    flush();
}

void Connection::enqueue_credit(std::uint32_t stream_id, std::uint64_t increment) {
    if (increment == 0 || state_ == ConnectionState::closed || fin_sent_) {
        return;
    }
    ++stats_.credit_frames_sent;
    enqueue_control(FrameFlag::credit, stream_id, increment, {}, false);
}

void Connection::schedule(Stream& stream) {
    if (!stream.scheduled_ && !stream.credit_blocked_ && !stream.outbound_.empty()) {
        stream.scheduled_ = true;
        ready_streams_.push_back(stream.id_);
    }
}

bool Connection::cut_frame(Stream& stream) {
    detail::OutboundMessage& message = stream.outbound_.front();
    const std::size_t remaining = message.payload.size() - message.offset;
    const std::uint64_t window = std::min(stream.send_window_, send_window_);
    if (window < kHeaderSize) {
        return false;
    }
    const auto allowed =
        static_cast<std::size_t>(std::min<std::uint64_t>(window - kHeaderSize, options_.max_frame_payload));
    const std::size_t take = std::min(remaining, allowed);
    if (take == 0 && remaining > 0) {
        return false;
    }
    const bool final_fragment = take == remaining;
    FrameFlags flags = message.flags;
    if (!final_fragment) {
        flags = FrameFlags::from_bits(static_cast<std::uint8_t>(flags.bits() & ~kEndOfStreamBit)) | FrameFlag::more;
    }
    FrameHeader header;
    header.stream_id = stream.id_;
    header.correlation_id = message.correlation_id;
    header.flags = flags;
    BufferSlice fragment = message.payload.subslice(message.offset, take);
    const EncodedHeader encoded = encode_header(header, fragment.bytes());
    if (!encoded.ok()) {
        throw std::logic_error("bb-wire: outbound fragment is invalid: " + std::string(to_string(encoded.error)));
    }
    message.offset += take;
    const std::size_t cost = kHeaderSize + take;
    stream.send_window_ -= cost;
    send_window_ -= cost;
    stream.queued_bytes_ -= take;
    queued_payload_bytes_ -= take;
    in_flight_.push_back(InFlight{detail::OutboundFrame{encoded.bytes, std::move(fragment)}, stream.id_, true});
    ++stream.in_flight_;
    if (final_fragment) {
        stream.outbound_.pop_front();
    }
    return true;
}

void Connection::flush() {
    if (write_in_progress_ || state_ == ConnectionState::closed) {
        return;
    }
    std::size_t bytes = 0;
    auto room = [&] { return in_flight_.size() < options_.max_frames_per_write && bytes < options_.max_bytes_per_write; };

    // Credit and heartbeats first: they are never blocked, and withholding credit could deadlock.
    while (!control_queue_.empty() && room()) {
        bytes += kHeaderSize + control_queue_.front().payload.size();
        in_flight_.push_back(InFlight{std::move(control_queue_.front()), 0, false});
        control_queue_.pop_front();
    }
    // Refusals consume connection-level credit (the peer counts every stream frame).
    while (!refusal_queue_.empty() && room()) {
        const std::size_t cost = kHeaderSize + refusal_queue_.front().payload.size();
        if (cost > send_window_) {
            break;
        }
        send_window_ -= cost;
        bytes += cost;
        in_flight_.push_back(InFlight{std::move(refusal_queue_.front()), 0, false});
        refusal_queue_.pop_front();
    }
    // Round-robin over streams with data, one frame per stream per turn, within credit.
    while (!ready_streams_.empty() && room()) {
        const std::uint32_t id = ready_streams_.front();
        ready_streams_.pop_front();
        const auto found = streams_.find(id);
        if (found == streams_.end()) {
            continue;
        }
        Stream& stream = *found->second;
        stream.scheduled_ = false;
        if (stream.outbound_.empty()) {
            continue;
        }
        if (!cut_frame(stream)) {
            stream.credit_blocked_ = true;
            ++stats_.flow_control_stalls;
            continue;
        }
        bytes += kHeaderSize + in_flight_.back().frame.payload.size();
        schedule(stream);
    }
    if (in_flight_.empty()) {
        return;
    }
    std::vector<std::span<const std::byte>> buffers;
    buffers.reserve(in_flight_.size() * 2);
    in_flight_bytes_ = 0;
    for (const InFlight& entry : in_flight_) {
        buffers.emplace_back(entry.frame.header);
        in_flight_bytes_ += kHeaderSize + entry.frame.payload.size();
        if (!entry.frame.payload.empty()) {
            buffers.push_back(entry.frame.payload.bytes());
        }
    }
    write_in_progress_ = true;
    socket_->write(std::move(buffers), [self = shared_from_this()](std::error_code error, std::size_t written) {
        self->on_write(error, written);
    });
}

void Connection::on_write(std::error_code error, std::size_t bytes) {
    write_in_progress_ = false;
    std::vector<InFlight> completed = std::move(in_flight_);
    in_flight_.clear();
    in_flight_bytes_ = 0;
    if (state_ == ConnectionState::closed) {
        return;
    }
    if (error) {
        terminate(error, "write failed: " + error.message());
        return;
    }
    stats_.bytes_sent += bytes;
    stats_.frames_sent += completed.size();

    std::vector<std::shared_ptr<Stream>> touched;
    for (const InFlight& entry : completed) {
        if (!entry.owned_by_stream) {
            continue;
        }
        const auto found = streams_.find(entry.stream_id);
        if (found == streams_.end()) {
            continue;
        }
        Stream& stream = *found->second;
        --stream.in_flight_;
        if (!stream.first_frame_written_) {
            // The peer now knows this stream: advertise the rest of its receive window.
            stream.first_frame_written_ = true;
            if (stream.bonus_credit_pending_) {
                stream.bonus_credit_pending_ = false;
                enqueue_credit(stream.id_, options_.stream_window - kInitialWindow);
            }
        }
        touched.push_back(found->second);
    }
    for (const auto& stream : touched) {
        if (state_ == ConnectionState::closed) {
            return;
        }
        maybe_finish_stream(stream);
    }
    if (state_ == ConnectionState::closed) {
        return;
    }
    flush();
    notify_writable();
    if (state_ == ConnectionState::closed) {
        return;
    }
    maybe_complete_close();
}

void Connection::notify_writable() {
    std::vector<std::shared_ptr<Stream>> resumed;
    for (const auto& [id, stream] : streams_) {
        if (stream->write_blocked_ && stream->queued_bytes_ <= options_.send_low_water) {
            stream->write_blocked_ = false;
            if (stream->on_writable_) {
                resumed.push_back(stream);
            }
        }
    }
    for (const auto& stream : resumed) {
        if (state_ == ConnectionState::closed) {
            return;
        }
        if (stream->on_writable_) {
            stream->on_writable_(*stream);
        }
    }
}

bool Connection::outbound_idle() const noexcept {
    return !write_in_progress_ && control_queue_.empty() && refusal_queue_.empty() && ready_streams_.empty();
}

// --------------------------------------------------------------------------------------- reading

void Connection::read_next() {
    if (state_ == ConnectionState::closed || reading_ || peer_eof_) {
        return;
    }
    reading_ = true;
    auto storage = std::make_shared<std::vector<std::byte>>(options_.read_chunk_size);
    const std::span<std::byte> target(*storage);
    socket_->read(target, [self = shared_from_this(), storage](std::error_code error, std::size_t bytes) {
        self->on_read(error, bytes, std::move(*storage));
    });
}

void Connection::on_read(std::error_code error, std::size_t bytes, std::vector<std::byte> storage) {
    reading_ = false;
    if (state_ == ConnectionState::closed) {
        return;
    }
    if (error) {
        terminate(error, "read failed: " + error.message());
        return;
    }
    if (bytes == 0) {
        on_peer_eof();
        return;
    }
    stats_.bytes_received += bytes;
    storage.resize(bytes);
    decoder_.feed(BufferSlice::adopt(std::move(storage)));
    while (state_ != ConnectionState::closed) {
        StreamDecodeResult result = decoder_.next();
        if (result.status == DecodeStatus::need_more) {
            break;
        }
        if (result.status == DecodeStatus::error) {
            terminate(NetErrc::protocol_error, std::string(describe(result.error)) + " at stream offset " +
                                                   std::to_string(result.error_offset));
            return;
        }
        handle_frame(std::move(result.frame));
    }
    read_next();
}

void Connection::on_peer_eof() {
    peer_eof_ = true;
    if (!streams_.empty()) {
        terminate(NetErrc::end_of_stream,
                  "peer closed the connection with " + std::to_string(streams_.size()) + " active streams");
        return;
    }
    if (state_ == ConnectionState::open) {
        state_ = ConnectionState::draining;
    }
    maybe_complete_close();
}

void Connection::handle_frame(Frame frame) {
    ++stats_.frames_received;
    const FrameHeader& header = frame.header;
    if (header.flags.has(FrameFlag::heartbeat)) {
        ++stats_.heartbeats_received;
        if (!header.flags.has(FrameFlag::response)) {
            enqueue_control(FrameFlag::heartbeat | FrameFlag::response, 0, header.correlation_id, {}, false);
        } else if (const auto found = pings_.find(header.correlation_id); found != pings_.end()) {
            PendingPing ping = std::move(found->second);
            pings_.erase(found);
            ping.handler({}, std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() -
                                                                                   ping.sent));
        }
        return;
    }
    if (header.flags.has(FrameFlag::credit)) {
        handle_credit(header);
        return;
    }
    if (header.flags.has(FrameFlag::goaway)) {
        handle_goaway(header);
        return;
    }

    // Every stream frame counts against the connection window, whatever happens to it.
    const std::size_t cost = kHeaderSize + frame.payload.size();
    if (cost > receive_window_) {
        terminate(NetErrc::protocol_error, "peer exceeded the connection flow-control window (" +
                                               std::to_string(cost) + " > " + std::to_string(receive_window_) + ")");
        return;
    }
    receive_window_ -= cost;
    unreturned_credit_ += cost;

    const std::uint32_t id = header.stream_id;
    if (const auto found = streams_.find(id); found != streams_.end()) {
        receive_fragment(found->second, std::move(frame), cost);
        return_connection_credit();
        return;
    }
    if (is_local_id(id)) {
        if (id < next_local_stream_id_) {
            ++stats_.frames_dropped;  // a stream of ours that already finished
            return_connection_credit();
            return;
        }
        terminate(NetErrc::protocol_error, "peer sent a frame on stream " + std::to_string(id) +
                                               ", which this side never opened");
        return;
    }
    if (id <= last_peer_stream_id_) {
        ++stats_.frames_dropped;  // a peer stream that finished or was refused
        return_connection_credit();
        return;
    }
    last_peer_stream_id_ = id;

    if (state_ != ConnectionState::open) {
        // A stream newer than the GOAWAY this side sent when it started draining: the peer
        // learns from that GOAWAY that the stream was not processed. Dropping (rather than
        // refusing) costs the peer no round trip and never writes after FIN.
        ++stats_.frames_dropped;
        return_connection_credit();
        return;
    }
    std::string_view refusal;
    if (!on_stream_) {
        refusal = "stream refused: this endpoint does not accept streams";
    } else if (peer_streams_open_ >= options_.max_concurrent_streams) {
        refusal = "stream refused: concurrent stream limit reached";
    }
    if (!refusal.empty()) {
        ++stats_.streams_refused;
        enqueue_control(FrameFlag::response | FrameFlag::error | FrameFlag::end_of_stream, id, header.correlation_id,
                        text_payload(refusal), true);
        return_connection_credit();
        return;
    }

    auto stream = make_stream(id, false);
    streams_.emplace(id, stream);
    ++peer_streams_open_;
    ++stats_.streams_accepted;
    if (stream->bonus_credit_pending_) {
        stream->bonus_credit_pending_ = false;
        enqueue_credit(id, options_.stream_window - kInitialWindow);
    }
    on_stream_(stream);
    if (state_ != ConnectionState::closed && !stream->finished_) {
        receive_fragment(stream, std::move(frame), cost);
    }
    if (state_ != ConnectionState::closed) {
        return_connection_credit();
    }
}

void Connection::handle_credit(const FrameHeader& header) {
    ++stats_.credit_frames_received;
    const std::uint64_t increment = header.correlation_id;
    if (header.stream_id == 0) {
        if (send_window_ + increment > kMaxWindow) {
            terminate(NetErrc::protocol_error, "peer overflowed the connection flow-control window");
            return;
        }
        send_window_ += increment;
        for (const auto& [id, stream] : streams_) {
            if (stream->credit_blocked_) {
                stream->credit_blocked_ = false;
                schedule(*stream);
            }
        }
    } else {
        const auto found = streams_.find(header.stream_id);
        if (found == streams_.end()) {
            return;  // credit for a stream that already finished
        }
        Stream& stream = *found->second;
        if (stream.send_window_ + increment > kMaxWindow) {
            terminate(NetErrc::protocol_error,
                      "peer overflowed the flow-control window of stream " + std::to_string(stream.id_));
            return;
        }
        stream.send_window_ += increment;
        if (stream.credit_blocked_) {
            stream.credit_blocked_ = false;
            schedule(stream);
        }
    }
    flush();
    notify_writable();
}

void Connection::send_goaway() {
    ++stats_.goaways_sent;
    enqueue_control(FrameFlag::goaway, 0, last_peer_stream_id_, text_payload("draining"), false);
}

void Connection::handle_goaway(const FrameHeader& header) {
    ++stats_.goaways_received;
    const auto last = static_cast<std::uint32_t>(header.correlation_id);
    peer_goaway_last_stream_ = last;
    // Our streams above `last` never reached the peer's application: fail them as retryable.
    std::vector<std::shared_ptr<Stream>> unprocessed;
    for (const auto& [id, stream] : streams_) {
        if (stream->local_ && id > last) {
            unprocessed.push_back(stream);
        }
    }
    for (const auto& stream : unprocessed) {
        abandon_stream(stream, NetErrc::going_away);
        if (state_ == ConnectionState::closed) {
            return;
        }
    }
    if (state_ == ConnectionState::open) {
        // No timer of our own: the draining peer's drain timeout bounds this.
        state_ = ConnectionState::draining;
        send_goaway();
    }
    maybe_complete_close();
}

void Connection::abandon_stream(const std::shared_ptr<Stream>& stream, std::error_code reason) {
    if (stream->finished_) {
        return;
    }
    stream->finished_ = true;
    queued_payload_bytes_ -= std::min(queued_payload_bytes_, stream->queued_bytes_);
    stream->outbound_.clear();
    stream->queued_bytes_ = 0;
    stream->partial_.reset();
    streams_.erase(stream->id_);
    if (!stream->local_) {
        --peer_streams_open_;
    }
    if (auto handler = std::move(stream->on_close_)) {
        handler(*stream, reason);
    }
    stream->on_message_ = nullptr;
    stream->on_readable_ = nullptr;
    stream->on_writable_ = nullptr;
}

void Connection::receive_fragment(std::shared_ptr<Stream> stream, Frame frame, std::size_t cost) {
    const FrameHeader& header = frame.header;
    if (stream->remote_closed_) {
        terminate(NetErrc::protocol_error,
                  "peer sent a frame on stream " + std::to_string(stream->id_) + " after end_of_stream");
        return;
    }
    if (cost > stream->receive_window_) {
        terminate(NetErrc::protocol_error, "peer exceeded the flow-control window of stream " +
                                               std::to_string(stream->id_) + " (" + std::to_string(cost) + " > " +
                                               std::to_string(stream->receive_window_) + ")");
        return;
    }
    stream->receive_window_ -= cost;
    stream->unreturned_credit_ += cost;

    const FrameFlags kind = message_kind(header.flags);
    if (stream->partial_ &&
        (stream->partial_->correlation_id != header.correlation_id || stream->partial_->kind != kind)) {
        terminate(NetErrc::protocol_error,
                  "fragment on stream " + std::to_string(stream->id_) + " does not continue the pending message");
        return;
    }
    const std::size_t total = (stream->partial_ ? stream->partial_->bytes : 0) + frame.payload.size();
    if (total > options_.max_message_bytes) {
        terminate(NetErrc::protocol_error, "message on stream " + std::to_string(stream->id_) +
                                               " exceeds max_message_bytes (" +
                                               std::to_string(options_.max_message_bytes) + ")");
        return;
    }

    if (header.flags.has(FrameFlag::more)) {
        if (!stream->partial_) {
            stream->partial_ = detail::PartialMessage{header.correlation_id, kind, {}, 0, 0};
        }
        stream->partial_->fragments.push_back(std::move(frame.payload));
        stream->partial_->bytes = total;
        stream->partial_->cost += cost;
        // Reassembly is not the inbox: keep credit flowing so the message can complete.
        return_stream_credit(*stream);
        return;
    }

    BufferSlice payload;
    std::size_t message_cost = cost;
    if (stream->partial_) {
        detail::PartialMessage partial = std::move(*stream->partial_);
        stream->partial_.reset();
        partial.fragments.push_back(std::move(frame.payload));
        std::vector<std::byte> joined(total);
        std::size_t offset = 0;
        for (const BufferSlice& fragment : partial.fragments) {
            if (!fragment.empty()) {
                std::memcpy(joined.data() + offset, fragment.data(), fragment.size());
                offset += fragment.size();
            }
        }
        payload = BufferSlice::adopt(std::move(joined));
        message_cost += partial.cost;
        ++stats_.messages_reassembled;
    } else {
        payload = std::move(frame.payload);  // zero-copy: a slice of the socket read buffer
    }
    Message message{header.stream_id, header.correlation_id, header.flags, std::move(payload)};
    if (message.end_of_stream()) {
        stream->remote_closed_ = true;
    }
    deliver(std::move(stream), std::move(message), message_cost);
}

void Connection::deliver(std::shared_ptr<Stream> stream, Message message, std::size_t cost) {
    if (stream->on_message_) {
        stream->on_message_(*stream, message);  // push mode: consumed on return
        if (state_ == ConnectionState::closed) {
            return;
        }
        return_stream_credit(*stream);
    } else {
        const bool was_empty = stream->inbox_.empty();
        stream->inbox_.push(detail::InboxEntry{std::move(message), cost});
        stream->inbox_bytes_ += cost;
        inbox_bytes_ += cost;
        stats_.peak_stream_inbox_bytes = std::max(stats_.peak_stream_inbox_bytes, stream->inbox_bytes_);
        stats_.peak_connection_inbox_bytes = std::max(stats_.peak_connection_inbox_bytes, inbox_bytes_);
        return_stream_credit(*stream);
        if (was_empty && stream->on_readable_) {
            stream->on_readable_(*stream);
            if (state_ == ConnectionState::closed) {
                return;
            }
        }
    }
    maybe_finish_stream(std::move(stream));
}

void Connection::consumed(Stream& stream, std::size_t cost) {
    inbox_bytes_ -= std::min(inbox_bytes_, cost);
    if (state_ == ConnectionState::closed) {
        return;
    }
    return_stream_credit(stream);
    if (const auto found = streams_.find(stream.id_); found != streams_.end() && found->second.get() == &stream) {
        maybe_finish_stream(found->second);
    }
}

void Connection::return_stream_credit(Stream& stream) {
    if (state_ == ConnectionState::closed || stream.remote_closed_ || stream.finished_) {
        stream.unreturned_credit_ = 0;  // the peer will send nothing more on this stream
        return;
    }
    const bool was_paused = stream.credit_paused_;
    if (stream.inbox_bytes_ >= options_.stream_high_water) {
        stream.credit_paused_ = true;
    } else if (stream.inbox_bytes_ <= options_.stream_low_water) {
        stream.credit_paused_ = false;
    }
    if (stream.credit_paused_ || stream.unreturned_credit_ == 0) {
        return;
    }
    const bool resumed = was_paused && !stream.credit_paused_;
    if (!resumed && stream.unreturned_credit_ < options_.stream_window / 4) {
        return;  // batch small grants
    }
    const std::uint64_t increment = stream.unreturned_credit_;
    stream.unreturned_credit_ = 0;
    stream.receive_window_ += increment;
    enqueue_credit(stream.id_, increment);
}

// Connection credit comes back as soon as a frame has been accepted (into a stream's inbox or
// reassembly buffer, or dropped), never later. The connection window therefore bounds only the
// bytes in flight on the socket; buffered memory is bounded per stream by that stream's own
// window and watermarks. Withholding connection credit because of buffered data would let a few
// idle pull-mode streams starve every other stream on the connection (HTTP/2 implementations
// avoid this the same way).
void Connection::return_connection_credit() {
    if (state_ == ConnectionState::closed || unreturned_credit_ == 0) {
        return;
    }
    if (unreturned_credit_ < options_.connection_window / 4) {
        return;  // batch small grants; the sender still holds at least 3/4 of the window
    }
    const std::uint64_t increment = unreturned_credit_;
    unreturned_credit_ = 0;
    receive_window_ += increment;
    enqueue_credit(0, increment);
}

// ------------------------------------------------------------------------------------- lifecycle

void Connection::maybe_finish_stream(std::shared_ptr<Stream> stream) {
    if (stream->finished_ || !stream->local_closed_ || !stream->remote_closed_ || !stream->outbound_.empty() ||
        stream->in_flight_ != 0 || !stream->inbox_.empty() || stream->partial_) {
        return;
    }
    stream->finished_ = true;
    streams_.erase(stream->id_);
    if (!stream->local_) {
        --peer_streams_open_;
    }
    if (auto handler = std::move(stream->on_close_)) {
        handler(*stream, {});
    }
    stream->on_message_ = nullptr;
    stream->on_readable_ = nullptr;
    stream->on_writable_ = nullptr;
    maybe_complete_close();
}

void Connection::maybe_complete_close() {
    if (state_ == ConnectionState::closed || !streams_.empty() || !outbound_idle()) {
        return;
    }
    if (state_ == ConnectionState::draining) {
        socket_->shutdown_send();
        fin_sent_ = true;
        state_ = ConnectionState::closing;
    }
    if (state_ == ConnectionState::closing && peer_eof_) {
        terminate({}, "closed gracefully");
    }
}

void Connection::terminate(std::error_code reason, std::string detail) {
    if (state_ == ConnectionState::closed) {
        return;
    }
    state_ = ConnectionState::closed;
    close_reason_ = reason;
    close_detail_ = std::move(detail);
    if (drain_timer_) {
        reactor_.cancel_timer(*drain_timer_);
        drain_timer_.reset();
    }
    socket_->close();

    auto streams = std::move(streams_);
    streams_.clear();
    ready_streams_.clear();
    control_queue_.clear();
    refusal_queue_.clear();
    queued_payload_bytes_ = 0;
    peer_streams_open_ = 0;
    for (auto& [id, stream] : streams) {
        stream->finished_ = true;
        stream->outbound_.clear();
        stream->queued_bytes_ = 0;
        stream->partial_.reset();  // received inbox messages stay available to receive()
        if (auto handler = std::move(stream->on_close_)) {
            handler(*stream, abort_reason(reason));
        }
        stream->on_message_ = nullptr;
        stream->on_readable_ = nullptr;
        stream->on_writable_ = nullptr;
    }
    auto pings = std::move(pings_);
    pings_.clear();
    for (auto& [correlation, ping] : pings) {
        ping.handler(abort_reason(reason), std::chrono::microseconds(0));
    }
    // Release user handlers (they often capture this connection) to break cycles.
    on_stream_ = nullptr;
    auto close_handlers = std::move(close_handlers_);
    close_handlers_.clear();
    auto drain_handlers = std::move(drain_handlers_);
    drain_handlers_.clear();
    for (auto& handler : close_handlers) {
        handler(reason);
    }
    for (auto& handler : drain_handlers) {
        handler(reason);
    }
}

// ---------------------------------------------------------------------------------------- Server

Server::Server(Reactor& reactor, std::shared_ptr<TcpListener> listener, ConnectionOptions options,
               ConnectionHandler on_connection)
    : reactor_(reactor),
      listener_(std::move(listener)),
      local_endpoint_(listener_->local_endpoint()),
      options_(options),
      on_connection_(std::move(on_connection)) {}

Server::~Server() {
    listener_->close();
}

std::shared_ptr<Server> Server::listen(Reactor& reactor, const Endpoint& local, ConnectionOptions options,
                                       ConnectionHandler on_connection, std::error_code& error) {
    auto listener = TcpListener::listen(reactor, local, error);
    if (!listener) {
        return nullptr;
    }
    std::shared_ptr<Server> server(new Server(reactor, std::move(listener), options, std::move(on_connection)));
    server->accept_next();
    return server;
}

void Server::accept_next() {
    if (!accepting_) {
        return;
    }
    listener_->accept([weak = weak_from_this()](std::error_code error, std::shared_ptr<TcpSocket> socket) {
        const auto self = weak.lock();
        if (!self || !self->accepting_) {
            return;  // the socket (if any) closes when released
        }
        if (!error) {
            run_upgrade(self->reactor_, std::move(socket), ConnectionRole::server, self->options_,
                        [weak](std::error_code upgrade_error, std::shared_ptr<Transport> transport) {
                            const auto server = weak.lock();
                            if (!server) {
                                if (transport) {
                                    transport->close();
                                }
                                return;
                            }
                            if (upgrade_error) {
                                ++server->upgrade_failures_;
                                server->last_upgrade_error_ = upgrade_error;
                                return;
                            }
                            server->adopt(std::move(transport));
                        });
        }
        // Transient accept errors (e.g. a client reset during the handshake) do not stop the server.
        self->accept_next();
    });
}

void Server::adopt(std::shared_ptr<Transport> transport) {
    if (!accepting_) {
        transport->close();  // the upgrade finished after drain()/close(): do not start a connection
        return;
    }
    auto connection = Connection::create(std::move(transport), ConnectionRole::server, options_);
    Connection* key = connection.get();
    connections_.emplace(key, connection);
    connection->on_close([weak = weak_from_this(), key](std::error_code reason) {
        if (const auto server = weak.lock()) {
            server->on_connection_closed(key, reason);
        }
    });
    if (on_connection_) {
        on_connection_(connection);
    }
    connection->start();
}

void Server::on_connection_closed(Connection* connection, std::error_code reason) {
    connections_.erase(connection);
    if (draining_ && reason == make_error_code(NetErrc::timed_out)) {
        drain_forced_ = true;
    }
    finish_drain_if_done();
}

void Server::finish_drain_if_done() {
    if (!draining_ || !connections_.empty() || drain_handlers_.empty()) {
        return;
    }
    auto handlers = std::move(drain_handlers_);
    drain_handlers_.clear();
    const std::error_code result = drain_forced_ ? make_error_code(NetErrc::timed_out) : std::error_code{};
    for (auto& handler : handlers) {
        handler(result);
    }
}

void Server::drain(std::chrono::milliseconds timeout, DrainHandler on_drained) {
    if (on_drained) {
        drain_handlers_.push_back(std::move(on_drained));
    }
    if (!draining_) {
        draining_ = true;
        accepting_ = false;
        listener_->close();
        std::vector<std::shared_ptr<Connection>> snapshot;
        for (const auto& [key, connection] : connections_) {
            snapshot.push_back(connection);
        }
        for (const auto& connection : snapshot) {
            connection->drain(timeout);
        }
    }
    if (connections_.empty()) {
        reactor_.post([weak = weak_from_this()] {
            if (const auto self = weak.lock()) {
                self->finish_drain_if_done();
            }
        });
    }
}

void Server::close() {
    accepting_ = false;
    listener_->close();
    std::vector<std::shared_ptr<Connection>> snapshot;
    for (const auto& [key, connection] : connections_) {
        snapshot.push_back(connection);
    }
    for (const auto& connection : snapshot) {
        connection->close();
    }
}

}  // namespace blackbox::wire
