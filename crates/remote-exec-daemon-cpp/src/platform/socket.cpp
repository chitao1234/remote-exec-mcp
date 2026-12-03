#include "platform/socket.h"

#include <climits>
#include <cstring>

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

UniqueSocket::UniqueSocket(UniqueSocket&& other) noexcept : socket_(other.release()) {
}

UniqueSocket& UniqueSocket::operator=(UniqueSocket&& other) noexcept {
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
