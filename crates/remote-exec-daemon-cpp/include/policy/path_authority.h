#pragma once

#include <map>
#include <string>

#include "platform/path_utils.h"
#include "platform/scoped_file.h"
#include "policy/filesystem_sandbox.h"
#include "runtime/route_context.h"

// Resolves operation paths, enforces the endpoint sandbox, and owns the file
// access that follows. Mirrors the Rust host `PathAuthority`.
class PathAuthority {
public:
    explicit PathAuthority(const PathResolutionContext& context);

    // Resolve UTF-8 inputs against a native base and return native paths.
    // Other operations below accept already-native paths.
    std::string resolve(const std::string& raw, SandboxAccess access) const;
    std::string resolve_from(
        const std::string& base,
        const std::string& raw,
        SandboxAccess access
    ) const;
    std::string resolve_cached_from(
        const std::string& base,
        const std::string& raw,
        SandboxAccess access,
        std::map<std::string, std::string>* cache
    ) const;
    // Authorize an already-native path from traversal, without re-encoding it.
    void authorize_cached(
        const std::string& native,
        SandboxAccess access,
        std::map<std::string, std::string>* cache
    ) const;
    void authorize(SandboxAccess access, const std::string& path) const;

    ScopedFile open_read(const std::string& path) const;
    ScopedFile open_write(const std::string& path, bool create_parent) const;
    bool rename(const std::string& source, const std::string& destination) const;
    bool remove(const std::string& path) const;
    bool stat(const std::string& path, path_utils::PathMetadata* metadata) const;

private:
    PathResolutionContext context_;
};
