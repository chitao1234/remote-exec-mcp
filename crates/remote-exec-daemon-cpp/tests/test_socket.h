#pragma once

#include <cerrno>
#include <cstring>

#include "platform/socket.h"
#include "test_assert.h"

#ifndef _WIN32
#include <netinet/in.h>
#include <sys/socket.h>
#endif

namespace test_net {

inline bool interrupted(int error) {
#ifdef _WIN32
    return error == WSAEINTR;
#else
    return error == EINTR;
#endif
}

// Native mux tests need a connected, reliable byte stream. Windows has no
// AF_UNIX socketpair at the supported API floor, so use a loopback TCP pair.
// Keep SOCKET throughout: a Windows socket does not fit in an int on Win64.
inline void connected_pair(SOCKET sockets[2]) {
#ifdef _WIN32
    UniqueSocket listener(create_socket_cloexec(AF_INET, SOCK_STREAM, IPPROTO_TCP));
    TEST_ASSERT(listener.valid());
    sockaddr_in address;
    std::memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    TEST_ASSERT(
        bind_socket(listener.get(), reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0
    );
    TEST_ASSERT(listen_socket(listener.get(), 1) == 0);
    socklen_t length = sizeof(address);
    TEST_ASSERT(socket_name(listener.get(), reinterpret_cast<sockaddr*>(&address), &length) == 0);
    UniqueSocket client(create_socket_cloexec(AF_INET, SOCK_STREAM, IPPROTO_TCP));
    TEST_ASSERT(client.valid());
    TEST_ASSERT(connect_socket(client.get(), reinterpret_cast<sockaddr*>(&address), length) == 0);
    TEST_ASSERT(wait_socket_readable(listener.get(), 3000UL) > 0);
    UniqueSocket server(accept_socket_cloexec(listener.get(), nullptr, nullptr));
    TEST_ASSERT(server.valid());
    // Protocol tests deliberately write one-byte fragments. Disable TCP's
    // small-write delay so the transport choice adds no per-fragment sleep.
    const int enabled = 1;
    TEST_ASSERT(
        setsockopt(
            client.get(),
            IPPROTO_TCP,
            TCP_NODELAY,
            reinterpret_cast<const char*>(&enabled),
            sizeof(enabled)
        )
        == 0
    );
    TEST_ASSERT(
        setsockopt(
            server.get(),
            IPPROTO_TCP,
            TCP_NODELAY,
            reinterpret_cast<const char*>(&enabled),
            sizeof(enabled)
        )
        == 0
    );
    sockets[0] = server.release();
    sockets[1] = client.release();
#else
    TEST_ASSERT(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
#endif
}

} // namespace test_net
