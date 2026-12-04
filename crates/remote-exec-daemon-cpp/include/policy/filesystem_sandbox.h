#pragma once

#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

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

enum SandboxAccess : std::uint8_t {
    SANDBOX_EXEC_CWD,
    SANDBOX_READ,
    SANDBOX_WRITE,
};

class SandboxError : public std::runtime_error {
public:
    explicit SandboxError(const std::string& message)
        : std::runtime_error(message), access(), path(), rule(), reason() {}
    SandboxError(
        const std::string& message,
        const std::string& access_value,
        const std::string& path_value,
        const std::string& rule_value,
        const std::string& reason_value
    )
        : std::runtime_error(message), access(access_value), path(path_value), rule(rule_value),
          reason(reason_value) {}

    std::string access;
    std::string path;
    std::string rule;
    std::string reason;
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

CompiledFilesystemSandbox compile_filesystem_sandbox(
    const FilesystemSandbox& sandbox,
    const std::string& filename_encoding = "UTF-8"
);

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
