#include <cstddef>

#include "rpc/server_contract.h"

namespace server_contract {

const char PORT_TUNNEL_UPGRADE_TOKEN[] = "remote-exec-port-tunnel";
const char PORT_TUNNEL_VERSION_HEADER[] = "x-remote-exec-port-tunnel-version";
const char PORT_TUNNEL_VERSION_VALUE[] = "4";
const unsigned int PORT_TUNNEL_PROTOCOL_VERSION = 4U;

const unsigned int FILE_TOOL_PROTOCOL_VERSION = 1U;

RouteId route_id_for_path(const std::string& path) {
    return remote_exec::contract::route_id_for_path(path);
}

const char* route_path(RouteId id) {
    return remote_exec::contract::route_path(id);
}

} // namespace server_contract
