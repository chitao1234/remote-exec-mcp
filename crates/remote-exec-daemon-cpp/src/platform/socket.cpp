#include "platform/socket.h"

#include <climits>
#include <cstdint>
#include <cstring>

#include "platform/platform.h"

std::size_t bounded_socket_io_size(std::size_t remaining) {
    const std::size_t max_chunk = static_cast<std::size_t>(INT_MAX);
    return remaining > max_chunk ? max_chunk : remaining;
}

SocketAddress::SocketAddress() : family(AF_UNSPEC), socktype(0), protocol(0), address_len(0) {
    std::memset(&address, 0, sizeof(address));
}

sockaddr* SocketAddress::sockaddr_ptr() {
    return reinterpret_cast<sockaddr*>(&address);
}

const sockaddr* SocketAddress::sockaddr_ptr() const {
    return reinterpret_cast<const sockaddr*>(&address);
}

SocketAddressQuery::SocketAddressQuery()
    : family(AF_UNSPEC), socktype(0), protocol(0), passive(false) {
}

UniqueSocket::UniqueSocket() : socket_(INVALID_SOCKET) {
}

UniqueSocket::UniqueSocket(SOCKET socket) : socket_(socket) {
}

UniqueSocket::~UniqueSocket() {
    reset();
}

UniqueSocket::UniqueSocket(UniqueSocket&& other) : socket_(other.release()) {
}

UniqueSocket& UniqueSocket::operator=(UniqueSocket&& other) {
    if (this != &other) {
        reset(other.release());
    }
    return *this;
}

SOCKET UniqueSocket::get() const {
    return socket_;
}

bool UniqueSocket::valid() const {
    return socket_ != INVALID_SOCKET;
}

SOCKET UniqueSocket::release() {
    const SOCKET released = socket_;
    socket_ = INVALID_SOCKET;
    return released;
}

void UniqueSocket::reset(SOCKET socket) {
    if (valid()) {
        close_socket(socket_);
    }
    socket_ = socket;
}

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
