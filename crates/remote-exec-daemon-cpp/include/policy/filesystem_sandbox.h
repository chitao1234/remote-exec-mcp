#pragma once

#include <stdexcept>
#include <string>
#include <vector>

#include "policy/path_policy.h"

struct SandboxPathList {
    bool allow_present = false;
    std::vector<std::string> allow;
    std::vector<std::string> deny;
};

struct FilesystemSandbox {
    SandboxPathList exec_cwd;
    SandboxPathList read;
    SandboxPathList write;
};

enum SandboxAccess {
    SANDBOX_EXEC_CWD,
    SANDBOX_READ,
    SANDBOX_WRITE,
};

class SandboxError : public std::runtime_error {
public:
    explicit SandboxError(const std::string& message) : std::runtime_error(message) {}
};

struct CompiledSandboxPathList {
    bool allow_present = false;
    std::vector<std::string> allow;
    std::vector<std::string> deny;
};

struct CompiledFilesystemSandbox {
    CompiledSandboxPathList exec_cwd;
    CompiledSandboxPathList read;
    CompiledSandboxPathList write;
};

CompiledFilesystemSandbox compile_filesystem_sandbox(const FilesystemSandbox& sandbox);

void authorize_path(
    const CompiledFilesystemSandbox* sandbox,
    SandboxAccess access,
    const std::string& path
);

bool sandbox_is_unrestricted(const CompiledFilesystemSandbox* sandbox, SandboxAccess access);

std::string canonicalize_for_sandbox(const std::string& path);

void authorize_canonical_path(
    const CompiledFilesystemSandbox* sandbox,
    SandboxAccess access,
    const std::string& resolved
);
