#pragma once
#include "platform/platform_macro.h"

#include <cerrno>
#include <cstring>

#include "platform/socket.h"
#include "test_assert.h"

#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
#include <netinet/in.h>
#include <sys/socket.h>
#endif

namespace test_net {

// NT 3.x takes about ten seconds to reject a closed loopback port. Its
// exceptional readiness may carry no SO_ERROR; the connect result then
// normalizes that failed completion to WSAENOTCONN.
inline unsigned long refused_connect_timeout_ms() {
#if defined(REMOTE_EXEC_CPP_WINDOWS_NT31) || defined(REMOTE_EXEC_CPP_WINDOWS_NT3X)
    return 15000UL;
#else
    return 3000UL;
#endif
}

inline bool is_refused_connect_error(int error) {
#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
#if defined(REMOTE_EXEC_CPP_WINDOWS_NT31) || defined(REMOTE_EXEC_CPP_WINDOWS_NT3X)
    if (error == WSAENOTCONN)
        return true;
#endif
    return error == WSAECONNREFUSED;
#elif defined(REMOTE_EXEC_CPP_PLATFORM_POSIX)
    return error == ECONNREFUSED;
#endif
}

inline bool interrupted(int error) {
#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
    return error == WSAEINTR;
#elif defined(REMOTE_EXEC_CPP_PLATFORM_POSIX)
    return error == EINTR;
#endif
}

// Native mux tests need a connected, reliable byte stream. Windows has no
// AF_UNIX socketpair at the supported API floor, so use a loopback TCP pair.
// Keep SOCKET throughout: a Windows socket does not fit in an int on Win64.
inline void connected_pair(SOCKET sockets[2]) {
#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
    UniqueSocket listener(create_socket_cloexec(AF_INET, SOCK_STREAM, IPPROTO_TCP));
    TEST_ASSERT(listener.valid());
    sockaddr_in address;
    std::memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    TEST_ASSERT_EQ(
        (bind_socket(listener.get(), reinterpret_cast<sockaddr*>(&address), sizeof(address))),
        (0)
    );
    TEST_ASSERT_EQ((listen_socket(listener.get(), 1)), (0));
    socklen_t length = sizeof(address);
    TEST_ASSERT_EQ(
        (socket_name(listener.get(), reinterpret_cast<sockaddr*>(&address), &length)),
        (0)
    );
    UniqueSocket client(create_socket_cloexec(AF_INET, SOCK_STREAM, IPPROTO_TCP));
    TEST_ASSERT(client.valid());
    TEST_ASSERT_EQ(
        (connect_socket(client.get(), reinterpret_cast<sockaddr*>(&address), length)),
        (0)
    );
    TEST_ASSERT_SOCKET_READABLE((listener.get()), (3000UL));
    UniqueSocket server(accept_socket_cloexec(listener.get(), nullptr, nullptr));
    TEST_ASSERT(server.valid());
    // Protocol tests deliberately write one-byte fragments. Disable TCP's
    // small-write delay so the transport choice adds no per-fragment sleep.
    TEST_ASSERT_EQ((set_socket_nodelay(client.get())), (0));
    TEST_ASSERT_EQ((set_socket_nodelay(server.get())), (0));
    sockets[0] = server.release();
    sockets[1] = client.release();
#elif defined(REMOTE_EXEC_CPP_PLATFORM_POSIX)
    TEST_ASSERT_EQ((socketpair(AF_UNIX, SOCK_STREAM, 0, sockets)), (0));
#endif
}

} // namespace test_net
