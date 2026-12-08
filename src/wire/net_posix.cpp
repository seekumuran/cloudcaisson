// POSIX backend: a proactor (the contract in net.hpp) built on readiness notification —
// epoll on Linux, kqueue on macOS and the BSDs.
//
// Each operation (read, write, accept, connect) first tries its non-blocking system call
// immediately; only on EAGAIN does it park in its socket's read or write slot and arm the
// poller. Whatever the outcome, the user handler is queued and runs from run_once(), never
// inline from the call that started the operation, and each operation completes exactly once.
//
// A socket is registered with the poller only while it has a parked operation, so a socket
// that has hung up with nothing pending can never spin the level-triggered loop. Closing a
// socket completes its parked operations with operation_aborted, mirroring closesocket() on
// IOCP. Destroying the Reactor closes every socket and discards every handler uncalled.

#ifdef _WIN32
#error "net_posix.cpp is the POSIX (epoll/kqueue) backend"
#endif

#include "blackbox/wire/net.hpp"

#include "socket_headers.hpp"

#include <fcntl.h>
#include <netinet/tcp.h>
#include <sys/uio.h>
#include <unistd.h>

#if defined(__linux__)
#include <sys/epoll.h>
#define BLACKBOX_NET_EPOLL 1
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__) || \
    defined(__DragonFly__)
#include <sys/event.h>
#include <sys/time.h>
#define BLACKBOX_NET_KQUEUE 1
#else
#error "net_posix.cpp needs epoll or kqueue"
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <climits>
#include <deque>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <utility>

namespace blackbox::wire {

namespace {

constexpr std::uintptr_t kInvalidHandle = std::numeric_limits<std::uintptr_t>::max();
constexpr std::size_t kMaxEvents = 64;
#if defined(IOV_MAX)
constexpr std::size_t kMaxIov = IOV_MAX;
#else
constexpr std::size_t kMaxIov = 1024;
#endif

#if defined(MSG_NOSIGNAL)
constexpr int kSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSendFlags = 0;  // SO_NOSIGPIPE is set on every socket instead (macOS/BSD)
#endif

std::error_code from_errno(int code) {
    switch (code) {
        case 0:
            return {};
        case ECANCELED:
            return NetErrc::operation_aborted;
        case ECONNREFUSED:
            return NetErrc::connection_refused;
        case ECONNRESET:
        case EPIPE:
            return NetErrc::connection_reset;
        case ECONNABORTED:
            return NetErrc::connection_aborted;
        case ETIMEDOUT:
            return NetErrc::timed_out;
        case EADDRINUSE:
            return NetErrc::address_in_use;
        case EADDRNOTAVAIL:
            return NetErrc::address_not_available;
        case ENETUNREACH:
        case EHOSTUNREACH:
        case ENETDOWN:
            return NetErrc::network_unreachable;
        case ENOTCONN:
        case ENOTSOCK:
        case EBADF:
            return NetErrc::not_connected;
        case EINVAL:
            return NetErrc::invalid_argument;
        default:
            return {code, std::generic_category()};
    }
}

int as_fd(std::uintptr_t handle) noexcept { return static_cast<int>(handle); }

bool would_block(int error) noexcept {
#if EAGAIN == EWOULDBLOCK
    return error == EAGAIN;  // one value on Linux; comparing both trips GCC's -Wlogical-op
#else
    return error == EAGAIN || error == EWOULDBLOCK;
#endif
}

/// Owns an accepted descriptor until a TcpSocket takes it, so a completion that is discarded
/// (the Reactor was destroyed before it ran) cannot leak the connection.
struct AcceptedFd {
    int fd{-1};
    AcceptedFd() = default;
    AcceptedFd(const AcceptedFd&) = delete;
    AcceptedFd& operator=(const AcceptedFd&) = delete;
    ~AcceptedFd() {
        if (fd >= 0) {
            ::close(fd);
        }
    }
    int release() noexcept { return std::exchange(fd, -1); }
};

/// O_NONBLOCK + FD_CLOEXEC, plus SO_NOSIGPIPE where MSG_NOSIGNAL does not exist.
bool prepare_socket(int fd) noexcept {
    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags < 0 || ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0) {
        return false;
    }
    const int fd_flags = ::fcntl(fd, F_GETFD, 0);
    if (fd_flags < 0 || ::fcntl(fd, F_SETFD, fd_flags | FD_CLOEXEC) != 0) {
        return false;
    }
#if defined(SO_NOSIGPIPE)
    const int on = 1;
    if (::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on)) != 0) {
        return false;
    }
