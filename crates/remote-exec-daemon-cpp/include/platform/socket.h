#pragma once
#include "platform/platform_macro.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
#include "platform/win32_socket_compat.h"
#ifdef REMOTE_EXEC_CPP_WINSOCK1
#define REMOTE_EXEC_CPP_HAVE_IPV6 0
#else
#define REMOTE_EXEC_CPP_HAVE_IPV6 1
#endif
#elif defined(REMOTE_EXEC_CPP_PLATFORM_POSIX)
#include <netdb.h>
#include <sys/socket.h>

#include "remote_exec_cpp_config.h"
typedef int SOCKET;
const int INVALID_SOCKET = -1;
#endif

enum EventInterest : std::uint8_t {
    IO_READ = 1,
    IO_WRITE = 2,
};

struct SocketReadyEvents {
    SocketReadyEvents() : readable(false), writable(false), exceptional(false) {}
    bool readable;
    bool writable;
    bool exceptional;
};

enum class SocketWaitStatus : std::uint8_t { Ready, TimedOut, Failed };

struct SocketWaitResult {
    SocketWaitResult() : status(SocketWaitStatus::TimedOut), events(), native_error(0) {}
    SocketWaitStatus status;
    SocketReadyEvents events;
    int native_error;
};

enum class SocketConnectStatus : std::uint8_t { Pending, Connected, Failed, TimedOut, Error };

struct SocketConnectResult {
    SocketConnectResult() : status(SocketConnectStatus::Pending), native_error(0) {}
    SocketConnectStatus status;
    int native_error;
};

class UniqueSocket {
public:
    UniqueSocket();
    explicit UniqueSocket(SOCKET socket);
    ~UniqueSocket();

    UniqueSocket(UniqueSocket&& other) noexcept;
    UniqueSocket& operator=(UniqueSocket&& other) noexcept;

    UniqueSocket(const UniqueSocket&) = delete;
    UniqueSocket& operator=(const UniqueSocket&) = delete;

    SOCKET get() const;
    bool valid() const;
    SOCKET release();
    void reset(SOCKET socket = INVALID_SOCKET);

private:
    SOCKET socket_;
};

struct SocketAddress {
    SocketAddress();

    sockaddr* sockaddr_ptr();
    const sockaddr* sockaddr_ptr() const;

    int family;
    int socktype;
    int protocol;
    sockaddr_storage address;
    socklen_t address_len;
};

struct SocketAddressQuery {
    SocketAddressQuery();

    int family;
    int socktype;
    int protocol;
    bool passive;
};

class NetworkSession {
public:
    NetworkSession();
    ~NetworkSession();

    NetworkSession(const NetworkSession&) = delete;
    NetworkSession& operator=(const NetworkSession&) = delete;
};

int last_socket_error();
void set_last_socket_error(int error);
int socket_timeout_error();
const char* socket_error_kind(int error);
bool socket_error_is_address_in_use(int error);
bool would_block_error(int error);
bool peer_disconnected_send_error(int error);
bool udp_peer_unreachable_receive_error(int error);
// Errors from a nonblocking connect that mean completion is still pending.
bool socket_connect_pending_error(int error);
bool accept_connection_aborted_error(int error);
std::size_t bounded_socket_io_size(std::size_t remaining);
int recv_bounded(SOCKET client, char* data, std::size_t remaining, int flags);
int send_bounded(SOCKET client, const char* data, std::size_t remaining, int flags);
int recvfrom_bounded(
    SOCKET socket,
    char* data,
    std::size_t size,
    sockaddr* peer_address,
    socklen_t* peer_len
);
int sendto_bounded(
    SOCKET socket,
    const char* data,
    std::size_t size,
    const sockaddr* peer_address,
    socklen_t peer_len
);
bool resolve_socket_addresses(
    const char* node,
    const char* service,
    const SocketAddressQuery& query,
    std::vector<SocketAddress>* addresses,
    std::string* error
);
std::string numeric_socket_address(const sockaddr* address, socklen_t address_len);
std::string socket_error_message(const std::string& operation);
std::string socket_error_message(const std::string& operation, int error);
void close_socket(SOCKET socket);
void shutdown_socket(SOCKET socket);
int shutdown_socket_send(SOCKET socket);
#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
bool set_socket_cloexec(SOCKET socket);
#endif
SOCKET create_socket_cloexec(int family, int type, int protocol);
int connect_socket(SOCKET socket, const sockaddr* address, socklen_t address_len);
SOCKET accept_socket(SOCKET listener, sockaddr* peer_address, socklen_t* peer_len);
SOCKET accept_socket_cloexec(SOCKET listener, sockaddr* peer_address, socklen_t* peer_len);
void set_socket_timeout_ms(SOCKET socket, unsigned long timeout_ms);
bool socket_set_nonblocking(SOCKET socket, bool enabled);
const char* socket_nonblocking_operation();
int wait_socket_readable(SOCKET socket, unsigned long timeout_ms);
int wait_socket_writable(SOCKET socket, unsigned long timeout_ms);
SocketWaitResult wait_socket_events(SOCKET socket, int interest, unsigned long timeout_ms);
// start_socket_connect requires a nonblocking socket. Pending means connect()
// failed with a platform-specific in-progress error; native_error preserves
// the immediate connect error otherwise.
SocketConnectResult start_socket_connect(
    SOCKET socket,
    const sockaddr* address,
    socklen_t address_len
);
// Complete a pending connect using readiness plus the socket's SO_ERROR.
// Exceptional readiness with an empty SO_ERROR is a failed connection and is
// normalized to the platform's not-connected error.
SocketConnectResult finish_socket_connect(SOCKET socket, const SocketReadyEvents& events);
SocketConnectResult connect_socket_with_timeout(
    SOCKET socket,
    const sockaddr* address,
    socklen_t address_len,
    unsigned long timeout_ms
);
int set_socket_nodelay(SOCKET socket);
int set_socket_reuseaddr(SOCKET socket);
int set_socket_ipv6_only(SOCKET socket);
int bind_socket(SOCKET socket, const sockaddr* address, socklen_t address_len);
int listen_socket(SOCKET socket, int backlog);
int socket_name(SOCKET socket, sockaddr* address, socklen_t* address_len);
unsigned short socket_bound_port_or_zero(SOCKET socket);

// Creates a socket for each resolved address in order and asks `attempt` to
// use it. `attempt` returns true when the socket is ready, in which case the
// socket is returned; a false result (or a thrown exception) closes the
// socket and tries the next address. Returns INVALID_SOCKET when no address
// succeeded.
template <typename Attempt>
SOCKET try_create_socket_for_addresses(
    const std::vector<SocketAddress>& addresses,
    Attempt attempt
) {
    SOCKET created = INVALID_SOCKET;
    for (std::size_t i = 0; i < addresses.size(); ++i) {
        const SocketAddress& current = addresses[i];
        created = create_socket_cloexec(current.family, current.socktype, current.protocol);
        if (created == INVALID_SOCKET) {
            continue;
        }
        bool ready = false;
        try {
            ready = attempt(created, current);
        } catch (...) {
            close_socket(created);
            throw;
        }
        if (ready) {
            return created;
        }
        close_socket(created);
        created = INVALID_SOCKET;
    }
    return created;
}
