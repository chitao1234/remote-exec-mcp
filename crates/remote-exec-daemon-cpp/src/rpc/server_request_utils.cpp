#include "rpc/server_request_utils.h"

#include <string>

#include "policy/path_policy.h"

namespace {

const CompiledFilesystemSandbox* active_sandbox(const PathResolutionContext& context) {
    return context.active_sandbox;
}

std::string resolve_path_from_base(
    const PathResolutionContext& context,
    const std::string& base,
    const std::string& raw
) {
    return resolve_input_path_for_policy(host_path_policy(), base, raw, context.windows_posix_root);
}

} // namespace

std::string resolve_typed_workdir(
    const PathResolutionContext& context,
    const std::string& raw_workdir
) {
    if (raw_workdir.empty()) {
        return context.default_workdir;
    }
    return resolve_path_from_base(context, context.default_workdir, raw_workdir);
}

std::string resolve_typed_input_path(
    const PathResolutionContext& context,
    const std::string& raw_workdir,
    const std::string& raw_path
) {
    return resolve_path_from_base(context, resolve_typed_workdir(context, raw_workdir), raw_path);
}

void authorize_sandbox_path(
    const PathResolutionContext& context,
    SandboxAccess access,
    const std::string& path
) {
    authorize_path(active_sandbox(context), access, path);
}

PatchPathAuthorizer make_patch_path_authorizer(const PathResolutionContext& context) {
    if (context.active_sandbox == nullptr) {
        return PatchPathAuthorizer();
    }
    return [context](const std::string& path) {
        authorize_sandbox_path(context, SANDBOX_WRITE, path);
    };
}