#endif
    return true;
}

int new_socket(int family) noexcept {
#if defined(SOCK_NONBLOCK) && defined(SOCK_CLOEXEC)
    const int fd = ::socket(family, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, IPPROTO_TCP);
    return fd;
#else
    const int fd = ::socket(family, SOCK_STREAM, IPPROTO_TCP);
    if (fd >= 0 && !prepare_socket(fd)) {
        const int error = errno;
        ::close(fd);
        errno = error;
        return -1;
    }
    return fd;
#endif
}

void set_no_delay(int fd) noexcept {
    const int on = 1;
    ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));
}

/// One parked or in-flight operation. `attempt` runs the non-blocking system call; it returns
/// the result once the operation is finished, or nullopt to keep waiting for readiness.
struct Operation {
    using Result = std::pair<std::error_code, std::size_t>;
    std::function<std::optional<Result>()> attempt;
    std::function<void(std::error_code, std::size_t)> on_complete;
};

}  // namespace

// ------------------------------------------------------------------------------------- Reactor

struct Reactor::Impl {
    using Clock = std::chrono::steady_clock;

    struct Timer {
        Clock::time_point deadline;
        std::function<void()> handler;
    };

    /// Per-socket state. Accept parks in the read slot, connect in the write slot.
    struct Slot {
        std::uintptr_t* owner_handle{nullptr};  // the TcpSocket/TcpListener handle_ field
        std::unique_ptr<Operation> reader;
        std::unique_ptr<Operation> writer;
        bool armed_read{false};
        bool armed_write{false};
    };

    int poller{-1};
    std::array<int, 2> wake_pipe{-1, -1};

    std::mutex posted_mutex;
    std::vector<std::function<void()>> posted;  // guarded by posted_mutex
    std::atomic<bool> stop_requested{false};
    std::atomic<bool> wake_pending{false};

    std::map<int, Slot> sockets;
    std::deque<std::function<void()>> completions;  // finished operations, handlers not yet run
    std::size_t outstanding{0};
    std::map<TimerId, Timer> timers;
    std::set<std::pair<Clock::time_point, TimerId>> timer_order;
    TimerId next_timer{1};
    bool shutting_down{false};

    // ---- poller -------------------------------------------------------------------------

    /// Makes the kernel interest set for `fd` match its parked operations.
    void rearm(int fd, Slot& slot) {
        const bool want_read = slot.reader != nullptr;
        const bool want_write = slot.writer != nullptr;
        if (want_read == slot.armed_read && want_write == slot.armed_write) {
            return;
        }
#if defined(BLACKBOX_NET_EPOLL)
        const bool was = slot.armed_read || slot.armed_write;
        const bool now = want_read || want_write;
        epoll_event event{};
        event.events = (want_read ? EPOLLIN : 0u) | (want_write ? EPOLLOUT : 0u);
        event.data.fd = fd;
        const int op = !was ? EPOLL_CTL_ADD : (now ? EPOLL_CTL_MOD : EPOLL_CTL_DEL);
        if (::epoll_ctl(poller, op, fd, &event) != 0) {
            throw std::system_error(errno, std::generic_category(), "epoll_ctl");
        }
#else
        std::array<struct kevent, 2> changes{};
        int count = 0;
        if (want_read != slot.armed_read) {
            EV_SET(&changes[static_cast<std::size_t>(count++)], static_cast<uintptr_t>(fd), EVFILT_READ,
                   want_read ? (EV_ADD | EV_ENABLE) : EV_DELETE, 0, 0, nullptr);
        }
        if (want_write != slot.armed_write) {
            EV_SET(&changes[static_cast<std::size_t>(count++)], static_cast<uintptr_t>(fd), EVFILT_WRITE,
                   want_write ? (EV_ADD | EV_ENABLE) : EV_DELETE, 0, 0, nullptr);
        }
        if (::kevent(poller, changes.data(), count, nullptr, 0, nullptr) != 0) {
            throw std::system_error(errno, std::generic_category(), "kevent");
        }
#endif
        slot.armed_read = want_read;
        slot.armed_write = want_write;
    }

