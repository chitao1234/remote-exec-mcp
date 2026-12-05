#include "rpc/transfer_request_utils.h"

#include "platform/host_path.h"
#include "platform/path_encoding.h"
#include "policy/path_authority.h"
#include "rpc/rpc_failures.h"
#include "rpc/server_request_utils.h"

std::string resolve_absolute_transfer_path(
    const std::string& path,
    const std::string& windows_posix_root,
    const std::string& filename_encoding
) {
    std::string native;
    try {
        native = path_encoding::to_native_path(path, filename_encoding);
    } catch (const path_encoding::Error&) {
        throw TransferFailure(
            remote_exec::contract::RpcErrorCode::TransferDestinationUnsupported,
            "transfer path cannot be represented in the native filename encoding",
            "reason",
            "filename_encoding"
        )
            .with_path(path);
    }
    std::string resolved;
    if (!host_path::resolve_absolute_input(native, windows_posix_root, &resolved)) {
        throw TransferFailure(
            remote_exec::contract::RpcErrorCode::TransferPathNotAbsolute,
            "transfer path is not absolute"
        );
    }
    return resolved;
}

std::string resolve_authorized_transfer_path(
    const PathResolutionContext& context,
    const std::string& path,
    SandboxAccess access
) {
    std::string resolved;
    try {
        resolved = resolve_absolute_transfer_path(
            path,
            context.windows_posix_root,
            context.filename_encoding
        );
    } catch (const TransferFailure& error) {
        if (error.code != remote_exec::contract::RpcErrorCode::TransferDestinationUnsupported)
            throw;
        throw TransferFailure(
            remote_exec::contract::RpcErrorCode::TransferSourceUnsupported,
            "transfer source cannot be represented in the native filename encoding",
            "reason",
            "filename_encoding"
        )
            .with_path(path);
    }
    PathAuthority(context).authorize(access, resolved);
    return resolved;
}
