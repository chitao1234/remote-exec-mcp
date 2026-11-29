#pragma once

#include <string>

#include "policy/filesystem_sandbox.h"
#include "runtime/route_context.h"
#include "transfer/transfer_types.h"

std::string resolve_absolute_transfer_path(
    const std::string& path,
    const std::string& windows_posix_root = std::string(),
    const std::string& filename_encoding = "UTF-8"
);
std::string resolve_authorized_transfer_path(
    const PathResolutionContext& context,
    const std::string& path,
    SandboxAccess access
);