    void disarm_all(int fd, Slot& slot) noexcept {
#if defined(BLACKBOX_NET_EPOLL)
        if (slot.armed_read || slot.armed_write) {
            epoll_event event{};
            ::epoll_ctl(poller, EPOLL_CTL_DEL, fd, &event);
        }
#else
        // close() removes kqueue filters itself; delete explicitly anyway so a descriptor
        // number reused before close() cannot inherit stale filters.
        std::array<struct kevent, 2> changes{};
        int count = 0;
        if (slot.armed_read) {
            EV_SET(&changes[static_cast<std::size_t>(count++)], static_cast<uintptr_t>(fd), EVFILT_READ, EV_DELETE, 0,
                   0, nullptr);
        }
        if (slot.armed_write) {
            EV_SET(&changes[static_cast<std::size_t>(count++)], static_cast<uintptr_t>(fd), EVFILT_WRITE, EV_DELETE,
                   0, 0, nullptr);
        }
        if (count > 0) {
            ::kevent(poller, changes.data(), count, nullptr, 0, nullptr);
        }
#endif
        slot.armed_read = false;
        slot.armed_write = false;
    }

    void wake() noexcept {
        if (wake_pending.exchange(true)) {
            return;  // a wake byte is already in the pipe
        }
        const char byte = 1;
        while (::write(wake_pipe[1], &byte, 1) < 0 && errno == EINTR) {
        }
    }

    void drain_wake_pipe() noexcept {
        std::array<char, 64> sink{};
        while (::read(wake_pipe[0], sink.data(), sink.size()) > 0) {
        }
        wake_pending.store(false);
    }

    // ---- operations ---------------------------------------------------------------------

    void finish(std::unique_ptr<Operation> operation, Operation::Result result) {
        completions.emplace_back(
            [handler = std::move(operation->on_complete), result]() mutable { handler(result.first, result.second); });
    }

    /// Starts an operation on `fd`: tries it now, parks it on EAGAIN. `write_side` picks the slot.
    void submit(int fd, bool write_side, std::unique_ptr<Operation> operation) {
        ++outstanding;
        if (auto result = operation->attempt()) {
            finish(std::move(operation), *result);
            return;
        }
        const auto found = sockets.find(fd);
        if (found == sockets.end()) {
            finish(std::move(operation), {make_error_code(NetErrc::operation_aborted), 0});
            return;
        }
        (write_side ? found->second.writer : found->second.reader) = std::move(operation);
        rearm(fd, found->second);
    }

    /// Readiness on `fd`: retry whichever parked operations the event covers.
    void on_ready(int fd, bool readable, bool writable) {
        const auto found = sockets.find(fd);
        if (found == sockets.end()) {
            return;  // closed after the event was collected
        }
        Slot& slot = found->second;
        if (readable && slot.reader) {
            if (auto result = slot.reader->attempt()) {
                finish(std::move(slot.reader), *result);
            }
        }
        if (writable && slot.writer) {
            if (auto result = slot.writer->attempt()) {
                finish(std::move(slot.writer), *result);
            }
        }
        rearm(fd, slot);
    }

    void track(int fd, std::uintptr_t* owner_handle) { sockets[fd].owner_handle = owner_handle; }

    /// Closes `fd`; parked operations complete with operation_aborted.
    void close_socket(int fd) noexcept {
        const auto found = sockets.find(fd);
        if (found != sockets.end()) {
            Slot slot = std::move(found->second);
            sockets.erase(found);
            disarm_all(fd, slot);
            for (auto* parked : {&slot.reader, &slot.writer}) {
                if (*parked) {
                    finish(std::move(*parked), {make_error_code(NetErrc::operation_aborted), 0});
                }
            }
        }
        ::close(fd);
    }

