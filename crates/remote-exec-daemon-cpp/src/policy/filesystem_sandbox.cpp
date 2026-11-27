#include "policy/filesystem_sandbox.h"

#include <string>

#include "core/exception_message.h"
#include "platform/host_path.h"
#include "platform/path_encoding.h"
#include "platform/path_utils.h"
#include "platform/platform.h"
#include "policy/path_compare.h"

namespace {

const char* access_label(SandboxAccess access) {
    switch (access) {
    case SANDBOX_EXEC_CWD:
        return "exec_cwd";
    case SANDBOX_READ:
        return "read";
    case SANDBOX_WRITE:
        return "write";
    }
    return "unknown";
}

const SandboxPathList& source_list(const FilesystemSandbox& sandbox, SandboxAccess access) {
    switch (access) {
    case SANDBOX_EXEC_CWD:
        return sandbox.exec_cwd;
    case SANDBOX_READ:
        return sandbox.read;
    case SANDBOX_WRITE:
        return sandbox.write;
    }
    return sandbox.read;
}

const CompiledSandboxPathList& compiled_list(
    const CompiledFilesystemSandbox& sandbox,
    SandboxAccess access
) {
    switch (access) {
    case SANDBOX_EXEC_CWD:
        return sandbox.exec_cwd;
    case SANDBOX_READ:
        return sandbox.read;
    case SANDBOX_WRITE:
        return sandbox.write;
    }
    return sandbox.read;
}

std::string compile_root(
    SandboxAccess access,
    const std::string& list_label,
    const std::string& raw,
    const std::string& filename_encoding
) {
    std::string normalized;
    if (!host_path::resolve_absolute_input(
            path_encoding::to_native_path(raw, filename_encoding),
            "",
            &normalized
        )) {
        throw SandboxError(
            std::string("sandbox ") + access_label(access) + "." + list_label + " path `" + raw
            + "` is not absolute"
        );
    }

    try {
        return canonicalize_for_sandbox(normalized);
    } catch (const SandboxError& ex) {
        throw SandboxError(
            std::string("sandbox ") + access_label(access) + "." + list_label + " path `"
            + normalized + "` is invalid: " + exception_message(std::current_exception())
        );
    }
}

CompiledSandboxPathList compile_list(
    SandboxAccess access,
    const SandboxPathList& list,
    const std::string& filename_encoding
) {
    CompiledSandboxPathList compiled;
    compiled.allow_present = list.allow_present || !list.allow.empty();
    for (std::size_t i = 0; i < list.allow.size(); ++i) {
        compiled.allow.push_back(compile_root(access, "allow", list.allow[i], filename_encoding));
    }
    for (std::size_t i = 0; i < list.deny.size(); ++i) {
        compiled.deny.push_back(compile_root(access, "deny", list.deny[i], filename_encoding));
    }
    return compiled;
}

} // namespace

bool sandbox_is_unrestricted(const CompiledFilesystemSandbox* sandbox, SandboxAccess access) {
    if (sandbox == nullptr) {
        return true;
    }
    const CompiledSandboxPathList& rules = compiled_list(*sandbox, access);
    return !rules.allow_present && rules.deny.empty();
}

void authorize_canonical_path(
    const CompiledFilesystemSandbox* sandbox,
    SandboxAccess access,
    const std::string& resolved
) {
    if (sandbox_is_unrestricted(sandbox, access)) {
        return;
    }
    const CompiledSandboxPathList& rules = compiled_list(*sandbox, access);
    for (std::size_t i = 0; i < rules.deny.size(); ++i) {
        if (host_path_is_within(resolved, rules.deny[i])) {
            throw SandboxError(
                std::string(access_label(access)) + " access to `" + resolved
                    + "` is denied by sandbox rule `" + rules.deny[i] + "`",
                access_label(access),
                resolved,
                rules.deny[i],
                "denied_by_rule"
            );
        }
    }
    if (!rules.allow_present) {
        return;
    }
    for (std::size_t i = 0; i < rules.allow.size(); ++i) {
        if (host_path_is_within(resolved, rules.allow[i])) {
            return;
        }
    }
    throw SandboxError(
        std::string(access_label(access)) + " access to `" + resolved
            + "` is outside the configured sandbox",
        access_label(access),
        resolved,
        "",
        "outside_allow"
    );
}

CompiledFilesystemSandbox compile_filesystem_sandbox(
    const FilesystemSandbox& sandbox,
    const std::string& filename_encoding
) {
    CompiledFilesystemSandbox compiled;
    compiled.exec_cwd =
        compile_list(SANDBOX_EXEC_CWD, source_list(sandbox, SANDBOX_EXEC_CWD), filename_encoding);
    compiled.read =
        compile_list(SANDBOX_READ, source_list(sandbox, SANDBOX_READ), filename_encoding);
    compiled.write =
        compile_list(SANDBOX_WRITE, source_list(sandbox, SANDBOX_WRITE), filename_encoding);
    return compiled;
}

void authorize_path(
    const CompiledFilesystemSandbox* sandbox,
    SandboxAccess access,
    const std::string& path
) {
    if (!path_utils::is_absolute_path(path)) {
        throw SandboxError(
            std::string("path `") + path + "` is not absolute",
            access_label(access),
            path,
            "",
            "path_not_absolute"
        );
    }

    if (sandbox_is_unrestricted(sandbox, access)) {
        return;
    }

    std::string resolved;
    try {
        resolved = canonicalize_for_sandbox(path);
    } catch (const SandboxError& error) {
        throw SandboxError(error.what(), access_label(access), path, "", "path_resolution");
    }
    authorize_canonical_path(sandbox, access, resolved);
}
