#include "platform/path_utils.h"
#include "platform/platform_macro.h"

#include <algorithm>
#include <cerrno>

namespace path_utils {

char native_separator() {
#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
    return '\\';
#elif defined(REMOTE_EXEC_CPP_PLATFORM_POSIX)
    return '/';
#endif
}

bool is_separator(char ch) {
    return ch == '/' || ch == native_separator();
}

bool is_absolute_path(const std::string& path) {
    AbsolutePathPrefix prefix;
    return parse_absolute_path_prefix(path, &prefix);
}

std::string parent_directory(const std::string& path) {
    AbsolutePathPrefix prefix;
    const bool absolute = parse_absolute_path_prefix(path, &prefix);
    std::size_t end = path.size();
    while (end > prefix.start && is_separator(path[end - 1U]))
        --end;
    if (absolute && end <= prefix.start)
        return std::string();
    std::size_t slash = end;
    while (slash > prefix.start && !is_separator(path[slash - 1U]))
        --slash;
    if (absolute && slash <= prefix.start)
        return prefix.value;
    if (!slash)
        return std::string();
    while (slash > prefix.start && is_separator(path[slash - 1U]))
        --slash;
    if (absolute && slash <= prefix.start)
        return prefix.value;
    return path.substr(0U, slash);
}

std::string leaf_name(const std::string& path) {
    AbsolutePathPrefix prefix;
    const bool absolute = parse_absolute_path_prefix(path, &prefix);
    std::size_t end = path.size();
    while (end > prefix.start && is_separator(path[end - 1U]))
        --end;
    if (absolute && end <= prefix.start)
        return std::string();
    std::size_t start = end;
    while (start > prefix.start && !is_separator(path[start - 1U]))
        --start;
    return path.substr(start, end - start);
}

std::string join_path(const std::string& base, const std::string& child) {
    std::string normalized_child = child;
#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
    std::replace(normalized_child.begin(), normalized_child.end(), '/', '\\');
#endif
    if (base.empty()) {
        return normalized_child;
    }
    std::string joined = base;
#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
    std::replace(joined.begin(), joined.end(), '/', '\\');
#endif
    if (joined[joined.size() - 1] != native_separator()) {
        joined.push_back(native_separator());
    }
    joined += normalized_child;
    return joined;
}

std::string lexical_normalize(const std::string& path) {
    AbsolutePathPrefix prefix;
    parse_absolute_path_prefix(path, &prefix);
    std::vector<std::string> components;
    std::size_t start = prefix.start;
    for (std::size_t end = start; end <= path.size(); ++end) {
        if (end != path.size() && !is_separator(path[end]))
            continue;
        if (end > start) {
            const std::string part = path.substr(start, end - start);
            if (part == "..") {
                if (!components.empty())
                    components.pop_back();
            } else if (part != ".") {
                components.push_back(part);
            }
        }
        start = end + 1U;
    }
    std::string result = prefix.value;
    for (const auto& part : components) {
        if (!result.empty() && result.back() != native_separator())
            result.push_back(native_separator());
        result += part;
    }
    return result;
}

void create_parent_directories(const std::string& path) {
    const std::string parent = parent_directory(path);
    if (parent.empty()) {
        return;
    }

    AbsolutePathPrefix prefix;
    parse_absolute_path_prefix(parent, &prefix);
    std::string current = prefix.value;
    for (std::size_t i = prefix.start; i < parent.size(); ++i) {
        const char ch = parent[i];
        current.push_back(ch);
        if (!is_separator(ch)) {
            continue;
        }
        if (current.size() == 1) {
            continue;
        }
        if (current.size() == 3 && current[1] == ':') {
            continue;
        }
        current.erase(current.size() - 1);
        make_directory_if_missing(current);
        current.push_back(ch);
    }
    make_directory_if_missing(parent);
}

bool remove_tree(const std::string& path) {
    PathMetadata metadata;
    if (!path_metadata_no_follow(path, &metadata)) {
        return errno == ENOENT;
    }
    if (!metadata.is_directory || metadata.is_symlink) {
        return remove_path(path);
    }
    const std::vector<DirectoryEntryInfo> entries = read_directory_entries(path);
    bool removed = true;
    int failure = 0;
    for (std::size_t i = 0; i < entries.size(); ++i) {
        if (!remove_tree(join_path(path, entries[i].name))) {
            if (!failure)
                failure = errno;
            removed = false;
        }
    }
    if (!remove_directory(path)) {
        if (!failure)
            failure = errno;
        removed = false;
    }
    if (!removed)
        errno = failure;
    return removed;
}

} // namespace path_utils