    std::size_t run_completions() {
        // Only what is queued now: handlers that start new operations which finish at once must
        // not starve the poller.
        std::size_t ran = 0;
        for (std::size_t n = completions.size(); n > 0 && !completions.empty(); --n) {
            auto handler = std::move(completions.front());
            completions.pop_front();
            --outstanding;
            handler();
            ++ran;
        }
        return ran;
    }

    std::size_t poll(std::chrono::milliseconds wait) {
        const int timeout_ms = static_cast<int>(std::min<long long>(wait.count(), INT_MAX));
#if defined(BLACKBOX_NET_EPOLL)
        std::array<epoll_event, kMaxEvents> events{};
        const int count = ::epoll_wait(poller, events.data(), static_cast<int>(events.size()), timeout_ms);
        if (count < 0) {
            if (errno == EINTR) {
                return 0;
            }
            throw std::system_error(errno, std::generic_category(), "epoll_wait");
        }
        for (int i = 0; i < count; ++i) {
            const epoll_event& event = events[static_cast<std::size_t>(i)];
            if (event.data.fd == wake_pipe[0]) {
                drain_wake_pipe();
                continue;
            }
            // Errors and hang-ups wake both sides: the retried call reports the condition.
            const bool failed = (event.events & (EPOLLERR | EPOLLHUP)) != 0;
            on_ready(event.data.fd, failed || (event.events & (EPOLLIN | EPOLLRDHUP)) != 0,
                     failed || (event.events & EPOLLOUT) != 0);
        }
#else
        std::array<struct kevent, kMaxEvents> events{};
        timespec ts{};
        ts.tv_sec = timeout_ms / 1000;
        ts.tv_nsec = static_cast<long>(timeout_ms % 1000) * 1'000'000L;
        const int count = ::kevent(poller, nullptr, 0, events.data(), static_cast<int>(events.size()), &ts);
        if (count < 0) {
            if (errno == EINTR) {
                return 0;
            }
            throw std::system_error(errno, std::generic_category(), "kevent");
        }
        for (int i = 0; i < count; ++i) {
            const struct kevent& event = events[static_cast<std::size_t>(i)];
            const int fd = static_cast<int>(event.ident);
            if (fd == wake_pipe[0]) {
                drain_wake_pipe();
                continue;
            }
            const bool failed = (event.flags & (EV_EOF | EV_ERROR)) != 0;
            on_ready(fd, failed || event.filter == EVFILT_READ, failed || event.filter == EVFILT_WRITE);
        }
#endif
        return static_cast<std::size_t>(count);
    }
};

Reactor::Reactor() : impl_(std::make_unique<Impl>()) {
    Impl& impl = *impl_;
#if defined(BLACKBOX_NET_EPOLL)
    impl.poller = ::epoll_create1(EPOLL_CLOEXEC);
    if (impl.poller < 0) {
        throw std::system_error(errno, std::generic_category(), "epoll_create1");
    }
#else
    impl.poller = ::kqueue();
    if (impl.poller < 0) {
        throw std::system_error(errno, std::generic_category(), "kqueue");
    }
    ::fcntl(impl.poller, F_SETFD, FD_CLOEXEC);
#endif
    if (::pipe(impl.wake_pipe.data()) != 0) {
        const int error = errno;
        ::close(impl.poller);
        throw std::system_error(error, std::generic_category(), "pipe");
    }
    for (const int fd : impl.wake_pipe) {
        ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
        ::fcntl(fd, F_SETFD, FD_CLOEXEC);
    }
#if defined(BLACKBOX_NET_EPOLL)
    epoll_event event{};
    event.events = EPOLLIN;
    event.data.fd = impl.wake_pipe[0];
    const bool registered = ::epoll_ctl(impl.poller, EPOLL_CTL_ADD, impl.wake_pipe[0], &event) == 0;
#else
    struct kevent change {};
    EV_SET(&change, static_cast<uintptr_t>(impl.wake_pipe[0]), EVFILT_READ, EV_ADD | EV_ENABLE, 0, 0, nullptr);
    const bool registered = ::kevent(impl.poller, &change, 1, nullptr, 0, nullptr) == 0;
#endif
    if (!registered) {
        const int error = errno;
        ::close(impl.wake_pipe[0]);
        ::close(impl.wake_pipe[1]);
        ::close(impl.poller);
        throw std::system_error(error, std::generic_category(), "registering the wake pipe");
    }
}

