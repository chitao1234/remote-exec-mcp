#pragma once

#include <string>

#include "generated/contract.h"

namespace server_contract {

using RouteId = remote_exec::contract::RouteId;

constexpr RouteId ROUTE_UNKNOWN = RouteId::Unknown;
constexpr RouteId ROUTE_HEALTH = RouteId::Health;
constexpr RouteId ROUTE_TARGET_INFO = RouteId::TargetInfo;
constexpr RouteId ROUTE_IMAGE_READ = RouteId::ImageRead;
constexpr RouteId ROUTE_PATCH_APPLY = RouteId::PatchApply;
constexpr RouteId ROUTE_FILE_READ = RouteId::FileRead;
constexpr RouteId ROUTE_FILE_WRITE = RouteId::FileWrite;
constexpr RouteId ROUTE_FILE_EDIT = RouteId::FileEdit;
constexpr RouteId ROUTE_TRANSFER_EXPORT = RouteId::TransferExport;
constexpr RouteId ROUTE_TRANSFER_PATH_INFO = RouteId::TransferPathInfo;
constexpr RouteId ROUTE_TRANSFER_IMPORT = RouteId::TransferImport;
constexpr RouteId ROUTE_PORT_TUNNEL = RouteId::PortTunnel;

RouteId route_id_for_path(const std::string& path);
const char* route_path(RouteId id);

extern const char PORT_TUNNEL_UPGRADE_TOKEN[];
extern const char PORT_TUNNEL_VERSION_HEADER[];
extern const char PORT_TUNNEL_VERSION_VALUE[];
extern const unsigned int PORT_TUNNEL_PROTOCOL_VERSION;

extern const unsigned int FILE_TOOL_PROTOCOL_VERSION;

} // namespace server_contract
