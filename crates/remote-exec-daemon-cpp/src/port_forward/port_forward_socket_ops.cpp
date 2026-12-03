#include "port_forward/port_forward_socket_ops.h"

#include <cstring>
#include <sstream>
#include <vector>

#include "port_forward/port_forward_endpoint.h"
#include "port_forward/port_forward_error.h"

namespace {

remote_exec::wire::Optional<remote_exec::wire::SystemContext> system_error_context(
    const std::string& endpoint,
    const std::string& name,
    int error_code,
    bool has_os_code = true
) {
    remote_exec::wire::Optional<remote_exec::wire::SystemContext> result;
    result.has = true;
    result.value.kind = name;
    result.value.os_code.has = has_os_code;
    result.value.os_code.value = error_code;
    if (!endpoint.empty()) {
        result.value.endpoint.has = true;
        result.value.endpoint.value = endpoint;
    }
    return result;
}

PortForwardError bind_error(const std::string& endpoint, const std::string& operation) {
    const int error_code = last_socket_error();
    const std::string name = socket_error_kind(error_code);
    const auto system = system_error_context(endpoint, name, error_code);
    const auto code = socket_error_is_address_in_use(error_code)
                          ? remote_exec::contract::RpcErrorCode::PortInUse
                          : remote_exec::contract::RpcErrorCode::PortBindFailed;
    return PortForwardError(code, socket_error_message(operation, error_code), system);
}

PortForwardError connect_error(
    const std::string& endpoint,
    const std::string& operation,
    int error_code
) {
    return PortForwardError(
        remote_exec::contract::RpcErrorCode::PortConnectFailed,
        socket_error_message(operation, error_code),
        system_error_context(endpoint, socket_error_kind(error_code), error_code)
    );
}

PortForwardError local_socket_error(const std::string& operation) {
    const int error_code = last_socket_error();
    return PortForwardError(
        remote_exec::contract::RpcErrorCode::PortBindFailed,
        socket_error_message(operation, error_code),
        system_error_context("", socket_error_kind(error_code), error_code)
    );
}

int protocol_to_socktype(const std::string& protocol) {
    if (protocol == "tcp") {
        return SOCK_STREAM;
    }
    if (protocol == "udp") {
        return SOCK_DGRAM;
    }
    throw PortForwardError(
        remote_exec::contract::RpcErrorCode::BadRequest,
        "unsupported port forward protocol `" + protocol + "`"
    );
}

int protocol_to_ipproto(const std::string& protocol) {
    if (protocol == "tcp") {
        return IPPROTO_TCP;
    }
    if (protocol == "udp") {
        return IPPROTO_UDP;
    }
    throw PortForwardError(
        remote_exec::contract::RpcErrorCode::BadRequest,
        "unsupported port forward protocol `" + protocol + "`"
    );
}

ParsedPortForwardEndpoint endpoint_to_host_port(const std::string& endpoint) {
    const ParsedPortForwardEndpoint parsed = parse_port_forward_endpoint(endpoint);
    if (parsed.host.empty()) {
        throw PortForwardError(
            remote_exec::contract::RpcErrorCode::InvalidEndpoint,
            "endpoint host must not be empty"
        );
    }
    parse_port_number(parsed.port);
    return parsed;
}

std::vector<SocketAddress> resolve_endpoint(
    const std::string& endpoint,
    const std::string& protocol,
    bool passive,
    remote_exec::contract::RpcErrorCode error_code
) {
    const ParsedPortForwardEndpoint parsed = endpoint_to_host_port(endpoint);
    (void)error_code;
#if !REMOTE_EXEC_CPP_HAVE_IPV6
    if (parsed.host.find(':') != std::string::npos) {
        throw PortForwardError(
            error_code,
            "IPv6 endpoint `" + endpoint + "` is unsupported by this build; use an IPv4 endpoint"
        );
    }
#endif

    SocketAddressQuery query;
    query.family = AF_UNSPEC;
    query.socktype = protocol_to_socktype(protocol);
    query.protocol = protocol_to_ipproto(protocol);
    query.passive = passive;

    std::vector<SocketAddress> addresses;
    std::string resolve_error;
    if (!resolve_socket_addresses(
            parsed.host.c_str(),
            parsed.port.c_str(),
            query,
            &addresses,
            &resolve_error
        )) {
        const std::string operation = "resolving endpoint `" + endpoint + "`";
        std::ostringstream message;
        message << operation << " failed";
        if (!resolve_error.empty()) {
            message << ": " << resolve_error;
        }
        throw PortForwardError(
            remote_exec::contract::RpcErrorCode::UnknownEndpoint,
            message.str(),
            system_error_context(endpoint, "name_resolution", 0, false)
        );
    }
    return addresses;
}

} // namespace

void set_socket_nonblocking(SOCKET socket, bool enabled) {
    if (!socket_set_nonblocking(socket, enabled)) {
        const int error = last_socket_error();
        throw connect_error("", socket_nonblocking_operation(), error);
    }
}