Reactor::~Reactor() {
    Impl& impl = *impl_;
    impl.shutting_down = true;
    // Detach everything first, then destroy: destroying a handler can drop the last reference
    // to a TcpSocket, whose destructor must find its handle already invalid.
    std::map<int, Impl::Slot> sockets;
    sockets.swap(impl.sockets);
    std::deque<std::function<void()>> completions;
    completions.swap(impl.completions);
    std::vector<std::function<void()>> posted;
    {
        const std::lock_guard lock(impl.posted_mutex);
        posted.swap(impl.posted);
    }
    std::map<TimerId, Impl::Timer> timers;
    timers.swap(impl.timers);
    impl.timer_order.clear();
    for (auto& [fd, slot] : sockets) {
        if (slot.owner_handle != nullptr) {
            *slot.owner_handle = kInvalidHandle;
        }
        ::close(fd);
    }
    impl.outstanding = 0;
    sockets.clear();
    completions.clear();
    posted.clear();
    timers.clear();
    ::close(impl.wake_pipe[0]);
    ::close(impl.wake_pipe[1]);
    ::close(impl.poller);
}

std::size_t Reactor::run_once(std::chrono::milliseconds max_wait) {
    using namespace std::chrono;
    Impl& impl = *impl_;
    milliseconds wait = std::max(max_wait, milliseconds(0));
    if (!impl.completions.empty()) {
        wait = milliseconds(0);
    }
    {
        const std::lock_guard lock(impl.posted_mutex);
        if (!impl.posted.empty()) {
            wait = milliseconds(0);
        }
    }
    if (!impl.timer_order.empty()) {
        const auto until = ceil<milliseconds>(impl.timer_order.begin()->first - Impl::Clock::now());
        wait = std::min(wait, std::max(until, milliseconds(0)));
    }

    impl.poll(wait);
    std::size_t ran = impl.run_completions();

    std::vector<std::function<void()>> posted;
    {
        const std::lock_guard lock(impl.posted_mutex);
        posted.swap(impl.posted);
    }
    for (auto& handler : posted) {
        handler();
        ++ran;
    }

    const auto now = Impl::Clock::now();
    std::vector<TimerId> due;
    for (auto it = impl.timer_order.begin(); it != impl.timer_order.end() && it->first <= now; ++it) {
        due.push_back(it->second);
    }
    for (const TimerId id : due) {
        const auto found = impl.timers.find(id);
        if (found == impl.timers.end()) {
            continue;  // cancelled by an earlier handler
        }
        auto handler = std::move(found->second.handler);
        impl.timer_order.erase({found->second.deadline, id});
        impl.timers.erase(found);
        handler();
        ++ran;
    }
    return ran;
}

void Reactor::run() {
    while (!impl_->stop_requested.load()) {
        run_once(std::chrono::hours(1));
    }
    impl_->stop_requested.store(false);
}

bool Reactor::run_until(const std::function<bool()>& done, std::chrono::milliseconds timeout) {
    const auto deadline = Impl::Clock::now() + timeout;
    while (!done()) {
        const auto now = Impl::Clock::now();
        if (now >= deadline) {
            return false;
        }
        const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(deadline - now);
        run_once(std::min(remaining, std::chrono::milliseconds(50)));
    }
    return true;
}

void Reactor::stop() noexcept {
    impl_->stop_requested.store(true);
    impl_->wake();
}

void Reactor::post(std::function<void()> handler) {
    {
        const std::lock_guard lock(impl_->posted_mutex);
        impl_->posted.push_back(std::move(handler));
    }
    impl_->wake();
}

TimerId Reactor::schedule_after(std::chrono::milliseconds delay, std::function<void()> handler) {
    Impl& impl = *impl_;
    const TimerId id = impl.next_timer++;
    const auto deadline = Impl::Clock::now() + std::max(delay, std::chrono::milliseconds(0));
    impl.timers.emplace(id, Impl::Timer{deadline, std::move(handler)});
    impl.timer_order.emplace(deadline, id);
    return id;
}

