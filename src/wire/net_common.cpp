// Platform-independent parts of the networking layer: error category and endpoints.

#include "blackbox/wire/net.hpp"

#include "socket_headers.hpp"

#include <array>
#include <cstring>

namespace blackbox::wire {

namespace {

class NetCategory final : public std::error_category {
public:
    [[nodiscard]] const char* name() const noexcept override { return "blackbox.net"; }

    [[nodiscard]] std::string message(int value) const override {
        switch (static_cast<NetErrc>(value)) {
            case NetErrc::operation_aborted:
                return "operation aborted";
            case NetErrc::connection_refused:
                return "connection refused";
            case NetErrc::connection_reset:
                return "connection reset by peer";
            case NetErrc::connection_aborted:
                return "connection aborted";
            case NetErrc::end_of_stream:
                return "peer closed the connection with streams still active";
            case NetErrc::timed_out:
                return "timed out";
            case NetErrc::address_in_use:
                return "address already in use";
            case NetErrc::address_not_available:
                return "address not available";
            case NetErrc::network_unreachable:
                return "network unreachable";
            case NetErrc::invalid_argument:
                return "invalid argument";
            case NetErrc::operation_in_progress:
                return "an operation of this kind is already in progress";
            case NetErrc::not_connected:
                return "socket is not open";
            case NetErrc::protocol_error:
                return "CloudCaisson-RPC protocol violation";
            case NetErrc::connection_closed:
                return "connection closed";
            case NetErrc::going_away:
                return "peer is draining and did not process the stream (safe to retry)";
        }
        return "unknown network error";
    }
};

bool parse_port(std::string_view text, std::uint16_t& port) noexcept {
    if (text.empty() || text.size() > 5) {
        return false;
    }
    unsigned value = 0;
    for (const char c : text) {
        if (c < '0' || c > '9') {
            return false;
        }
        value = value * 10 + static_cast<unsigned>(c - '0');
    }
    if (value > 65535) {
        return false;
    }
    port = static_cast<std::uint16_t>(value);
    return true;
}

}  // namespace

const std::error_category& net_category() noexcept {
    static const NetCategory category;
    return category;
}

std::error_code make_error_code(NetErrc code) noexcept {
    return {static_cast<int>(code), net_category()};
}

std::optional<Endpoint> Endpoint::parse(std::string_view text) {
    std::string_view host;
    std::string_view port_text;
    if (!text.empty() && text.front() == '[') {
        const std::size_t close = text.find(']');
        if (close == std::string_view::npos || close + 1 >= text.size() || text[close + 1] != ':') {
            return std::nullopt;
        }
        host = text.substr(1, close - 1);
        port_text = text.substr(close + 2);
    } else {
        const std::size_t colon = text.rfind(':');
        if (colon == std::string_view::npos) {
            return std::nullopt;
        }
        host = text.substr(0, colon);
        port_text = text.substr(colon + 1);
        if (host.find(':') != std::string_view::npos) {
            return std::nullopt;  // IPv6 addresses must be bracketed
        }
    }
    Endpoint endpoint;
    if (!parse_port(port_text, endpoint.port)) {
        return std::nullopt;
    }
    endpoint.address = host == "localhost" ? std::string("127.0.0.1") : std::string(host);
    sockaddr_storage storage{};
    int length = 0;
    if (!detail::to_sockaddr(endpoint, storage, length)) {
        return std::nullopt;
    }
    return detail::from_sockaddr(storage);  // canonical address text
}

std::string Endpoint::to_string() const {
    if (address.find(':') != std::string::npos) {
        return "[" + address + "]:" + std::to_string(port);
    }
    return address + ":" + std::to_string(port);
}

namespace detail {

bool to_sockaddr(const Endpoint& endpoint, sockaddr_storage& storage, int& length) noexcept {
    storage = sockaddr_storage{};
    sockaddr_in v4{};
    if (inet_pton(AF_INET, endpoint.address.c_str(), &v4.sin_addr) == 1) {
        v4.sin_family = AF_INET;
        v4.sin_port = htons(endpoint.port);
        std::memcpy(&storage, &v4, sizeof(v4));
        length = static_cast<int>(sizeof(v4));
        return true;
    }
    sockaddr_in6 v6{};
    if (inet_pton(AF_INET6, endpoint.address.c_str(), &v6.sin6_addr) == 1) {
        v6.sin6_family = AF_INET6;
        v6.sin6_port = htons(endpoint.port);
        std::memcpy(&storage, &v6, sizeof(v6));
        length = static_cast<int>(sizeof(v6));
        return true;
    }
    return false;
}

Endpoint from_sockaddr(const sockaddr_storage& storage) {
    std::array<char, 64> text{};
    Endpoint endpoint;
    if (storage.ss_family == AF_INET) {
        sockaddr_in v4{};
        std::memcpy(&v4, &storage, sizeof(v4));
        if (inet_ntop(AF_INET, &v4.sin_addr, text.data(), text.size()) != nullptr) {
            endpoint.address = text.data();
        }
        endpoint.port = ntohs(v4.sin_port);
    } else if (storage.ss_family == AF_INET6) {
        sockaddr_in6 v6{};
        std::memcpy(&v6, &storage, sizeof(v6));
        if (inet_ntop(AF_INET6, &v6.sin6_addr, text.data(), text.size()) != nullptr) {
            endpoint.address = text.data();
        }
        endpoint.port = ntohs(v6.sin6_port);
    }
    return endpoint;
}

}  // namespace detail

}  // namespace blackbox::wire
