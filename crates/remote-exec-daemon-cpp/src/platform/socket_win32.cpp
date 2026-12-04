#include "platform/platform_macro.h"
#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32

#include "platform/socket.h"

#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

#include "platform/platform.h"
#include "platform/win32_dynamic.h"
#include "platform/win32_error.h"
#include "platform/win32_socket_compat.h"
#include "platform/win32_winsock.h"

#include <windows.h>

namespace {

std::string socket_error_message_from_code(const std::string& operation, int error) {
    return error_message_from_code(operation.c_str(), static_cast<unsigned long>(error));
}

void throw_socket_option_error(const std::string& option, int error) {
    throw std::runtime_error(socket_error_message_from_code("setsockopt(" + option + ")", error));
}

int get_socket_name(SOCKET socket, sockaddr* address, socklen_t* address_len) {
#ifdef REMOTE_EXEC_CPP_WINSOCK1
    int len = static_cast<int>(*address_len);
    const int result = getsockname(socket, address, &len);
    *address_len = static_cast<socklen_t>(len);
    return result;
#else
    return getsockname(socket, address, address_len);
#endif
}

int get_connect_socket_error(SOCKET socket, int* socket_error) {
    socklen_t socket_error_len = static_cast<socklen_t>(sizeof(*socket_error));
#ifdef REMOTE_EXEC_CPP_WINSOCK1
    int socket_error_len_int = static_cast<int>(socket_error_len);
    return getsockopt(
        socket,
        SOL_SOCKET,
        SO_ERROR,
        reinterpret_cast<char*>(socket_error),
        &socket_error_len_int
    );
#else
    return getsockopt(
        socket,
        SOL_SOCKET,
        SO_ERROR,
        reinterpret_cast<char*>(socket_error),
        &socket_error_len
    );
#endif
}

bool parse_numeric_port(const char* service, unsigned short* port) {
    if (service == nullptr || service[0] == '\0') {
        return false;
    }
    char* end = nullptr;
    const unsigned long parsed = std::strtoul(service, &end, 10);
    if (*end != '\0' || parsed > 65535UL) {
        return false;
    }
    *port = static_cast<unsigned short>(parsed);
    return true;
}

bool looks_like_ipv6_literal(const char* node) {
    return node != nullptr && std::strchr(node, ':') != nullptr;
}

bool append_ipv4_address(
    unsigned long ipv4,
    unsigned short port,
    int socktype,
    int protocol,
    std::vector<SocketAddress>* addresses
) {
    SocketAddress address;
    address.family = AF_INET;
    address.socktype = socktype;
    address.protocol = protocol;
    sockaddr_in* ipv4_address = reinterpret_cast<sockaddr_in*>(&address.address);
    ipv4_address->sin_family = AF_INET;
    ipv4_address->sin_addr.s_addr = ipv4;
    ipv4_address->sin_port = htons(port);
    address.address_len = sizeof(sockaddr_in);
    addresses->push_back(address);
    return true;
}

std::string numeric_ipv4_socket_address(const sockaddr* address) {
    const sockaddr_in* ipv4 = reinterpret_cast<const sockaddr_in*>(address);
    const unsigned char* bytes = reinterpret_cast<const unsigned char*>(&ipv4->sin_addr.s_addr);
    char buffer[64];
    std::snprintf(
        buffer,
        sizeof(buffer),
        "%u.%u.%u.%u:%u",
        static_cast<unsigned int>(bytes[0]),
        static_cast<unsigned int>(bytes[1]),
        static_cast<unsigned int>(bytes[2]),
        static_cast<unsigned int>(bytes[3]),
        static_cast<unsigned int>(ntohs(ipv4->sin_port))
    );
    return buffer;
}

bool resolve_legacy_ipv4_addresses(
    const char* backend_name,
    const char* node,
    unsigned short port,
    const SocketAddressQuery& query,
    std::vector<SocketAddress>* addresses,
    std::string* error
) {
    if (query.family != AF_UNSPEC && query.family != AF_INET) {
        if (error != nullptr) {
            *error = std::string(backend_name) + " only supports IPv4 addresses";
        }
        return false;
    }

    if (looks_like_ipv6_literal(node)) {
        if (error != nullptr) {
            *error = std::string(backend_name) + " does not support IPv6 endpoints";
        }
        return false;
    }

    if (node == nullptr || node[0] == '\0') {
        const unsigned long passive_address =
            query.passive ? htonl(INADDR_ANY) : htonl(INADDR_LOOPBACK);
        return append_ipv4_address(
            passive_address,
            port,
            query.socktype,
            query.protocol,
            addresses
        );
    }

    const unsigned long numeric = inet_addr(node);
    if (numeric != INADDR_NONE || std::strcmp(node, "255.255.255.255") == 0) {
        return append_ipv4_address(numeric, port, query.socktype, query.protocol, addresses);
    }

    hostent* host = gethostbyname(node);
    if (host == nullptr) {
        if (error != nullptr) {
            *error = socket_error_message_from_code("gethostbyname", WSAGetLastError());
        }
        return false;
    }
    if (host->h_addrtype != AF_INET || host->h_length != static_cast<int>(sizeof(unsigned long))) {
        if (error != nullptr) {
            *error = std::string("gethostbyname failed: ") + backend_name
                     + " only supports IPv4 addresses";
        }
        return false;
    }

    for (char** current = host->h_addr_list; current != nullptr && *current != nullptr; ++current) {
        unsigned long ipv4 = 0;
        std::memcpy(&ipv4, *current, sizeof(ipv4));
        append_ipv4_address(ipv4, port, query.socktype, query.protocol, addresses);
    }

    if (addresses->empty()) {
        if (error != nullptr) {
            *error = "gethostbyname failed: no usable IPv4 addresses";
        }
        return false;
    }
    return true;
}

#ifndef REMOTE_EXEC_CPP_WINSOCK1
typedef int(WSAAPI* GetAddrInfoFn)(const char*, const char*, const addrinfo*, addrinfo**);
typedef void(WSAAPI* FreeAddrInfoFn)(addrinfo*);
typedef int(WSAAPI* GetNameInfoFn)(const sockaddr*, socklen_t, char*, DWORD, char*, DWORD, int);

template <typename Fn> Fn load_ws2_32_proc(const char* name) {
    HMODULE module = GetModuleHandleA("WS2_32.DLL");
    if (module == nullptr) {
        module = GetModuleHandleA("ws2_32.dll");
    }
    if (module == nullptr) {
        return nullptr;
    }
    return remote_exec_win32::proc_address_as<Fn>(GetProcAddress(module, name));
}

struct Winsock2AddressApi {
    GetAddrInfoFn getaddrinfo;
    FreeAddrInfoFn freeaddrinfo;
    GetNameInfoFn getnameinfo;
};

Winsock2AddressApi load_winsock2_address_api() {
    Winsock2AddressApi api;
    api.getaddrinfo = load_ws2_32_proc<GetAddrInfoFn>("getaddrinfo");
    api.freeaddrinfo = load_ws2_32_proc<FreeAddrInfoFn>("freeaddrinfo");
    api.getnameinfo = load_ws2_32_proc<GetNameInfoFn>("getnameinfo");
    return api;
}

bool resolve_winsock2_addresses(
    const char* node,
    const char* service,
    unsigned short port,
    const SocketAddressQuery& query,
    std::vector<SocketAddress>* addresses,
    std::string* error
) {
    const Winsock2AddressApi api = load_winsock2_address_api();
    if (api.getaddrinfo == nullptr || api.freeaddrinfo == nullptr) {
        return resolve_legacy_ipv4_addresses(
            "Winsock 2 legacy resolver",
            node,
            port,
            query,
            addresses,
            error
        );
    }

    addrinfo hints;
    std::memset(&hints, 0, sizeof(hints));
    hints.ai_family = query.family;
    hints.ai_socktype = query.socktype;
    hints.ai_protocol = query.protocol;
    hints.ai_flags = query.passive ? AI_PASSIVE : 0;

    addrinfo* result = nullptr;
    const int status = api.getaddrinfo(node, service, &hints, &result);
    if (status != 0 || result == nullptr) {
        if (error != nullptr) {
            if (status == 0) {
                *error = "getaddrinfo failed";
            } else {
                *error = socket_error_message_from_code("getaddrinfo", status);
            }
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
    api.freeaddrinfo(result);

    if (addresses->empty()) {
        if (error != nullptr) {
            *error = "getaddrinfo failed: no usable socket addresses";
        }
        return false;
    }
    return true;
}
#endif

} // namespace

void close_socket(SOCKET socket) {
    const int error = WSAGetLastError();
    closesocket(socket);
    WSASetLastError(error);
}

void shutdown_socket(SOCKET socket) {
    shutdown(socket, SD_BOTH);
}

int shutdown_socket_send(SOCKET socket) {
    return shutdown(socket, SD_SEND);
}

bool set_socket_cloexec(SOCKET socket) {
    (void)socket;
    return true;
}

SOCKET create_socket_cloexec(int family, int type, int protocol) {
    return socket(family, type, protocol);
}

void set_socket_timeout_ms(SOCKET socket, unsigned long timeout_ms) {
    const DWORD value = static_cast<DWORD>(timeout_ms);
    if (setsockopt(
            socket,
            SOL_SOCKET,
            SO_RCVTIMEO,
            reinterpret_cast<const char*>(&value),
            sizeof(value)
        )
        != 0) {
        throw_socket_option_error("SO_RCVTIMEO", WSAGetLastError());
    }
    if (setsockopt(
            socket,
            SOL_SOCKET,
            SO_SNDTIMEO,
            reinterpret_cast<const char*>(&value),
            sizeof(value)
        )
        != 0) {
        throw_socket_option_error("SO_SNDTIMEO", WSAGetLastError());
    }
}

bool socket_set_nonblocking(SOCKET socket, bool enabled) {
    u_long mode = enabled ? 1UL : 0UL;
    return ioctlsocket(socket, FIONBIO, &mode) == 0;
}

const char* socket_nonblocking_operation() {
    return "ioctlsocket";
}

int last_socket_error() {
    return WSAGetLastError();
}

void set_last_socket_error(int error) {
    WSASetLastError(error);
}

int socket_timeout_error() {
    return WSAETIMEDOUT;
}

const char* socket_error_kind(int error) {
    switch (error) {
    case WSAEADDRINUSE:
        return "address_in_use";
    case WSAEACCES:
        return "permission_denied";
    case WSAEADDRNOTAVAIL:
        return "address_not_available";
    case WSAECONNREFUSED:
        return "connection_refused";
    case WSAECONNRESET:
        return "connection_reset";
    case WSAETIMEDOUT:
        return "timed_out";
    case WSAENETUNREACH:
        return "network_unreachable";
    case WSAEHOSTUNREACH:
        return "host_unreachable";
    default:
        return "other";
    }
}

bool socket_error_is_address_in_use(int error) {
    return error == WSAEADDRINUSE;
}

std::string socket_error_message(const std::string& operation) {
    return socket_error_message_from_code(operation, last_socket_error());
}

std::string socket_error_message(const std::string& operation, int error) {
    return socket_error_message_from_code(operation, error);
}

bool would_block_error(int error) {
    return error == WSAEWOULDBLOCK;
}

bool peer_disconnected_send_error(int error) {
    return error == WSAECONNABORTED || error == WSAECONNRESET || error == WSAESHUTDOWN;
}

bool udp_peer_unreachable_receive_error(int error) {
    return error == WSAECONNRESET;
}

bool socket_connect_pending_error(int error) {
    return error == WSAEWOULDBLOCK || error == WSAEINPROGRESS || error == WSAEALREADY;
}

bool accept_connection_aborted_error(int error) {
    return error == WSAECONNABORTED;
}

NetworkSession::NetworkSession() {
    WSADATA wsa_data;
    if (remote_exec_win32::start_winsock(&wsa_data) != 0) {
        throw std::runtime_error("WSAStartup failed");
    }
}

NetworkSession::~NetworkSession() {
    WSACleanup();
}

bool resolve_socket_addresses(
    const char* node,
    const char* service,
    const SocketAddressQuery& query,
    std::vector<SocketAddress>* addresses,
    std::string* error
) {
    addresses->clear();

    unsigned short port = 0;
    if (!parse_numeric_port(service, &port)) {
        if (error != nullptr) {
            *error =
                "invalid numeric port `" + std::string(service == nullptr ? "" : service) + "`";
        }
        return false;
    }

#ifdef REMOTE_EXEC_CPP_WINSOCK1
    return resolve_legacy_ipv4_addresses("Winsock 1 backend", node, port, query, addresses, error);
#else
    return resolve_winsock2_addresses(node, service, port, query, addresses, error);
#endif
}

std::string numeric_socket_address(const sockaddr* address, socklen_t address_len) {
    (void)address_len;
#ifdef REMOTE_EXEC_CPP_WINSOCK1
    if (address->sa_family != AF_INET) {
        return "unknown:0";
    }
    return numeric_ipv4_socket_address(address);
#else
    const Winsock2AddressApi api = load_winsock2_address_api();
    if (api.getnameinfo == nullptr) {
        if (address->sa_family == AF_INET) {
            return numeric_ipv4_socket_address(address);
        }
        return "unknown:0";
    }

    char host[NI_MAXHOST];
    char service[NI_MAXSERV];
    const int result = api.getnameinfo(
        address,
        address_len,
        host,
        static_cast<DWORD>(sizeof(host)),
        service,
        static_cast<DWORD>(sizeof(service)),
        NI_NUMERICHOST | NI_NUMERICSERV
    );
    if (result != 0) {
        return "unknown:0";
    }

    if (address->sa_family == AF_INET6) {
        return "[" + std::string(host) + "]:" + std::string(service);
    }
    return std::string(host) + ":" + std::string(service);
#endif
}

SocketWaitResult wait_socket_events(SOCKET socket, int interest, unsigned long timeout_ms) {
    fd_set readfds;
    fd_set writefds;
    fd_set exceptfds;
    FD_ZERO(&readfds);
    FD_ZERO(&writefds);
    FD_ZERO(&exceptfds);
    if ((interest & IO_READ) != 0)
        FD_SET(socket, &readfds);
    if ((interest & IO_WRITE) != 0) {
        FD_SET(socket, &writefds);
        FD_SET(socket, &exceptfds);
    }

    timeval timeout;
    timeout.tv_sec = static_cast<long>(timeout_ms / 1000UL);
    timeout.tv_usec = static_cast<long>((timeout_ms % 1000UL) * 1000UL);
    const int selected = select(0, &readfds, &writefds, &exceptfds, &timeout);
    SocketWaitResult result;
    if (selected == SOCKET_ERROR) {
        result.status = SocketWaitStatus::Failed;
        result.native_error = WSAGetLastError();
        return result;
    }
    if (selected == 0)
        return result;
    result.status = SocketWaitStatus::Ready;
    result.events.readable = FD_ISSET(socket, &readfds) != 0;
    result.events.writable = FD_ISSET(socket, &writefds) != 0;
    result.events.exceptional = FD_ISSET(socket, &exceptfds) != 0;
    return result;
}

int wait_socket_readable(SOCKET socket, unsigned long timeout_ms) {
    const SocketWaitResult result = wait_socket_events(socket, IO_READ, timeout_ms);
    if (result.status == SocketWaitStatus::Failed) {
        set_last_socket_error(result.native_error);
        return -1;
    }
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
    int queried = get_connect_socket_error(socket, &socket_error);
    if (queried != 0) {
        result.status = SocketConnectStatus::Error;
        result.native_error = last_socket_error();
        return result;
    }
    if (socket_error == 0 && events.exceptional) {
        // Some older Winsock providers signal exceptional readiness before
        // publishing the asynchronous connect result through SO_ERROR.
        Sleep(10U);
        socket_error = 0;
        queried = get_connect_socket_error(socket, &socket_error);
        if (queried != 0) {
            result.status = SocketConnectStatus::Error;
            result.native_error = last_socket_error();
            return result;
        }
    }
    if (socket_error != 0) {
        result.status = SocketConnectStatus::Failed;
        result.native_error = socket_error;
    } else if (events.exceptional) {
        result.status = SocketConnectStatus::Failed;
        result.native_error = WSAENOTCONN;
    } else {
        result.status = SocketConnectStatus::Connected;
    }
    return result;
}

int set_socket_nodelay(SOCKET socket) {
    const int yes = 1;
    return setsockopt(
        socket,
        IPPROTO_TCP,
        TCP_NODELAY,
        reinterpret_cast<const char*>(&yes),
        sizeof(yes)
    );
}

int set_socket_reuseaddr(SOCKET socket) {
    // Do not use SO_REUSEADDR on Windows: it lets a second socket bind and
    // steal traffic from a live listener. Prefer exclusive address use where
    // the headers expose it; otherwise Windows' default bind is already
    // exclusive, including Windows 9x.
#ifdef SO_EXCLUSIVEADDRUSE
    int yes = 1;
    return setsockopt(
        socket,
        SOL_SOCKET,
        SO_EXCLUSIVEADDRUSE,
        reinterpret_cast<const char*>(&yes),
        sizeof(yes)
    );
#else
    (void)socket;
    return 0;
#endif
}

int set_socket_ipv6_only(SOCKET socket) {
#ifdef REMOTE_EXEC_CPP_WINSOCK1
    (void)socket;
    WSASetLastError(WSAEAFNOSUPPORT);
    return -1;
#else
    int yes = 1;
    return setsockopt(
        socket,
        IPPROTO_IPV6,
        IPV6_V6ONLY,
        reinterpret_cast<const char*>(&yes),
        sizeof(yes)
    );
#endif
}

int recv_bounded(SOCKET client, char* data, std::size_t remaining, int flags) {
    return recv(client, data, static_cast<int>(bounded_socket_io_size(remaining)), flags);
}

int send_bounded(SOCKET client, const char* data, std::size_t remaining, int flags) {
#ifdef REMOTE_EXEC_CPP_WINDOWS_NT3X
    // NT 3.x defaults to an 8 KiB send buffer. Filling it with a nonblocking
    // write can stall progress until the stack's delayed acknowledgment even
    // on loopback. Smaller submissions keep progress prompt without reserving
    // larger kernel buffers per socket. Callers already own partial writes.
    remaining = remaining > 4096U ? 4096U : remaining;
#endif
    return send(client, data, static_cast<int>(bounded_socket_io_size(remaining)), flags);
}

int recvfrom_bounded(
    SOCKET socket,
    char* data,
    std::size_t size,
    sockaddr* peer_address,
    socklen_t* peer_len
) {
    return recvfrom(
        socket,
        data,
        static_cast<int>(bounded_socket_io_size(size)),
        0,
        peer_address,
        peer_len
    );
}

int sendto_bounded(
    SOCKET socket,
    const char* data,
    std::size_t size,
    const sockaddr* peer_address,
    socklen_t peer_len
) {
    if (size > static_cast<std::size_t>(INT_MAX)) {
        WSASetLastError(WSAEMSGSIZE);
        return -1;
    }
    return sendto(socket, data, static_cast<int>(size), 0, peer_address, peer_len);
}

int connect_socket(SOCKET socket, const sockaddr* address, socklen_t address_len) {
    return connect(socket, address, static_cast<int>(address_len));
}

SOCKET accept_socket(SOCKET listener, sockaddr* peer_address, socklen_t* peer_len) {
    return accept(listener, peer_address, peer_len);
}

SOCKET accept_socket_cloexec(SOCKET listener, sockaddr* peer_address, socklen_t* peer_len) {
    SOCKET client = accept_socket(listener, peer_address, peer_len);
    if (client == INVALID_SOCKET) {
        return client;
    }
    if (set_socket_cloexec(client)) {
        return client;
    }
    const int cloexec_error = last_socket_error();
    close_socket(client);
    WSASetLastError(cloexec_error);
    return INVALID_SOCKET;
}

int bind_socket(SOCKET socket, const sockaddr* address, socklen_t address_len) {
    return bind(socket, address, static_cast<int>(address_len));
}

int listen_socket(SOCKET socket, int backlog) {
    return listen(socket, backlog);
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
#ifndef REMOTE_EXEC_CPP_WINSOCK1
    if (address.ss_family == AF_INET6) {
        const sockaddr_in6* ipv6 = reinterpret_cast<const sockaddr_in6*>(&address);
        return ntohs(ipv6->sin6_port);
    }
#endif

    return 0;
}

#endif
