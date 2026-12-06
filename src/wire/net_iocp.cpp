// Windows backend: I/O completion ports.
//
// Every submitted operation owns a heap-allocated Operation whose OVERLAPPED is handed to
// the kernel. Exactly one completion packet arrives per operation: from the kernel when
// the call started (including immediate success), or posted by us (kFailedKey) when the
// call failed synchronously. That keeps a single, uniform completion path, so handlers
// never run inline from the call that started the operation.

#ifndef _WIN32
#error "net_iocp.cpp is the Windows (IOCP) backend"
#endif

#include "blackbox/wire/net.hpp"

#include "socket_headers.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <type_traits>
#include <utility>

namespace blackbox::wire {

namespace {

constexpr ULONG_PTR kIoKey = 1;
constexpr ULONG_PTR kWakeKey = 2;
constexpr ULONG_PTR kFailedKey = 3;
constexpr ULONG_PTR kStatusCancelled = 0xC000'0120u;
constexpr DWORD kAcceptAddressLength = sizeof(sockaddr_storage) + 16;
constexpr std::uintptr_t kInvalidHandle = std::numeric_limits<std::uintptr_t>::max();
constexpr ULONG kMaxWsaBufferLength = std::numeric_limits<ULONG>::max();

static_assert(std::is_same_v<SOCKET, std::uintptr_t>, "SOCKET is stored as std::uintptr_t");

struct Operation;

// OVERLAPPED must be the first member so the kernel's OVERLAPPED* maps back to us.
struct OverlappedBox {
    OVERLAPPED overlapped;
    Operation* owner;
};
static_assert(std::is_standard_layout_v<OverlappedBox>);

struct Operation {
    OverlappedBox box{};
    SOCKET socket{INVALID_SOCKET};
    int forced_error{0};
    std::function<void(std::error_code, DWORD)> on_complete;
    SOCKET accepted{INVALID_SOCKET};  // AcceptEx: the socket being accepted into
    std::array<char, 2 * kAcceptAddressLength> address_buffer{};
    std::vector<WSABUF> buffers;
};

std::error_code from_native(int code) {
    switch (code) {
        case 0:
            return {};
        case ERROR_OPERATION_ABORTED:
            return NetErrc::operation_aborted;
        case WSAECONNREFUSED:
        case ERROR_CONNECTION_REFUSED:
            return NetErrc::connection_refused;
        case WSAECONNRESET:
        case ERROR_NETNAME_DELETED:
            return NetErrc::connection_reset;
        case WSAECONNABORTED:
        case ERROR_CONNECTION_ABORTED:
            return NetErrc::connection_aborted;
        case WSAETIMEDOUT:
        case ERROR_SEM_TIMEOUT:
            return NetErrc::timed_out;
        case WSAEADDRINUSE:
            return NetErrc::address_in_use;
        case WSAEADDRNOTAVAIL:
            return NetErrc::address_not_available;
        case WSAENETUNREACH:
        case WSAEHOSTUNREACH:
        case ERROR_NETWORK_UNREACHABLE:
        case ERROR_HOST_UNREACHABLE:
            return NetErrc::network_unreachable;
        case WSAENOTCONN:
        case WSAENOTSOCK:
            return NetErrc::not_connected;
        case WSAEINVAL:
            return NetErrc::invalid_argument;
        default:
            return {code, std::system_category()};
    }
}

SOCKET as_socket(std::uintptr_t handle) noexcept {
    return static_cast<SOCKET>(handle);
}

void set_no_delay(SOCKET socket) noexcept {
    const BOOL enabled = TRUE;
    setsockopt(socket, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&enabled), sizeof(enabled));
}

int address_length(int family) noexcept {
    return family == AF_INET6 ? static_cast<int>(sizeof(sockaddr_in6)) : static_cast<int>(sizeof(sockaddr_in));
}

}  // namespace

// ------------------------------------------------------------------------------------- Reactor

struct Reactor::Impl {
    using Clock = std::chrono::steady_clock;

    struct Timer {
        Clock::time_point deadline;
        std::function<void()> handler;
    };

    HANDLE port{nullptr};
    LPFN_ACCEPTEX accept_ex{nullptr};
    LPFN_CONNECTEX connect_ex{nullptr};

    std::mutex posted_mutex;
    std::vector<std::function<void()>> posted;  // guarded by posted_mutex
    std::atomic<bool> stop_requested{false};

    std::size_t outstanding{0};
    std::map<TimerId, Timer> timers;
    std::set<std::pair<Clock::time_point, TimerId>> timer_order;
    TimerId next_timer{1};
    std::map<SOCKET, std::uintptr_t*> sockets;  // open sockets -> owner's handle field
    bool shutting_down{false};

