#pragma once

#include <string>

#include "patch/patch_engine.h"
#include "policy/filesystem_sandbox.h"
#include "runtime/route_context.h"

std::string resolve_typed_workdir(
    const PathResolutionContext& context,
    const std::string& raw_workdir
);
std::string resolve_typed_input_path(
    const PathResolutionContext& context,
    const std::string& raw_workdir,
    const std::string& raw_path
);
void authorize_sandbox_path(
    const PathResolutionContext& context,
    SandboxAccess access,
    const std::string& path
);
PatchPathAuthorizer make_patch_path_authorizer(const PathResolutionContext& context);
