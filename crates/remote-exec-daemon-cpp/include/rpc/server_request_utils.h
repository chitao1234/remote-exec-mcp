#pragma once

#include <string>

#include "http/http_helpers.h"
#include "patch/patch_engine.h"
#include "policy/filesystem_sandbox.h"
#include "rpc/exec_request_utils.h"
#include "runtime/route_context.h"

bool reject_before_route(
    const HttpGateContext& context,
    const HttpRequest& request,
    HttpResponse* response
);
std::string resolve_workdir(const PathResolutionContext& context, const Json& body);
std::string resolve_typed_workdir(
    const PathResolutionContext& context,
    const std::string& raw_workdir
);
std::string resolve_typed_input_path(
    const PathResolutionContext& context,
    const std::string& raw_workdir,
    const std::string& raw_path
);
std::string resolve_default_input_path(
    const PathResolutionContext& context,
    const std::string& raw_path
);
std::string resolve_authorized_workdir(
    const PathResolutionContext& context,
    const Json& body,
    SandboxAccess access
);
std::string resolve_input_path(
    const PathResolutionContext& context,
    const Json& body,
    const std::string& key
);
std::string resolve_authorized_input_path(
    const PathResolutionContext& context,
    const Json& body,
    const std::string& key,
    SandboxAccess access
);
void authorize_sandbox_path(
    const PathResolutionContext& context,
    SandboxAccess access,
    const std::string& path
);
PatchPathAuthorizer make_patch_path_authorizer(const PathResolutionContext& context);