    Operation* begin(SOCKET socket, std::function<void(std::error_code, DWORD)> on_complete) {
        auto operation = std::make_unique<Operation>();
        operation->box.owner = operation.get();
        operation->socket = socket;
        operation->on_complete = std::move(on_complete);
        ++outstanding;
        return operation.release();
    }

    // The call failed synchronously, so no packet will arrive: deliver the error ourselves.
    void fail(Operation* operation, int error) {
        operation->forced_error = error;
        if (PostQueuedCompletionStatus(port, 0, kFailedKey, &operation->box.overlapped) == 0) {
            throw std::system_error(static_cast<int>(GetLastError()), std::system_category(),
                                    "PostQueuedCompletionStatus");
        }
    }

    [[nodiscard]] bool associate(SOCKET socket) const noexcept {
        return CreateIoCompletionPort(reinterpret_cast<HANDLE>(socket), port, kIoKey, 0) != nullptr;
    }

    void wake() const noexcept { PostQueuedCompletionStatus(port, 0, kWakeKey, nullptr); }

    std::size_t complete(const OVERLAPPED_ENTRY& entry) {
        if (entry.lpOverlapped == nullptr) {
            return 0;  // wake-up
        }
        auto* box = reinterpret_cast<OverlappedBox*>(entry.lpOverlapped);
        std::unique_ptr<Operation> operation(box->owner);
        --outstanding;
        if (shutting_down) {
            if (operation->accepted != INVALID_SOCKET) {
                closesocket(operation->accepted);
            }
            return 0;
        }
        int error = 0;
        if (entry.lpCompletionKey == kFailedKey) {
            error = operation->forced_error;
        } else if (box->overlapped.Internal == kStatusCancelled) {
            error = ERROR_OPERATION_ABORTED;
        } else if (box->overlapped.Internal != 0) {
            DWORD transferred = 0;
            DWORD flags = 0;
            if (WSAGetOverlappedResult(operation->socket, &box->overlapped, &transferred, FALSE, &flags) == FALSE) {
                error = WSAGetLastError();
                if (error == WSAENOTSOCK) {
                    error = ERROR_OPERATION_ABORTED;  // the socket was closed under the operation
                }
            }
        }
        operation->on_complete(from_native(error), entry.dwNumberOfBytesTransferred);
        return 1;
    }
};

Reactor::Reactor() : impl_(std::make_unique<Impl>()) {
    WSADATA data{};
    if (const int rc = WSAStartup(MAKEWORD(2, 2), &data); rc != 0) {
        throw std::system_error(rc, std::system_category(), "WSAStartup");
    }
    impl_->port = CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 1);
    if (impl_->port == nullptr) {
        const auto error = static_cast<int>(GetLastError());
        WSACleanup();
        throw std::system_error(error, std::system_category(), "CreateIoCompletionPort");
    }
    const SOCKET probe = WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, nullptr, 0, WSA_FLAG_OVERLAPPED);
    GUID accept_guid = WSAID_ACCEPTEX;
    GUID connect_guid = WSAID_CONNECTEX;
    DWORD bytes = 0;
    const bool loaded =
        probe != INVALID_SOCKET &&
        WSAIoctl(probe, SIO_GET_EXTENSION_FUNCTION_POINTER, &accept_guid, sizeof(accept_guid), &impl_->accept_ex,
                 sizeof(impl_->accept_ex), &bytes, nullptr, nullptr) == 0 &&
        WSAIoctl(probe, SIO_GET_EXTENSION_FUNCTION_POINTER, &connect_guid, sizeof(connect_guid), &impl_->connect_ex,
                 sizeof(impl_->connect_ex), &bytes, nullptr, nullptr) == 0;
    const int error = WSAGetLastError();
    if (probe != INVALID_SOCKET) {
        closesocket(probe);
    }
    if (!loaded) {
        CloseHandle(impl_->port);
        WSACleanup();
        throw std::system_error(error, std::system_category(), "loading AcceptEx/ConnectEx");
    }
}