bool Reactor::cancel_timer(TimerId id) noexcept {
    Impl& impl = *impl_;
    const auto found = impl.timers.find(id);
    if (found == impl.timers.end()) {
        return false;
    }
    impl.timer_order.erase({found->second.deadline, id});
    impl.timers.erase(found);
    return true;
}

std::size_t Reactor::pending_operations() const noexcept { return impl_->outstanding; }

// ------------------------------------------------------------------------------------ TcpSocket

struct TcpSocket::Access {
    static std::shared_ptr<TcpSocket> make(Reactor& reactor, int fd) {
        std::shared_ptr<TcpSocket> created(new TcpSocket(reactor, static_cast<std::uintptr_t>(fd)));
        reactor.impl().track(fd, &created->handle_);
        return created;
    }
};

TcpSocket::TcpSocket(Reactor& reactor, std::uintptr_t handle) noexcept : reactor_(&reactor), handle_(handle) {}

TcpSocket::~TcpSocket() { close(); }

bool TcpSocket::is_open() const noexcept { return handle_ != kInvalidHandle; }

void TcpSocket::close() noexcept {
    if (handle_ == kInvalidHandle) {
        return;
    }
    const int fd = as_fd(handle_);
    handle_ = kInvalidHandle;
    reactor_->impl().close_socket(fd);
}

void TcpSocket::shutdown_send() noexcept {
    if (is_open()) {
        ::shutdown(as_fd(handle_), SHUT_WR);
    }
}

void TcpSocket::connect(Reactor& reactor, const Endpoint& remote, ConnectHandler handler) {
    Reactor::Impl& impl = reactor.impl();
    auto fail_later = [&reactor, &handler](std::error_code error) {
        reactor.post([handler = std::move(handler), error] { handler(error, nullptr); });
    };
    sockaddr_storage address{};
    int length = 0;
    if (!detail::to_sockaddr(remote, address, length)) {
        fail_later(NetErrc::invalid_argument);
        return;
    }
    const int fd = new_socket(address.ss_family);
    if (fd < 0 || !prepare_socket(fd)) {
        const int error = errno;
        if (fd >= 0) {
            ::close(fd);
        }
        fail_later(from_errno(error));
        return;
    }
    auto created = Access::make(reactor, fd);

    // connect() once; afterwards writability means the handshake finished, and SO_ERROR says how.
    bool started = false;
    auto operation = std::make_unique<Operation>();
    operation->attempt = [fd, address, length, started]() mutable -> std::optional<Operation::Result> {
        if (!started) {
            started = true;
            // Not retried on EINTR: a second connect() would fail with EALREADY, while the
            // first one carries on asynchronously, so EINTR is handled like EINPROGRESS.
            const int rc = ::connect(fd, reinterpret_cast<const sockaddr*>(&address), static_cast<socklen_t>(length));
            if (rc == 0) {
                return Operation::Result{{}, 0};
            }
            if (errno == EINPROGRESS || errno == EINTR) {
                return std::nullopt;
            }
            return Operation::Result{from_errno(errno), 0};
        }
        int error = 0;
        socklen_t error_length = sizeof(error);
        if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &error_length) != 0) {
            error = errno;
        }
        return Operation::Result{from_errno(error), 0};
    };
    operation->on_complete = [created, handler = std::move(handler)](std::error_code error, std::size_t) {
        if (!error && created->is_open()) {
            set_no_delay(as_fd(created->handle_));
            handler({}, created);
            return;
        }
        created->close();
        handler(error ? error : make_error_code(NetErrc::operation_aborted), nullptr);
    };
    impl.submit(fd, /*write_side=*/true, std::move(operation));
}

void TcpSocket::read(std::span<std::byte> buffer, IoHandler handler) {
    if (!is_open() || read_pending_) {
        const std::error_code error = is_open() ? NetErrc::operation_in_progress : NetErrc::not_connected;
        reactor_->post([handler = std::move(handler), error] { handler(error, 0); });
        return;
    }
    read_pending_ = true;
    const int fd = as_fd(handle_);
    auto operation = std::make_unique<Operation>();
    operation->attempt = [fd, buffer]() -> std::optional<Operation::Result> {
        for (;;) {
            const ssize_t got = ::recv(fd, buffer.data(), buffer.size(), 0);
            if (got >= 0) {
                return Operation::Result{{}, static_cast<std::size_t>(got)};  // 0 = end of stream
            }
            if (errno == EINTR) {
                continue;
            }
            if (would_block(errno)) {
                return std::nullopt;
            }
            return Operation::Result{from_errno(errno), 0};
        }
    };
    operation->on_complete = [self = shared_from_this(), handler = std::move(handler)](std::error_code error,
                                                                                       std::size_t bytes) {
        self->read_pending_ = false;
        handler(error, bytes);
    };
    reactor_->impl().submit(fd, /*write_side=*/false, std::move(operation));
}

