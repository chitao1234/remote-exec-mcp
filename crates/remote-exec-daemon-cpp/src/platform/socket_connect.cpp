#include "platform/socket.h"

#include <cstdint>

#include "platform/platform.h"

SocketConnectResult connect_socket_with_timeout(
    SOCKET socket,
    const sockaddr* address,
    socklen_t address_len,
    unsigned long timeout_ms
) {
    SocketConnectResult result = start_socket_connect(socket, address, address_len);
    if (result.status != SocketConnectStatus::Pending)
        return result;
    const std::uint64_t deadline = platform::monotonic_ms() + timeout_ms;
    for (;;) {
        const std::uint64_t now = platform::monotonic_ms();
        if (now >= deadline) {
            result.status = SocketConnectStatus::TimedOut;
            result.native_error = socket_timeout_error();
            return result;
        }
        const SocketWaitResult wait =
            wait_socket_events(socket, IO_WRITE, static_cast<unsigned long>(deadline - now));
        if (wait.status == SocketWaitStatus::Failed) {
            result.status = SocketConnectStatus::Error;
            result.native_error = wait.native_error;
            return result;
        }
        if (wait.status == SocketWaitStatus::TimedOut) {
            result.status = SocketConnectStatus::TimedOut;
            result.native_error = socket_timeout_error();
            return result;
        }
        result = finish_socket_connect(socket, wait.events);
        if (result.status != SocketConnectStatus::Pending)
            return result;
    }
}
