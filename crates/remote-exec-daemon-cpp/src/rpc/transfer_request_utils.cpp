#include "rpc/transfer_request_utils.h"

#include "policy/path_policy.h"
#include "rpc/rpc_failures.h"
#include "rpc/server_request_utils.h"

std::string resolve_absolute_transfer_path(
    const std::string& path,
    const std::string& windows_posix_root
) {
    const PathPolicy policy = host_path_policy();
    std::string resolved;
    if (!resolve_absolute_input_path_for_policy(policy, path, windows_posix_root, &resolved)) {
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
    authorize_sandbox_path(context, access, resolved);
    return resolved;
}

TransferPathAuthorizer make_transfer_read_authorizer(const PathResolutionContext& context) {
    if (context.active_sandbox == nullptr) {
        return TransferPathAuthorizer();
    }
    return
        [context](const std::string& path) { authorize_sandbox_path(context, SANDBOX_READ, path); };
}

TransferPathAuthorizer make_transfer_write_authorizer(const PathResolutionContext& context) {
    if (context.active_sandbox == nullptr) {
        return TransferPathAuthorizer();
    }
    return [context](const std::string& path) {
        authorize_sandbox_path(context, SANDBOX_WRITE, path);
    };
}