void TcpSocket::write(std::vector<std::span<const std::byte>> buffers, IoHandler handler) {
    if (!is_open() || write_pending_) {
        const std::error_code error = is_open() ? NetErrc::operation_in_progress : NetErrc::not_connected;
        reactor_->post([handler = std::move(handler), error] { handler(error, 0); });
        return;
    }
    std::vector<std::span<const std::byte>> remaining;
    for (const auto& buffer : buffers) {
        if (!buffer.empty()) {
            remaining.push_back(buffer);
        }
    }
    if (remaining.empty()) {
        reactor_->post([handler = std::move(handler)] { handler({}, 0); });
        return;
    }
    write_pending_ = true;
    const int fd = as_fd(handle_);

    // Gather-writes until every byte is out; a partial write keeps the operation parked.
    struct State {
        std::vector<std::span<const std::byte>> remaining;
        std::size_t written{0};
    };
    auto state = std::make_shared<State>();
    state->remaining = std::move(remaining);
    auto operation = std::make_unique<Operation>();
    operation->attempt = [fd, state]() -> std::optional<Operation::Result> {
        while (!state->remaining.empty()) {
            std::array<iovec, 64> iov{};
            const std::size_t count = std::min({state->remaining.size(), iov.size(), kMaxIov});
            for (std::size_t i = 0; i < count; ++i) {
                iov[i].iov_base = const_cast<std::byte*>(state->remaining[i].data());
                iov[i].iov_len = state->remaining[i].size();
            }
            msghdr message{};
            message.msg_iov = iov.data();
            message.msg_iovlen = static_cast<decltype(message.msg_iovlen)>(count);
            const ssize_t put = ::sendmsg(fd, &message, kSendFlags);
            if (put < 0) {
                if (errno == EINTR) {
                    continue;
                }
                if (would_block(errno)) {
                    return std::nullopt;
                }
                return Operation::Result{from_errno(errno), state->written};
            }
            auto left = static_cast<std::size_t>(put);
            state->written += left;
            std::size_t consumed = 0;
            while (consumed < state->remaining.size() && left >= state->remaining[consumed].size()) {
                left -= state->remaining[consumed].size();
                ++consumed;
            }
            state->remaining.erase(state->remaining.begin(),
                                   state->remaining.begin() + static_cast<std::ptrdiff_t>(consumed));
            if (!state->remaining.empty()) {
                state->remaining.front() = state->remaining.front().subspan(left);
            }
        }
        return Operation::Result{{}, state->written};
    };
    operation->on_complete = [self = shared_from_this(), handler = std::move(handler)](std::error_code error,
                                                                                       std::size_t bytes) {
        self->write_pending_ = false;
        handler(error, bytes);
    };
    reactor_->impl().submit(fd, /*write_side=*/true, std::move(operation));
}

Endpoint TcpSocket::local_endpoint() const {
    sockaddr_storage storage{};
    socklen_t length = sizeof(storage);
    if (!is_open() || ::getsockname(as_fd(handle_), reinterpret_cast<sockaddr*>(&storage), &length) != 0) {
        return {};
    }
    return detail::from_sockaddr(storage);
}

Endpoint TcpSocket::remote_endpoint() const {
    sockaddr_storage storage{};
    socklen_t length = sizeof(storage);
    if (!is_open() || ::getpeername(as_fd(handle_), reinterpret_cast<sockaddr*>(&storage), &length) != 0) {
        return {};
    }
    return detail::from_sockaddr(storage);
}

// ---------------------------------------------------------------------------------- TcpListener

