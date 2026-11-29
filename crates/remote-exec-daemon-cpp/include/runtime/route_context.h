#pragma once

#include <atomic>
#include <cstddef>
#include <memory>
#include <string>

#include "capabilities/daemon_capabilities.h"
#include "core/config.h"
#include "patch/patch_engine.h"
#include "policy/file_ops.h"
#include "policy/filesystem_sandbox.h"

struct PathResolutionContext {
    PathResolutionContext(
        const std::string& default_workdir_value,
        const std::string& windows_posix_root_value,
        const CompiledFilesystemSandbox* active_sandbox_value,
        const std::string& filename_encoding_value = "UTF-8"
    )
        : default_workdir(default_workdir_value), windows_posix_root(windows_posix_root_value),
          active_sandbox(active_sandbox_value), filename_encoding(filename_encoding_value) {}

    const std::string& default_workdir;
    const std::string& windows_posix_root;
    const CompiledFilesystemSandbox* active_sandbox;
    const std::string filename_encoding;
};

struct ExecRequestContext {
    ExecRequestContext(
        const PathResolutionContext& paths_value,
        const DaemonCapabilities& capabilities_value,
        const std::string& default_shell_value,
        bool allow_login_shell_value
    )
        : paths(paths_value), capabilities(capabilities_value), default_shell(default_shell_value),
          allow_login_shell(allow_login_shell_value) {}

    PathResolutionContext paths;
    const DaemonCapabilities& capabilities;
    const std::string& default_shell;
    bool allow_login_shell;
};
