#include "rpc/transfer_request_utils.h"

#include "platform/host_path.h"
#include "policy/path_authority.h"
#include "rpc/rpc_failures.h"
#include "rpc/server_request_utils.h"

std::string resolve_absolute_transfer_path(
    const std::string& path,
    const std::string& windows_posix_root
) {
    std::string resolved;
    if (!host_path::resolve_absolute_input(path, windows_posix_root, &resolved)) {
        throw TransferFailure(TransferRpcCode::PathNotAbsolute, "transfer path is not absolute");
    }
    return resolved;
}

std::string resolve_authorized_transfer_path(
    const PathResolutionContext& context,
    const std::string& path,
    SandboxAccess access
) {
    const std::string resolved = resolve_absolute_transfer_path(path, context.windows_posix_root);
    PathAuthority(context).authorize(access, resolved);
    return resolved;
}