Reactor::~Reactor() {
    Impl& impl = *impl_;
    impl.shutting_down = true;
    for (auto& [socket, handle] : impl.sockets) {
        *handle = kInvalidHandle;
        closesocket(socket);
    }
    impl.sockets.clear();
    // Every operation's OVERLAPPED must stay alive until its packet arrives.
    const auto deadline = Impl::Clock::now() + std::chrono::seconds(5);
    std::array<OVERLAPPED_ENTRY, 64> entries{};
    while (impl.outstanding > 0 && Impl::Clock::now() < deadline) {
        ULONG count = 0;
        if (GetQueuedCompletionStatusEx(impl.port, entries.data(), static_cast<ULONG>(entries.size()), &count, 100,
                                        FALSE) != 0) {
            for (ULONG i = 0; i < count; ++i) {
                impl.complete(entries[i]);
            }
        }
    }
    {
        std::vector<std::function<void()>> discarded;
        const std::lock_guard lock(impl.posted_mutex);
        discarded.swap(impl.posted);
    }
    impl.timers.clear();
    impl.timer_order.clear();
    CloseHandle(impl.port);
    WSACleanup();
}

std::size_t Reactor::run_once(std::chrono::milliseconds max_wait) {
    using namespace std::chrono;
    Impl& impl = *impl_;
    milliseconds wait = std::max(max_wait, milliseconds(0));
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
    const auto timeout = static_cast<DWORD>(std::min<long long>(wait.count(), 0xFFFF'FFFELL));

    std::array<OVERLAPPED_ENTRY, 64> entries{};
    ULONG count = 0;
    if (GetQueuedCompletionStatusEx(impl.port, entries.data(), static_cast<ULONG>(entries.size()), &count, timeout,
                                    FALSE) == 0) {
        const DWORD error = GetLastError();
        if (error != WAIT_TIMEOUT) {
            throw std::system_error(static_cast<int>(error), std::system_category(), "GetQueuedCompletionStatusEx");
        }
        count = 0;
    }
    std::size_t ran = 0;
    for (ULONG i = 0; i < count; ++i) {
        ran += impl.complete(entries[i]);
    }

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

std::size_t Reactor::pending_operations() const noexcept {
    return impl_->outstanding;
}

// ------------------------------------------------------------------------------------ TcpSocket

struct TcpSocket::Access {
    struct WriteState {
        std::vector<std::span<const std::byte>> remaining;
        std::size_t written{0};
        IoHandler handler;
    };

    static std::shared_ptr<TcpSocket> make(Reactor& reactor, SOCKET socket) {
        std::shared_ptr<TcpSocket> created(new TcpSocket(reactor, static_cast<std::uintptr_t>(socket)));
        reactor.impl().sockets[socket] = &created->handle_;
        return created;
    }

    static void submit_write(const std::shared_ptr<TcpSocket>& self, const std::shared_ptr<WriteState>& state) {
        Reactor::Impl& impl = self->reactor_->impl();
        if (!self->is_open()) {
            self->write_pending_ = false;
            self->reactor_->post([state] { state->handler(NetErrc::operation_aborted, state->written); });
            return;
        }
        const SOCKET socket = as_socket(self->handle_);
        Operation* operation = impl.begin(socket, [self, state](std::error_code error, DWORD bytes) {
            state->written += bytes;
            if (!error) {
                std::size_t left = bytes;
                auto& remaining = state->remaining;
                std::size_t consumed = 0;
                while (consumed < remaining.size() && left >= remaining[consumed].size()) {
                    left -= remaining[consumed].size();
                    ++consumed;
                }
                remaining.erase(remaining.begin(), remaining.begin() + static_cast<std::ptrdiff_t>(consumed));
                if (!remaining.empty()) {
                    remaining.front() = remaining.front().subspan(left);
                    submit_write(self, state);  // partial write: continue with the rest
                    return;
                }
            }
            self->write_pending_ = false;
            state->handler(error, state->written);
        });
        for (const auto& buffer : state->remaining) {
            WSABUF wsa{};
            wsa.len = static_cast<ULONG>(std::min<std::size_t>(buffer.size(), kMaxWsaBufferLength));
            wsa.buf = const_cast<CHAR*>(reinterpret_cast<const CHAR*>(buffer.data()));
            operation->buffers.push_back(wsa);
            if (buffer.size() > kMaxWsaBufferLength) {
                break;  // the remainder goes out after this part completes
            }
        }
        if (WSASend(socket, operation->buffers.data(), static_cast<DWORD>(operation->buffers.size()), nullptr, 0,
                    &operation->box.overlapped, nullptr) == SOCKET_ERROR) {
            if (const int error = WSAGetLastError(); error != WSA_IO_PENDING) {
                impl.fail(operation, error);
            }
        }
    }
};

TcpSocket::TcpSocket(Reactor& reactor, std::uintptr_t handle) noexcept : reactor_(&reactor), handle_(handle) {}

TcpSocket::~TcpSocket() {
    close();
}

bool TcpSocket::is_open() const noexcept {
    return handle_ != kInvalidHandle;
}

void TcpSocket::close() noexcept {
    if (handle_ == kInvalidHandle) {
        return;
    }
    const SOCKET socket = as_socket(handle_);
    handle_ = kInvalidHandle;
    reactor_->impl().sockets.erase(socket);
    closesocket(socket);
}

void TcpSocket::shutdown_send() noexcept {
    if (is_open()) {
        shutdown(as_socket(handle_), SD_SEND);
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
    const SOCKET socket = WSASocketW(address.ss_family, SOCK_STREAM, IPPROTO_TCP, nullptr, 0, WSA_FLAG_OVERLAPPED);
    if (socket == INVALID_SOCKET) {
        fail_later(from_native(WSAGetLastError()));
        return;
    }
    // ConnectEx requires a bound socket.
    sockaddr_storage any{};
    any.ss_family = address.ss_family;
    if (bind(socket, reinterpret_cast<const sockaddr*>(&any), address_length(address.ss_family)) == SOCKET_ERROR ||
        !impl.associate(socket)) {
        const int error = WSAGetLastError();
        closesocket(socket);
        fail_later(from_native(error));
        return;
    }
    auto created = Access::make(reactor, socket);
    Operation* operation = impl.begin(socket, [created, handler = std::move(handler)](std::error_code error, DWORD) {
        if (!error && created->is_open()) {
            setsockopt(as_socket(created->handle_), SOL_SOCKET, SO_UPDATE_CONNECT_CONTEXT, nullptr, 0);
            set_no_delay(as_socket(created->handle_));
            handler({}, created);
            return;
        }
        created->close();
        handler(error ? error : make_error_code(NetErrc::operation_aborted), nullptr);
    });
    if (impl.connect_ex(socket, reinterpret_cast<const sockaddr*>(&address), length, nullptr, 0, nullptr,
                        &operation->box.overlapped) == FALSE) {
        if (const int error = WSAGetLastError(); error != ERROR_IO_PENDING) {
            impl.fail(operation, error);
        }
    }
}

void TcpSocket::read(std::span<std::byte> buffer, IoHandler handler) {
    if (!is_open() || read_pending_) {
        const std::error_code error = is_open() ? NetErrc::operation_in_progress : NetErrc::not_connected;
        reactor_->post([handler = std::move(handler), error] { handler(error, 0); });
        return;
    }
    Reactor::Impl& impl = reactor_->impl();
    read_pending_ = true;
    const SOCKET socket = as_socket(handle_);
    Operation* operation = impl.begin(socket, [self = shared_from_this(), handler = std::move(handler)](
                                                  std::error_code error, DWORD bytes) {
        self->read_pending_ = false;
        handler(error, bytes);
    });
    WSABUF wsa{};
    wsa.len = static_cast<ULONG>(std::min<std::size_t>(buffer.size(), kMaxWsaBufferLength));
    wsa.buf = reinterpret_cast<CHAR*>(buffer.data());
    operation->buffers.push_back(wsa);
    DWORD flags = 0;
    if (WSARecv(socket, operation->buffers.data(), 1, nullptr, &flags, &operation->box.overlapped, nullptr) ==
        SOCKET_ERROR) {
        if (const int error = WSAGetLastError(); error != WSA_IO_PENDING) {
            impl.fail(operation, error);
        }
    }
}

void TcpSocket::write(std::vector<std::span<const std::byte>> buffers, IoHandler handler) {
    if (!is_open() || write_pending_) {
        const std::error_code error = is_open() ? NetErrc::operation_in_progress : NetErrc::not_connected;
        reactor_->post([handler = std::move(handler), error] { handler(error, 0); });
        return;
    }
    auto state = std::make_shared<Access::WriteState>();
    for (const auto& buffer : buffers) {
        if (!buffer.empty()) {
            state->remaining.push_back(buffer);
        }
    }
    state->handler = std::move(handler);
    if (state->remaining.empty()) {
        reactor_->post([state] { state->handler({}, 0); });
        return;
    }
    write_pending_ = true;
    Access::submit_write(shared_from_this(), state);
}

Endpoint TcpSocket::local_endpoint() const {
    sockaddr_storage storage{};
    int length = sizeof(storage);
    if (!is_open() || getsockname(as_socket(handle_), reinterpret_cast<sockaddr*>(&storage), &length) != 0) {
        return {};
    }
    return detail::from_sockaddr(storage);
}

Endpoint TcpSocket::remote_endpoint() const {
    sockaddr_storage storage{};
    int length = sizeof(storage);
    if (!is_open() || getpeername(as_socket(handle_), reinterpret_cast<sockaddr*>(&storage), &length) != 0) {
        return {};
    }
    return detail::from_sockaddr(storage);
}

// ---------------------------------------------------------------------------------- TcpListener

struct TcpListener::Access {
    static std::shared_ptr<TcpListener> make(Reactor& reactor, SOCKET socket, int family) {
        std::shared_ptr<TcpListener> created(new TcpListener(reactor, static_cast<std::uintptr_t>(socket), family));
        reactor.impl().sockets[socket] = &created->handle_;
        return created;
    }
};

TcpListener::TcpListener(Reactor& reactor, std::uintptr_t handle, int family) noexcept
    : reactor_(&reactor), handle_(handle), family_(family) {}

TcpListener::~TcpListener() {
    close();
}

bool TcpListener::is_open() const noexcept {
    return handle_ != kInvalidHandle;
}

void TcpListener::close() noexcept {
    if (handle_ == kInvalidHandle) {
        return;
    }
    const SOCKET socket = as_socket(handle_);
    handle_ = kInvalidHandle;
    reactor_->impl().sockets.erase(socket);
    closesocket(socket);
}

std::shared_ptr<TcpListener> TcpListener::listen(Reactor& reactor, const Endpoint& local, std::error_code& error,
                                                 int backlog) {
    sockaddr_storage address{};
    int length = 0;
    if (!detail::to_sockaddr(local, address, length)) {
        error = NetErrc::invalid_argument;
        return nullptr;
    }
    const SOCKET socket = WSASocketW(address.ss_family, SOCK_STREAM, IPPROTO_TCP, nullptr, 0, WSA_FLAG_OVERLAPPED);
    if (socket == INVALID_SOCKET) {
        error = from_native(WSAGetLastError());
        return nullptr;
    }
    const BOOL exclusive = TRUE;
    setsockopt(socket, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive), sizeof(exclusive));
    if (bind(socket, reinterpret_cast<const sockaddr*>(&address), length) == SOCKET_ERROR ||
        ::listen(socket, backlog) == SOCKET_ERROR || !reactor.impl().associate(socket)) {
        error = from_native(WSAGetLastError());
        closesocket(socket);
        return nullptr;
    }
    error.clear();
    return Access::make(reactor, socket, address.ss_family);
}

void TcpListener::accept(AcceptHandler handler) {
    if (!is_open() || accept_pending_) {
        const std::error_code error = is_open() ? NetErrc::operation_in_progress : NetErrc::not_connected;
        reactor_->post([handler = std::move(handler), error] { handler(error, nullptr); });
        return;
    }
    Reactor::Impl& impl = reactor_->impl();
    const SOCKET accepted = WSASocketW(family_, SOCK_STREAM, IPPROTO_TCP, nullptr, 0, WSA_FLAG_OVERLAPPED);
    if (accepted == INVALID_SOCKET) {
        const std::error_code error = from_native(WSAGetLastError());
        reactor_->post([handler = std::move(handler), error] { handler(error, nullptr); });
        return;
    }
    accept_pending_ = true;
    const SOCKET listening = as_socket(handle_);
    Operation* operation =
        impl.begin(listening, [self = shared_from_this(), accepted, listening, handler = std::move(handler)](
                                  std::error_code error, DWORD) {
            self->accept_pending_ = false;
            if (error) {
                closesocket(accepted);
                handler(error, nullptr);
                return;
            }
            Reactor::Impl& reactor_impl = self->reactor_->impl();
            setsockopt(accepted, SOL_SOCKET, SO_UPDATE_ACCEPT_CONTEXT, reinterpret_cast<const char*>(&listening),
                       sizeof(listening));
            if (!reactor_impl.associate(accepted)) {
                const std::error_code associate_error = from_native(static_cast<int>(GetLastError()));
                closesocket(accepted);
                handler(associate_error, nullptr);
                return;
            }
            set_no_delay(accepted);
            handler({}, TcpSocket::Access::make(*self->reactor_, accepted));
        });
    operation->accepted = accepted;
    DWORD received = 0;
    if (impl.accept_ex(listening, accepted, operation->address_buffer.data(), 0, kAcceptAddressLength,
                       kAcceptAddressLength, &received, &operation->box.overlapped) == FALSE) {
        if (const int error = WSAGetLastError(); error != ERROR_IO_PENDING) {
            impl.fail(operation, error);
        }
    }
}

Endpoint TcpListener::local_endpoint() const {
    sockaddr_storage storage{};
    int length = sizeof(storage);
    if (!is_open() || getsockname(as_socket(handle_), reinterpret_cast<sockaddr*>(&storage), &length) != 0) {
        return {};
    }
    return detail::from_sockaddr(storage);
}

}  // namespace blackbox::wire