namespace {
bool tcp_connect_with_timeout(
    SOCKET socket,
    const sockaddr* address,
    socklen_t address_len,
    unsigned long timeout_ms,
    const std::string& endpoint
) {
    set_socket_nonblocking(socket, true);
    const SocketConnectResult result =
        connect_socket_with_timeout(socket, address, address_len, timeout_ms);
    if (result.status == SocketConnectStatus::TimedOut) {
        set_last_socket_error(result.native_error);
        throw connect_error(endpoint, "TCP connect", result.native_error);
    }
    if (result.status == SocketConnectStatus::Error) {
        set_last_socket_error(result.native_error);
        throw connect_error(endpoint, "waiting for TCP connect result", result.native_error);
    }
    if (result.status == SocketConnectStatus::Failed) {
        set_last_socket_error(result.native_error);
        return false;
    }
    set_socket_nonblocking(socket, false);
    return result.status == SocketConnectStatus::Connected;
}

} // namespace

SOCKET accept_port_forward_peer(SOCKET listener, sockaddr* peer_address, socklen_t* peer_len) {
    return accept_socket_cloexec(listener, peer_address, peer_len);
}

int recv_port_forward_datagram(
    SOCKET socket,
    char* data,
    std::size_t size,
    sockaddr* peer_address,
    socklen_t* peer_len
) {
    return recvfrom_bounded(socket, data, size, peer_address, peer_len);
}

int send_port_forward_datagram(
    SOCKET socket,
    const char* data,
    std::size_t size,
    const sockaddr* peer_address,
    socklen_t peer_len
) {
    return sendto_bounded(socket, data, size, peer_address, peer_len);
}

int shutdown_port_forward_send(SOCKET socket) {
    return shutdown_socket_send(socket);
}

std::string printable_port_forward_endpoint(const sockaddr* address, socklen_t address_len) {
    return numeric_socket_address(address, address_len);
}

std::string socket_local_endpoint(SOCKET socket) {
    sockaddr_storage address;
    std::memset(&address, 0, sizeof(address));
    socklen_t address_len = sizeof(address);
    if (socket_name(socket, reinterpret_cast<sockaddr*>(&address), &address_len) != 0) {
        throw local_socket_error("getsockname");
    }
    return printable_port_forward_endpoint(reinterpret_cast<sockaddr*>(&address), address_len);
}

SOCKET bind_port_forward_socket(const std::string& endpoint, const std::string& protocol) {
    const std::vector<SocketAddress> addresses = resolve_endpoint(
        endpoint,
        protocol,
        true,
        remote_exec::contract::RpcErrorCode::InvalidEndpoint
    );
    SOCKET bound_socket = try_create_socket_for_addresses(
        addresses,
        [](SOCKET created, const SocketAddress& current) {
            (void)set_socket_reuseaddr(created);
#if REMOTE_EXEC_CPP_HAVE_IPV6
            if (current.family == AF_INET6) {
                (void)set_socket_ipv6_only(created);
            }
#endif
            return bind_socket(created, current.sockaddr_ptr(), current.address_len) == 0;
        }
    );

    if (bound_socket == INVALID_SOCKET) {
        throw bind_error(endpoint, "bind");
    }

    if (protocol == "tcp" && listen_socket(bound_socket, SOMAXCONN) != 0) {
        const int error_code = last_socket_error();
        const std::string message = socket_error_message("listen", error_code);
        close_socket(bound_socket);
        throw PortForwardError(
            remote_exec::contract::RpcErrorCode::PortBindFailed,
            message,
            system_error_context(endpoint, socket_error_kind(error_code), error_code)
        );
    }

    return bound_socket;
}

SOCKET connect_port_forward_socket(
    const std::string& endpoint,
    const std::string& protocol,
    unsigned long timeout_ms
) {
    const std::vector<SocketAddress> addresses = resolve_endpoint(
        endpoint,
        protocol,
        false,
        remote_exec::contract::RpcErrorCode::InvalidEndpoint
    );
    SOCKET connected_socket = try_create_socket_for_addresses(
        addresses,
        [&](SOCKET created, const SocketAddress& current) {
            if (protocol == "tcp") {
                return tcp_connect_with_timeout(
                    created,
                    current.sockaddr_ptr(),
                    current.address_len,
                    timeout_ms,
                    endpoint
                );
            }
            return connect_socket(created, current.sockaddr_ptr(), current.address_len) == 0;
        }
    );

    if (connected_socket == INVALID_SOCKET) {
        throw connect_error(endpoint, "connect", last_socket_error());
    }

    return connected_socket;
}

SocketAddress parse_port_forward_peer(const std::string& peer) {
    const std::vector<SocketAddress> addresses =
        resolve_endpoint(peer, "udp", false, remote_exec::contract::RpcErrorCode::InvalidEndpoint);
    if (addresses.empty()) {
        throw PortForwardError(
            remote_exec::contract::RpcErrorCode::InvalidEndpoint,
            "unable to resolve UDP peer `" + peer + "`"
        );
    }
    return addresses.front();
}
