#pragma once

// Asynchronous TCP primitives for CloudCaisson-RPC.
//
// Model: a single-threaded proactor. Every handler runs on the thread that calls
// Reactor::run()/run_once(), and never inline from the call that started the operation.
// Reactor::post() and Reactor::stop() are the only thread-safe entry points.
//
// Backends: Windows uses I/O completion ports (AcceptEx/ConnectEx/WSARecv/WSASend).
//
// Lifetime: pending operations keep their socket alive. Destroying the Reactor closes
// every socket it still owns and discards pending handlers without invoking them;
// objects created on a Reactor must not be used after it is destroyed.

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <vector>

namespace blackbox::wire {

enum class NetErrc {
    operation_aborted = 1,  ///< The socket was closed while the operation was pending.
    connection_refused,
    connection_reset,
    connection_aborted,
    end_of_stream,  ///< The peer closed the connection while streams were still active.
    timed_out,
    address_in_use,
    address_not_available,
    network_unreachable,
    invalid_argument,
    operation_in_progress,  ///< Another operation of the same kind is already pending.
    not_connected,
    protocol_error,  ///< The peer violated the CloudCaisson-RPC protocol.
    connection_closed,
    going_away,  ///< The peer is draining and did not process this stream: safe to retry elsewhere.
};

[[nodiscard]] const std::error_category& net_category() noexcept;
[[nodiscard]] std::error_code make_error_code(NetErrc code) noexcept;

}  // namespace blackbox::wire

template <>
struct std::is_error_code_enum<blackbox::wire::NetErrc> : std::true_type {};

namespace blackbox::wire {

/// A numeric IPv4/IPv6 address and port (no DNS resolution).
struct Endpoint {
    std::string address;
    std::uint16_t port{0};

    /// "127.0.0.1:8080", "[::1]:8080", or "localhost:8080" (= 127.0.0.1).
    [[nodiscard]] static std::optional<Endpoint> parse(std::string_view text);
    /// "127.0.0.1:8080" or "[::1]:8080".
    [[nodiscard]] std::string to_string() const;

    friend bool operator==(const Endpoint&, const Endpoint&) = default;
};

using TimerId = std::uint64_t;

class Reactor {
public:
    /// Throws std::system_error if the OS event facility cannot be created.
    Reactor();
    ~Reactor();
    Reactor(const Reactor&) = delete;
    Reactor& operator=(const Reactor&) = delete;

    /// Processes events until stop() is called.
    void run();
    /// Waits up to `max_wait` for events, runs every ready handler, and returns how many ran.
    std::size_t run_once(std::chrono::milliseconds max_wait);
    /// Runs until `done()` is true (checked after each batch) or `timeout` elapses.
    bool run_until(const std::function<bool()>& done, std::chrono::milliseconds timeout);
    /// Makes run() return after the current batch. Thread-safe.
    void stop() noexcept;
    /// Queues `handler` to run on the reactor thread. Thread-safe.
    void post(std::function<void()> handler);
    /// Runs `handler` on the reactor thread after `delay`.
    TimerId schedule_after(std::chrono::milliseconds delay, std::function<void()> handler);
    /// Returns false if the timer already fired or was cancelled.
    bool cancel_timer(TimerId id) noexcept;
    /// I/O operations submitted but not yet completed.
    [[nodiscard]] std::size_t pending_operations() const noexcept;

    struct Impl;
    [[nodiscard]] Impl& impl() noexcept { return *impl_; }

private:
    std::unique_ptr<Impl> impl_;
};

using IoHandler = std::function<void(std::error_code, std::size_t)>;

/// An ordered, reliable, asynchronous byte stream that Connection runs over. TcpSocket is
/// the TCP implementation; a security layer (e.g. TLS) can wrap a TcpSocket and present the
/// same interface. Contract: one read and one write at a time, buffers valid until the
/// handler runs, handlers never invoked inline.
class Transport {
public:
    virtual ~Transport() = default;
    Transport() = default;
    Transport(const Transport&) = delete;
    Transport& operator=(const Transport&) = delete;

    virtual void read(std::span<std::byte> buffer, IoHandler handler) = 0;
    virtual void write(std::vector<std::span<const std::byte>> buffers, IoHandler handler) = 0;
    /// Ends this side's direction; the peer reads end of stream.
    virtual void shutdown_send() noexcept = 0;
    virtual void close() noexcept = 0;
    [[nodiscard]] virtual bool is_open() const noexcept = 0;
    [[nodiscard]] virtual Reactor& reactor() const noexcept = 0;
};

class TcpSocket final : public Transport, public std::enable_shared_from_this<TcpSocket> {
public:
    using ConnectHandler = std::function<void(std::error_code, std::shared_ptr<TcpSocket>)>;

    /// Connects to `remote`; the handler receives the connected socket (TCP_NODELAY set).
    static void connect(Reactor& reactor, const Endpoint& remote, ConnectHandler handler);

    ~TcpSocket() override;

    /// Reads at most buffer.size() bytes. Completes with 0 bytes and no error at end of
    /// stream. `buffer` must stay valid until the handler runs. One read at a time.
    void read(std::span<std::byte> buffer, IoHandler handler) override;
    /// Writes every buffer, in order (gather I/O). Completes once all bytes are written or
    /// on error. The buffers must stay valid until the handler runs. One write at a time.
    void write(std::vector<std::span<const std::byte>> buffers, IoHandler handler) override;
    /// Sends FIN: the peer reads end of stream; this side can still read.
    void shutdown_send() noexcept override;
    /// Closes the socket; pending operations complete with operation_aborted.
    void close() noexcept override;

    [[nodiscard]] bool is_open() const noexcept override;
    [[nodiscard]] Endpoint local_endpoint() const;
    [[nodiscard]] Endpoint remote_endpoint() const;
    [[nodiscard]] Reactor& reactor() const noexcept override { return *reactor_; }

    struct Access;

private:
    friend struct Access;
    TcpSocket(Reactor& reactor, std::uintptr_t handle) noexcept;

    Reactor* reactor_;
    std::uintptr_t handle_;
    bool read_pending_{false};
    bool write_pending_{false};
};

class TcpListener : public std::enable_shared_from_this<TcpListener> {
public:
    using AcceptHandler = std::function<void(std::error_code, std::shared_ptr<TcpSocket>)>;

    /// Binds and listens. Port 0 picks an ephemeral port (see local_endpoint()).
    /// Returns nullptr and sets `error` on failure.
    [[nodiscard]] static std::shared_ptr<TcpListener> listen(Reactor& reactor, const Endpoint& local,
                                                             std::error_code& error, int backlog = 128);

    ~TcpListener();
    TcpListener(const TcpListener&) = delete;
    TcpListener& operator=(const TcpListener&) = delete;

    /// Accepts one connection. One accept at a time.
    void accept(AcceptHandler handler);
    /// Stops listening; a pending accept completes with operation_aborted.
    void close() noexcept;

    [[nodiscard]] bool is_open() const noexcept;
    [[nodiscard]] Endpoint local_endpoint() const;

    struct Access;

private:
    friend struct Access;
    TcpListener(Reactor& reactor, std::uintptr_t handle, int family) noexcept;

    Reactor* reactor_;
    std::uintptr_t handle_;
    // Read only by the IOCP backend, whose AcceptEx needs a pre-created socket of the
    // listener's address family; POSIX accept() creates the socket itself.
    [[maybe_unused]] int family_;
    bool accept_pending_{false};
};

}  // namespace blackbox::wire
