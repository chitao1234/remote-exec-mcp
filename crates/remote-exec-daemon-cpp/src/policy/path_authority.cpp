#include "policy/path_authority.h"

#include "platform/host_path.h"
#include "platform/path_encoding.h"

namespace {

void validate_path_input(const std::string& path) {
    if (path.empty()) {
        throw SandboxError("path must not be empty");
    }
    if (path.find('\0') != std::string::npos) {
        throw SandboxError("path must not contain NUL");
    }
}

} // namespace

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
    validate_path_input(raw);
    const std::string native = path_encoding::to_native_path(raw, context_.filename_encoding);
    const std::string resolved =
        host_path::resolve_input(base, native, context_.windows_posix_root);
    authorize(access, resolved);
    return resolved;
}

std::string PathAuthority::resolve_cached_from(
    const std::string& base,
    const std::string& raw,
    SandboxAccess access,
    std::map<std::string, std::string>* cache
) const {
    validate_path_input(raw);
    const std::string native = path_encoding::to_native_path(raw, context_.filename_encoding);
    const std::string resolved =
        host_path::resolve_input(base, native, context_.windows_posix_root);
    authorize_cached(resolved, access, cache);
    return resolved;
}

void PathAuthority::authorize_cached(
    const std::string& resolved,
    SandboxAccess access,
    std::map<std::string, std::string>* cache
) const {
    if (context_.active_sandbox == nullptr) {
        return;
    }
    if (!path_utils::is_absolute_path(resolved)) {
        throw SandboxError("path `" + resolved + "` is not absolute");
    }
    if (sandbox_is_unrestricted(context_.active_sandbox, access)) {
        return;
    }

    const std::string parent = path_utils::parent_directory(resolved);
    const std::string leaf = path_utils::leaf_name(resolved);
    const bool has_leaf =
        path_utils::is_absolute_path(parent) && !leaf.empty() && leaf != "." && leaf != "..";
    if (!has_leaf) {
        authorize_path(context_.active_sandbox, access, resolved);
        return;
    }

    std::string canonical_parent;
    std::map<std::string, std::string>::const_iterator cached = cache->find(parent);
    if (cached != cache->end()) {
        canonical_parent = cached->second;
    } else {
        try {
            canonical_parent = canonicalize_for_sandbox(parent);
            authorize_canonical_path(context_.active_sandbox, access, canonical_parent);
            (*cache)[parent] = canonical_parent;
        } catch (const SandboxError&) {
            authorize_path(context_.active_sandbox, access, resolved);
            return;
        }
    }

    errno = 0;
    path_utils::PathMetadata metadata;
    if (path_utils::path_metadata_no_follow(resolved, &metadata)) {
        if (metadata.is_symlink) {
            authorize_path(context_.active_sandbox, access, resolved);
            return;
        }
    } else if (errno != 0 && errno != ENOENT) {
        authorize_path(context_.active_sandbox, access, resolved);
        return;
    }

    const std::string canonical = path_utils::join_path(canonical_parent, leaf);
    authorize_canonical_path(context_.active_sandbox, access, canonical);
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
