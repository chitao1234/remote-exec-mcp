#include "platform/platform_macro.h"
#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX

#include "platform/socket.h"

#include <arpa/inet.h>
#include <cerrno>
#include <climits>
#include <cstring>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sstream>
#include <stdexcept>
#include <string>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>

#include "platform/platform.h"
#include "platform/posix_eintr.h"
#include "platform/posix_fd.h"
#include "platform/posix_signal.h"
#include "remote_exec_cpp_config.h"

#if REMOTE_EXEC_CPP_HAVE_ACCEPT4 && REMOTE_EXEC_CPP_HAVE_SOCK_CLOEXEC
extern "C" int accept4(int, sockaddr*, socklen_t*, int);
#endif

namespace {

int send_without_sigpipe_flags(int flags) {
#if REMOTE_EXEC_CPP_HAVE_MSG_NOSIGNAL
    return flags | MSG_NOSIGNAL;
#else
    return flags;
#endif
}

std::string socket_error_message_from_code(const std::string& operation, int error) {
    std::ostringstream out;
    out << operation << " failed";
    out << ": " << errno_error::message_from_errno(error) << " (errno " << error << ")";
    return out.str();
}

void throw_socket_option_error(const std::string& option, int error) {
    throw std::runtime_error(socket_error_message_from_code("setsockopt(" + option + ")", error));
}

bool set_socket_cloexec_flag(SOCKET socket) {
    return posix_fd::set_cloexec(socket);
}

void apply_socket_sigpipe_policy(SOCKET socket) {
#if !REMOTE_EXEC_CPP_HAVE_MSG_NOSIGNAL && REMOTE_EXEC_CPP_HAVE_SO_NOSIGPIPE
    int yes = 1;
    (void)posix_eintr::retry<int>([&]() {
        return setsockopt(socket, SOL_SOCKET, SO_NOSIGPIPE, &yes, sizeof(yes));
    });
#else
    (void)socket;
#endif
}

int get_socket_name(SOCKET socket, sockaddr* address, socklen_t* address_len) {
    return posix_eintr::retry<int>([&]() { return getsockname(socket, address, address_len); });
}

std::string gai_error_message(const std::string& operation, int status) {
    std::ostringstream out;
    out << operation << " failed";
    out << ": " << gai_strerror(status);
    return out.str();
}

} // namespace

void close_socket(SOCKET socket) {
    const int error = errno;
    posix_fd::close_ignoring_errors(socket);
    errno = error;
}

void shutdown_socket(SOCKET socket) {
    (void)posix_eintr::retry<int>([&]() { return shutdown(socket, SHUT_RDWR); });
}

int shutdown_socket_send(SOCKET socket) {
    return posix_eintr::retry<int>([&]() { return shutdown(socket, SHUT_WR); });
}

bool set_socket_cloexec(SOCKET socket) {
    return set_socket_cloexec_flag(socket);
}

SOCKET create_socket_cloexec(int family, int type, int protocol) {
    SOCKET created = INVALID_SOCKET;
#if REMOTE_EXEC_CPP_HAVE_SOCK_CLOEXEC
    created =
        posix_eintr::retry<int>([&]() { return socket(family, type | SOCK_CLOEXEC, protocol); });
    if (created != INVALID_SOCKET) {
        apply_socket_sigpipe_policy(created);
        return created;
    }
    if (errno != EINVAL) {
        return INVALID_SOCKET;
    }
#endif
    created = posix_eintr::retry<int>([&]() { return socket(family, type, protocol); });
    if (created == INVALID_SOCKET) {
        return INVALID_SOCKET;
    }
    if (set_socket_cloexec_flag(created)) {
        apply_socket_sigpipe_policy(created);
        return created;
    }
    const int cloexec_error = errno;
    close_socket(created);
    errno = cloexec_error;
    return INVALID_SOCKET;
}

void set_socket_timeout_ms(SOCKET socket, unsigned long timeout_ms) {
    timeval value;
    value.tv_sec = static_cast<long>(timeout_ms / 1000UL);
    value.tv_usec = static_cast<long>((timeout_ms % 1000UL) * 1000UL);
    if (posix_eintr::retry<int>([&]() {
            return setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO, &value, sizeof(value));
        })
        != 0) {
        throw_socket_option_error("SO_RCVTIMEO", errno);
    }
    if (posix_eintr::retry<int>([&]() {
            return setsockopt(socket, SOL_SOCKET, SO_SNDTIMEO, &value, sizeof(value));
        })
        != 0) {
        throw_socket_option_error("SO_SNDTIMEO", errno);
    }
}

