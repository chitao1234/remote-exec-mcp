#pragma once

#include <string>

#include "policy/filesystem_sandbox.h"
#include "runtime/route_context.h"
#include "transfer/transfer_types.h"

std::string resolve_absolute_transfer_path(
    const std::string& path,
    const std::string& windows_posix_root = std::string()
);
std::string resolve_authorized_transfer_path(
    const PathResolutionContext& context,
    const std::string& path,
    SandboxAccess access
);
TransferPathAuthorizer make_transfer_read_authorizer(const PathResolutionContext& context);
TransferPathAuthorizer make_transfer_write_authorizer(const PathResolutionContext& context);
