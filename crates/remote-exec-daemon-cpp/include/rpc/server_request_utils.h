#pragma once

#include <string>

#include "patch/patch_engine.h"
#include "policy/filesystem_sandbox.h"
#include "runtime/route_context.h"

std::string resolve_typed_workdir(
    const PathResolutionContext& context,
    const std::string& raw_workdir
);