bool socket_set_nonblocking(SOCKET socket, bool enabled) {
    return posix_fd::set_nonblocking(socket, enabled);
}

const char* socket_nonblocking_operation() {
    return "fcntl";
}

int last_socket_error() {
    return errno;
}

void set_last_socket_error(int error) {
    errno = error;
}

int socket_timeout_error() {
    return ETIMEDOUT;
}

const char* socket_error_kind(int error) {
    switch (error) {
    case EADDRINUSE:
        return "address_in_use";
    case EACCES:
    case EPERM:
        return "permission_denied";
    case EADDRNOTAVAIL:
        return "address_not_available";
    case ECONNREFUSED:
        return "connection_refused";
    case ECONNRESET:
        return "connection_reset";
    case ETIMEDOUT:
        return "timed_out";
    case ENETUNREACH:
        return "network_unreachable";
    case EHOSTUNREACH:
        return "host_unreachable";
    default:
        return "other";
    }
}

bool socket_error_is_address_in_use(int error) {
    return error == EADDRINUSE;
}

std::string socket_error_message(const std::string& operation) {
    return socket_error_message_from_code(operation, last_socket_error());
}

std::string socket_error_message(const std::string& operation, int error) {
    return socket_error_message_from_code(operation, error);
}

bool would_block_error(int error) {
    return error == EAGAIN || error == EWOULDBLOCK;
}

bool peer_disconnected_send_error(int error) {
    return error == EPIPE || error == ECONNRESET || error == ENOTCONN;
}

bool udp_peer_unreachable_receive_error(int error) {
    return error == ECONNREFUSED;
}

bool socket_connect_pending_error(int error) {
    return error == EINPROGRESS || error == EINTR || error == EALREADY || would_block_error(error);
}

bool accept_connection_aborted_error(int error) {
    return error == ECONNABORTED;
}

NetworkSession::NetworkSession() {
    if (posix_signal::ignore_signal(SIGPIPE) != 0) {
        throw std::runtime_error(socket_error_message_from_code("sigaction(SIGPIPE)", errno));
    }
}

NetworkSession::~NetworkSession() {
}

bool resolve_socket_addresses(
    const char* node,
    const char* service,
    const SocketAddressQuery& query,
    std::vector<SocketAddress>* addresses,
    std::string* error
) {
    addresses->clear();

    addrinfo hints;
    std::memset(&hints, 0, sizeof(hints));
#if REMOTE_EXEC_CPP_HAVE_IPV6
    hints.ai_family = query.family;
#else
    hints.ai_family = AF_INET;
#endif
    hints.ai_socktype = query.socktype;
    hints.ai_protocol = query.protocol;
    hints.ai_flags = query.passive ? AI_PASSIVE : 0;

    addrinfo* result = nullptr;
    const int status = posix_eintr::retry_eai_system([&]() {
        return getaddrinfo(node, service, &hints, &result);
    });
    if (status != 0 || result == nullptr) {
        if (error != nullptr) {
            *error = gai_error_message("getaddrinfo", status);
        }
        return false;
    }

    for (addrinfo* current = result; current != nullptr; current = current->ai_next) {
        if (current->ai_addrlen > sizeof(SocketAddress().address)) {
            continue;
        }
        SocketAddress address;
        address.family = current->ai_family;
        address.socktype = current->ai_socktype;
        address.protocol = current->ai_protocol;
        address.address_len = static_cast<socklen_t>(current->ai_addrlen);
        std::memcpy(&address.address, current->ai_addr, current->ai_addrlen);
        addresses->push_back(address);
    }
    freeaddrinfo(result);

    if (addresses->empty()) {
        if (error != nullptr) {
            *error = "getaddrinfo failed: no usable socket addresses";
        }
        return false;
    }
    return true;
}

std::string numeric_socket_address(const sockaddr* address, socklen_t address_len) {
    char host[NI_MAXHOST];
    char service[NI_MAXSERV];
    const int result = posix_eintr::retry_eai_system([&]() {
        return getnameinfo(
            address,
            address_len,
            host,
            static_cast<socklen_t>(sizeof(host)),
            service,
            static_cast<socklen_t>(sizeof(service)),
            NI_NUMERICHOST | NI_NUMERICSERV
        );
    });
    if (result != 0) {
        return "unknown:0";
    }

#if REMOTE_EXEC_CPP_HAVE_IPV6
    if (address->sa_family == AF_INET6) {
        return "[" + std::string(host) + "]:" + std::string(service);
    }
#endif
    return std::string(host) + ":" + std::string(service);
}

