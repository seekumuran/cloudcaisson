#pragma once

// Internal: platform socket headers and sockaddr conversion helpers.

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mswsock.h>
#include <windows.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#endif

#include "blackbox/wire/net.hpp"

namespace blackbox::wire::detail {

/// Fills `storage`/`length` for a numeric endpoint; false if the address is not numeric.
[[nodiscard]] bool to_sockaddr(const Endpoint& endpoint, sockaddr_storage& storage, int& length) noexcept;
[[nodiscard]] Endpoint from_sockaddr(const sockaddr_storage& storage);

}  // namespace blackbox::wire::detail
