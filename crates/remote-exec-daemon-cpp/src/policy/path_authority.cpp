#include "policy/path_authority.h"

PathAuthority::PathAuthority(const PathResolutionContext& context) : context_(context) {
}

std::string PathAuthority::resolve(const std::string& raw, SandboxAccess access) const {
    return resolve_from(context_.default_workdir, raw, access);
}

std::string PathAuthority::resolve_from(
    const std::string& base,
    const std::string& raw,
    SandboxAccess access
) const {
    const std::string resolved =
        resolve_input_path_for_policy(host_path_policy(), base, raw, context_.windows_posix_root);
    authorize(access, resolved);
    return resolved;
}

void PathAuthority::authorize(SandboxAccess access, const std::string& path) const {
    // No sandbox means allow all. The CLI relies on this and runs relative.
    if (context_.active_sandbox == nullptr) {
        return;
    }
    authorize_path(context_.active_sandbox, access, path);
}

ScopedFile PathAuthority::open_read(const std::string& path) const {
    return ScopedFile(path_utils::open_file(path, "rb"));
}

ScopedFile PathAuthority::open_write(const std::string& path, bool create_parent) const {
    if (create_parent) {
        path_utils::create_parent_directories(path);
    }
    return ScopedFile(path_utils::open_file(path, "wb"));
}

bool PathAuthority::rename(const std::string& source, const std::string& destination) const {
    return path_utils::rename_path(source, destination);
}

bool PathAuthority::remove(const std::string& path) const {
    return path_utils::remove_path(path);
}

bool PathAuthority::stat(const std::string& path, path_utils::PathMetadata* metadata) const {
    return path_utils::path_metadata(path, metadata);
}