SocketWaitResult wait_socket_events(SOCKET socket, int interest, unsigned long timeout_ms) {
    struct pollfd descriptor;
    descriptor.fd = socket;
    descriptor.events = 0;
    if ((interest & IO_READ) != 0)
        descriptor.events |= POLLIN;
    if ((interest & IO_WRITE) != 0)
        descriptor.events |= POLLOUT;
    descriptor.revents = 0;

    const int ready = posix_eintr::poll_for_ms(&descriptor, 1, timeout_ms);
    SocketWaitResult result;
    if (ready < 0) {
        result.status = SocketWaitStatus::Failed;
        result.native_error = errno;
        return result;
    }
    if (ready == 0)
        return result;
    if ((descriptor.revents & POLLNVAL) != 0) {
        result.status = SocketWaitStatus::Failed;
        result.native_error = EBADF;
        return result;
    }
    result.status = SocketWaitStatus::Ready;
    result.events.readable = (descriptor.revents & (POLLIN | POLLHUP)) != 0;
    result.events.writable = (descriptor.revents & POLLOUT) != 0;
    result.events.exceptional = (descriptor.revents & POLLERR) != 0;
    return result;
}

int wait_socket_readable(SOCKET socket, unsigned long timeout_ms) {
    const SocketWaitResult result = wait_socket_events(socket, IO_READ, timeout_ms);
    if (result.status == SocketWaitStatus::Failed) {
        set_last_socket_error(result.native_error);
        return -1;
    }
    if (result.status == SocketWaitStatus::Ready && result.events.exceptional)
        return -1;
    return result.status == SocketWaitStatus::Ready ? 1 : 0;
}

int wait_socket_writable(SOCKET socket, unsigned long timeout_ms) {
    const SocketWaitResult result = wait_socket_events(socket, IO_WRITE, timeout_ms);
    if (result.status == SocketWaitStatus::Failed) {
        set_last_socket_error(result.native_error);
        return -1;
    }
    return result.status == SocketWaitStatus::Ready ? 1 : 0;
}

SocketConnectResult start_socket_connect(
    SOCKET socket,
    const sockaddr* address,
    socklen_t address_len
) {
    SocketConnectResult result;
    if (connect_socket(socket, address, address_len) == 0) {
        result.status = SocketConnectStatus::Connected;
        return result;
    }
    result.native_error = last_socket_error();
    if (!socket_connect_pending_error(result.native_error)) {
        result.status = SocketConnectStatus::Failed;
    }
    return result;
}

SocketConnectResult finish_socket_connect(SOCKET socket, const SocketReadyEvents& events) {
    SocketConnectResult result;
    if (!events.writable && !events.exceptional)
        return result;
    int socket_error = 0;
    socklen_t socket_error_len = static_cast<socklen_t>(sizeof(socket_error));
    if (posix_eintr::retry<int>([&]() {
            return getsockopt(socket, SOL_SOCKET, SO_ERROR, &socket_error, &socket_error_len);
        })
        != 0) {
        result.status = SocketConnectStatus::Error;
        result.native_error = errno;
        return result;
    }
    if (socket_error != 0) {
        result.status = SocketConnectStatus::Failed;
        result.native_error = socket_error;
    } else if (events.exceptional) {
        result.status = SocketConnectStatus::Failed;
        result.native_error = ENOTCONN;
    } else {
        result.status = SocketConnectStatus::Connected;
    }
    return result;
}

int set_socket_nodelay(SOCKET socket) {
    const int yes = 1;
    return posix_eintr::retry<int>([&]() {
        return setsockopt(socket, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof(yes));
    });
}

