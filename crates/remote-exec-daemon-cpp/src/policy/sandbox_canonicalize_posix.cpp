#include "policy/filesystem_sandbox.h"

#include <cerrno>
#include <climits>
#include <cstdlib>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

#include "platform/path_utils.h"
#include "platform/platform.h"

namespace {

bool resolve_existing_path(const std::string& path, std::string* result) {
    char buffer[PATH_MAX];
    if (realpath(path.c_str(), buffer) == nullptr) {
        return false;
    }
    result->assign(buffer);
    return true;
}

std::string unable_to_resolve_ancestor_message(const std::string& path) {
    return "unable to resolve an existing ancestor for `" + path + "`";
}

bool has_parent_component(const std::string& path) {
    std::size_t start = 0U;
    while (start < path.size()) {
        while (start < path.size() && path[start] == '/') {
            ++start;
        }
        const std::size_t end = path.find('/', start);
        const std::size_t length = (end == std::string::npos ? path.size() : end) - start;
        if (length == 2U && path.compare(start, length, "..") == 0) {
            return true;
        }
        if (end == std::string::npos) {
            break;
        }
        start = end + 1U;
    }
    return false;
}

std::string canonicalize_posix_with_parent_components(const std::string& path) {
    std::string current = "/";
    std::size_t start = 1U;
    while (start <= path.size()) {
        const std::size_t end = path.find('/', start);
        const std::size_t stop = end == std::string::npos ? path.size() : end;
        const std::string component = path.substr(start, stop - start);
        if (component == "..") {
            const std::size_t slash = current.find_last_of('/');
            current = slash == std::string::npos || slash == 0U ? "/" : current.substr(0, slash);
        } else if (!component.empty() && component != ".") {
            std::string candidate = current;
            if (candidate != "/")
                candidate += '/';
            candidate += component;
            struct stat info;
            if (::lstat(candidate.c_str(), &info) == 0) {
                if (!resolve_existing_path(candidate, &current)) {
                    throw SandboxError(
                        "unable to canonicalize `" + path
                        + "`: " + errno_error::message_from_errno(errno)
                    );
                }
            } else if (errno == ENOENT) {
                current = candidate;
            } else {
                throw SandboxError(
                    "unable to canonicalize `" + path
                    + "`: " + errno_error::message_from_errno(errno)
                );
            }
        }
        if (end == std::string::npos) {
            break;
        }
        start = end + 1U;
    }
    return current;
}

} // namespace

std::string canonicalize_for_sandbox(const std::string& path) {
    if (has_parent_component(path)) {
        return canonicalize_posix_with_parent_components(path);
    }
    const std::string normalized = path_utils::lexical_normalize(path);
    std::string probe = normalized;
    std::vector<std::string> missing_components;

    for (;;) {
        struct stat info;
        errno = 0;
        const bool exists = ::lstat(probe.c_str(), &info) == 0;
        if (exists) {
            errno = 0;
            std::string rebuilt;
            if (resolve_existing_path(probe, &rebuilt)) {
                rebuilt = path_utils::lexical_normalize(rebuilt);
                for (std::vector<std::string>::const_reverse_iterator it =
                         missing_components.rbegin();
                     it != missing_components.rend();
                     ++it) {
                    rebuilt = path_utils::join_path(rebuilt, *it);
                }
                return path_utils::lexical_normalize(rebuilt);
            }
            if (errno != ENOENT) {
                throw SandboxError(
                    "unable to canonicalize `" + normalized
                    + "`: " + errno_error::message_from_errno(errno)
                );
            }
        } else if (errno != ENOENT) {
            throw SandboxError(
                "unable to canonicalize `" + normalized
                + "`: " + errno_error::message_from_errno(errno)
            );
        }

        const std::string name = path_utils::leaf_name(probe);
        if (name.empty()) {
            throw SandboxError(unable_to_resolve_ancestor_message(normalized));
        }
        missing_components.push_back(name);

        const std::string parent = path_utils::parent_directory(probe);
        if (parent.empty() || parent == probe) {
            throw SandboxError(unable_to_resolve_ancestor_message(normalized));
        }
        probe = parent;
    }
}
