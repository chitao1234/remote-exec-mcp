#include "policy/path_compare.h"
#include "platform/platform_macro.h"

#include <cstdlib>
#include <string>
#include <vector>

#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
#include <limits.h>
#include <unistd.h>
#endif

#include "platform/path_utils.h"

#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
bool windows_path_component_equal(const std::string& left, const std::string& right);
#endif

namespace {

struct ParsedPath {
    std::string prefix;
    std::vector<std::string> components;
};

ParsedPath parse_host_path(const std::string& path) {
    ParsedPath parsed;
    std::size_t start = 0;

    path_utils::AbsolutePathPrefix parsed_prefix;
    if (path_utils::parse_absolute_path_prefix(path, parsed_prefix)) {
        parsed.prefix = parsed_prefix.value;
        start = parsed_prefix.start;
    }

    std::string current;
    for (std::size_t i = start; i < path.size(); ++i) {
        const char ch = path[i];
        if (path_utils::is_separator(ch)) {
            if (!current.empty()) {
                parsed.components.push_back(current);
                current.clear();
            }
            continue;
        }
        current.push_back(ch);
    }

    if (!current.empty()) {
        parsed.components.push_back(current);
    }

    return parsed;
}

bool component_equal(const std::string& left, const std::string& right) {
#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
    return windows_path_component_equal(left, right);
#elif defined(REMOTE_EXEC_CPP_PLATFORM_POSIX)
    return left == right;
#endif
}

bool prefixes_equal(const ParsedPath& left, const ParsedPath& right) {
    return component_equal(left.prefix, right.prefix);
}

#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
std::string existing_path_alias(const std::string& path) {
    char resolved[PATH_MAX];
    if (::realpath(path.c_str(), resolved) != nullptr)
        return std::string(resolved);
    return path;
}
#endif

} // namespace

bool host_path_equal(const std::string& left, const std::string& right) {
#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
    const std::string left_alias = existing_path_alias(left);
    const std::string right_alias = existing_path_alias(right);
    if (left_alias != left || right_alias != right)
        return host_path_equal(left_alias, right_alias);
#endif
    const ParsedPath left_path = parse_host_path(left);
    const ParsedPath right_path = parse_host_path(right);
    if (!prefixes_equal(left_path, right_path)) {
        return false;
    }
    if (left_path.components.size() != right_path.components.size()) {
        return false;
    }
    for (std::size_t i = 0; i < left_path.components.size(); ++i) {
        if (!component_equal(left_path.components[i], right_path.components[i])) {
            return false;
        }
    }
    return true;
}

bool host_path_has_prefix(const std::string& path, const std::string& prefix) {
    const ParsedPath path_value = parse_host_path(path);
    const ParsedPath prefix_value = parse_host_path(prefix);
    if (!prefixes_equal(path_value, prefix_value)) {
        return false;
    }
    if (path_value.components.size() < prefix_value.components.size()) {
        return false;
    }
    for (std::size_t i = 0; i < prefix_value.components.size(); ++i) {
        if (!component_equal(path_value.components[i], prefix_value.components[i])) {
            return false;
        }
    }
    return true;
}

bool host_path_is_within(const std::string& path, const std::string& root) {
#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
    if (root == "/") {
        return !path.empty() && path[0] == '/';
    }
    if (path == root) {
        return true;
    }
    if (path.size() <= root.size() || path.compare(0, root.size(), root) != 0) {
        return false;
    }
    return root[root.size() - 1] == '/' || path[root.size()] == '/';
#else
    return host_path_has_prefix(path, root);
#endif
}