int set_socket_reuseaddr(SOCKET socket) {
    int yes = 1;
    return posix_eintr::retry<int>([&]() {
        return setsockopt(socket, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    });
}

int set_socket_ipv6_only(SOCKET socket) {
#if REMOTE_EXEC_CPP_HAVE_IPV6 && REMOTE_EXEC_CPP_HAVE_IPV6_V6ONLY
    int yes = 1;
    return posix_eintr::retry<int>([&]() {
        return setsockopt(socket, IPPROTO_IPV6, IPV6_V6ONLY, &yes, sizeof(yes));
    });
#else
    (void)socket;
    return 0;
#endif
}

int recv_bounded(SOCKET client, char* data, std::size_t remaining, int flags) {
    return posix_eintr::retry<int>([&]() {
        return recv(client, data, static_cast<int>(bounded_socket_io_size(remaining)), flags);
    });
}

int send_bounded(SOCKET client, const char* data, std::size_t remaining, int flags) {
    const int send_flags = send_without_sigpipe_flags(flags);
    return posix_eintr::retry<int>([&]() {
        return send(client, data, static_cast<int>(bounded_socket_io_size(remaining)), send_flags);
    });
}

int recvfrom_bounded(
    SOCKET socket,
    char* data,
    std::size_t size,
    sockaddr* peer_address,
    socklen_t* peer_len
) {
    return posix_eintr::retry<int>([&]() {
        return recvfrom(
            socket,
            data,
            static_cast<int>(bounded_socket_io_size(size)),
            0,
            peer_address,
            peer_len
        );
    });
}

int sendto_bounded(
    SOCKET socket,
    const char* data,
    std::size_t size,
    const sockaddr* peer_address,
    socklen_t peer_len
) {
    if (size > static_cast<std::size_t>(INT_MAX)) {
        errno = EMSGSIZE;
        return -1;
    }
    const int send_flags = send_without_sigpipe_flags(0);
    return posix_eintr::retry<int>([&]() {
        return sendto(socket, data, static_cast<int>(size), send_flags, peer_address, peer_len);
    });
}

int connect_socket(SOCKET socket, const sockaddr* address, socklen_t address_len) {
    return posix_eintr::retry<int>([&]() { return connect(socket, address, address_len); });
}

SOCKET accept_socket(SOCKET listener, sockaddr* peer_address, socklen_t* peer_len) {
    return posix_eintr::retry<int>([&]() { return accept(listener, peer_address, peer_len); });
}

SOCKET accept_socket_cloexec(SOCKET listener, sockaddr* peer_address, socklen_t* peer_len) {
#if REMOTE_EXEC_CPP_HAVE_ACCEPT4 && REMOTE_EXEC_CPP_HAVE_SOCK_CLOEXEC
    SOCKET accepted_with_flags = posix_eintr::retry<int>([&]() {
        return accept4(listener, peer_address, peer_len, SOCK_CLOEXEC);
    });
    if (accepted_with_flags != INVALID_SOCKET) {
        return accepted_with_flags;
    }
    if (errno != EINVAL && errno != ENOSYS) {
        return INVALID_SOCKET;
    }
#endif
    SOCKET client = accept_socket(listener, peer_address, peer_len);
    if (client == INVALID_SOCKET) {
        return client;
    }
    if (set_socket_cloexec(client)) {
        return client;
    }
    const int cloexec_error = last_socket_error();
    close_socket(client);
    errno = cloexec_error;
    return INVALID_SOCKET;
}

int bind_socket(SOCKET socket, const sockaddr* address, socklen_t address_len) {
    return posix_eintr::retry<int>([&]() { return bind(socket, address, address_len); });
}

int listen_socket(SOCKET socket, int backlog) {
    return posix_eintr::retry<int>([&]() { return listen(socket, backlog); });
}

int socket_name(SOCKET socket, sockaddr* address, socklen_t* address_len) {
    return get_socket_name(socket, address, address_len);
}

unsigned short socket_bound_port_or_zero(SOCKET socket) {
    if (socket == INVALID_SOCKET) {
        return 0;
    }

    sockaddr_storage address;
    std::memset(&address, 0, sizeof(address));
    socklen_t address_len = sizeof(address);
    if (get_socket_name(socket, reinterpret_cast<sockaddr*>(&address), &address_len) != 0) {
        return 0;
    }

    if (address.ss_family == AF_INET) {
        const sockaddr_in* ipv4 = reinterpret_cast<const sockaddr_in*>(&address);
        return ntohs(ipv4->sin_port);
    }
#if REMOTE_EXEC_CPP_HAVE_IPV6
    if (address.ss_family == AF_INET6) {
        const sockaddr_in6* ipv6 = reinterpret_cast<const sockaddr_in6*>(&address);
        return ntohs(ipv6->sin6_port);
    }
#endif

    return 0;
}

#endif