struct TcpListener::Access {
    static std::shared_ptr<TcpListener> make(Reactor& reactor, int fd, int family) {
        std::shared_ptr<TcpListener> created(new TcpListener(reactor, static_cast<std::uintptr_t>(fd), family));
        reactor.impl().track(fd, &created->handle_);
        return created;
    }
};

TcpListener::TcpListener(Reactor& reactor, std::uintptr_t handle, int family) noexcept
    : reactor_(&reactor), handle_(handle), family_(family) {}

TcpListener::~TcpListener() { close(); }

bool TcpListener::is_open() const noexcept { return handle_ != kInvalidHandle; }

void TcpListener::close() noexcept {
    if (handle_ == kInvalidHandle) {
        return;
    }
    const int fd = as_fd(handle_);
    handle_ = kInvalidHandle;
    reactor_->impl().close_socket(fd);
}

std::shared_ptr<TcpListener> TcpListener::listen(Reactor& reactor, const Endpoint& local, std::error_code& error,
                                                 int backlog) {
    sockaddr_storage address{};
    int length = 0;
    if (!detail::to_sockaddr(local, address, length)) {
        error = NetErrc::invalid_argument;
        return nullptr;
    }
    const int fd = new_socket(address.ss_family);
    if (fd < 0 || !prepare_socket(fd)) {
        error = from_errno(errno);
        if (fd >= 0) {
            ::close(fd);
        }
        return nullptr;
    }
    // SO_REUSEADDR on POSIX only lets a new listener bind over TIME_WAIT remnants; unlike the
    // Windows option of the same name it never allows two live listeners on one port, which is
    // what SO_EXCLUSIVEADDRUSE guarantees on the IOCP backend.
    const int on = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
    if (::bind(fd, reinterpret_cast<const sockaddr*>(&address), static_cast<socklen_t>(length)) != 0 ||
        ::listen(fd, backlog) != 0) {
        error = from_errno(errno);
        ::close(fd);
        return nullptr;
    }
    error.clear();
    return Access::make(reactor, fd, address.ss_family);
}

void TcpListener::accept(AcceptHandler handler) {
    if (!is_open() || accept_pending_) {
        const std::error_code error = is_open() ? NetErrc::operation_in_progress : NetErrc::not_connected;
        reactor_->post([handler = std::move(handler), error] { handler(error, nullptr); });
        return;
    }
    accept_pending_ = true;
    const int listening = as_fd(handle_);
    auto accepted = std::make_shared<AcceptedFd>();
    auto operation = std::make_unique<Operation>();
    operation->attempt = [listening, accepted]() -> std::optional<Operation::Result> {
        for (;;) {
#if defined(__linux__)
            const int fd = ::accept4(listening, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
#else
            const int fd = ::accept(listening, nullptr, nullptr);
#endif
            if (fd >= 0) {
                if (!prepare_socket(fd)) {
                    const int error = errno;
                    ::close(fd);
                    return Operation::Result{from_errno(error), 0};
                }
                accepted->fd = fd;
                return Operation::Result{{}, 0};
            }
            // A connection that was reset while queued is not this listener's failure.
            if (errno == EINTR || errno == ECONNABORTED || errno == EPROTO) {
                continue;
            }
            if (would_block(errno)) {
                return std::nullopt;
            }
            return Operation::Result{from_errno(errno), 0};
        }
    };
    operation->on_complete = [self = shared_from_this(), accepted, handler = std::move(handler)](std::error_code error,
                                                                                                 std::size_t) {
        self->accept_pending_ = false;
        if (error) {
            handler(error, nullptr);
            return;
        }
        const int fd = accepted->release();
        set_no_delay(fd);
        handler({}, TcpSocket::Access::make(*self->reactor_, fd));
    };
    reactor_->impl().submit(listening, /*write_side=*/false, std::move(operation));
}

Endpoint TcpListener::local_endpoint() const {
    sockaddr_storage storage{};
    socklen_t length = sizeof(storage);
    if (!is_open() || ::getsockname(as_fd(handle_), reinterpret_cast<sockaddr*>(&storage), &length) != 0) {
        return {};
    }
    return detail::from_sockaddr(storage);
}

}  // namespace blackbox::wire
