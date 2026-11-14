#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>

#include "platform/win32_error.h"
#include "platform/win32_native_string.h"
#else
#include <sys/stat.h>
#include <unistd.h>

#endif

#include "platform/path_utils.h"
#include "platform/platform.h"
#include "policy/filesystem_sandbox.h"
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

bool is_separator(PathPolicy policy, char ch) {
    if (policy.style == PATH_STYLE_WINDOWS) {
        return ch == '\\' || ch == '/';
    }
    return ch == '/';
}

char policy_separator(PathPolicy policy) {
    return policy.style == PATH_STYLE_WINDOWS ? '\\' : '/';
}

std::string unable_to_resolve_ancestor_message(const std::string& path) {
    return "unable to resolve an existing ancestor for `" + path + "`";
}

#ifndef _WIN32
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
            const std::string candidate =
                current == "/" ? current + component : current + "/" + component;
            struct stat info;
            if (::lstat(candidate.c_str(), &info) == 0) {
                char* resolved = realpath(candidate.c_str(), nullptr);
                if (resolved == nullptr) {
                    throw SandboxError(
                        "unable to canonicalize `" + path
                        + "`: " + errno_error::message_from_errno(errno)
                    );
                }
                current.assign(resolved);
                std::free(resolved);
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
#endif

std::string join_components(
    PathPolicy policy,
    const std::string& prefix,
    const std::vector<std::string>& parts
) {
    const char separator = policy_separator(policy);
    if (prefix.empty()) {
        std::string output;
        for (std::size_t i = 0; i < parts.size(); ++i) {
            if (i != 0) {
                output.push_back(separator);
            }
            output += parts[i];
        }
        return output;
    }

    std::string output = prefix;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        if (output.empty() || output[output.size() - 1] != separator) {
            output.push_back(separator);
        }
        output += parts[i];
    }
    return output;
}

std::string lexical_normalize_for_policy(PathPolicy policy, const std::string& raw) {
    const std::string normalized = normalize_for_system(policy, raw);
    std::string prefix;
    std::size_t start = 0;

    path_utils::AbsolutePathPrefix parsed_prefix;
    if (path_utils::parse_absolute_path_prefix(policy.style, normalized, &parsed_prefix)) {
        prefix = parsed_prefix.value;
        start = parsed_prefix.start;
    }

    std::vector<std::string> parts;
    std::string current;
    for (std::size_t i = start; i < normalized.size(); ++i) {
        const char ch = normalized[i];
        if (is_separator(policy, ch)) {
            if (current.empty()) {
                continue;
            }
            if (current == ".") {
                current.clear();
                continue;
            }
            if (current == "..") {
                if (!parts.empty()) {
                    parts.pop_back();
                }
                current.clear();
                continue;
            }
            parts.push_back(current);
            current.clear();
            continue;
        }
        current.push_back(ch);
    }

    if (!current.empty() && current != ".") {
        if (current == "..") {
            if (!parts.empty()) {
                parts.pop_back();
            }
        } else {
            parts.push_back(current);
        }
    }

    const std::string output = join_components(policy, prefix, parts);
    if (output.empty() && !prefix.empty()) {
        return prefix;
    }
    return output;
}

#ifdef _WIN32
remote_exec_win32::NativeString native_from_utf8_path(const std::string& value) {
    try {
        return remote_exec_win32::native_from_utf8(value, "sandbox path");
    } catch (const std::exception& ex) {
        throw SandboxError(std::string("unable to convert path for Win32: ") + ex.what());
    }
}

std::string utf8_from_native_path(const remote_exec_win32::NativeString& value) {
    try {
        return remote_exec_win32::utf8_from_native(value, "sandbox path");
    } catch (const std::exception& ex) {
        throw SandboxError(std::string("unable to convert Win32 path to UTF-8: ") + ex.what());
    }
}

std::string basename_for_windows_path(std::string path) {
    while (path.size() > 3 && is_separator(windows_path_policy(), path[path.size() - 1])) {
        path.erase(path.size() - 1);
    }
    const std::size_t slash = path.find_last_of("\\/");
    if (slash == std::string::npos) {
        return "";
    }
    if (path.size() >= 3 && slash == 2 && path[1] == ':') {
        return "";
    }
    return path.substr(slash + 1);
}

std::string parent_for_windows_path(std::string path) {
    while (path.size() > 3 && is_separator(windows_path_policy(), path[path.size() - 1])) {
        path.erase(path.size() - 1);
    }
    const std::size_t slash = path.find_last_of("\\/");
    if (slash == std::string::npos) {
        return "";
    }
    if (path.size() >= 3 && slash == 2 && path[1] == ':') {
        return path.substr(0, 3);
    }
    if (slash == 0) {
        return path.substr(0, 1);
    }
    return path.substr(0, slash);
}

std::string full_windows_path_for_existing_path(const std::string& path) {
    const remote_exec_win32::NativeString native = native_from_utf8_path(path);
    // Do not rely on GetFullPathName(length=0); legacy Windows returns the
    // required length inconsistently. Grow a real buffer instead.
    std::vector<remote_exec_win32::NativeChar> buffer(MAX_PATH);
    for (;;) {
        const DWORD length = remote_exec_win32::get_full_path_name_native(
            native.c_str(),
            static_cast<DWORD>(buffer.size()),
            &buffer[0],
            nullptr
        );
        if (length == 0U) {
            throw SandboxError(
                "unable to canonicalize `" + path + "`: "
                + error_message_from_code(
                    remote_exec_win32::native_api_name("GetFullPathName").c_str(),
                    GetLastError()
                )
            );
        }
        if (length < buffer.size()) {
            return lexical_normalize_for_policy(
                windows_path_policy(),
                utf8_from_native_path(remote_exec_win32::NativeString(&buffer[0], length))
            );
        }
        buffer.resize(static_cast<std::size_t>(length) + 1U);
    }
}

std::string long_windows_leaf_for_existing_path(const std::string& path) {
    const std::string full = full_windows_path_for_existing_path(path);
    remote_exec_win32::NativeFindData data;
    const remote_exec_win32::NativeString native = native_from_utf8_path(full);
    HANDLE find = remote_exec_win32::find_first_file_native(native.c_str(), &data);
    if (find == INVALID_HANDLE_VALUE) {
        throw SandboxError(
            "unable to canonicalize `" + path + "`: "
            + error_message_from_code(
                remote_exec_win32::native_api_name("FindFirstFile").c_str(),
                GetLastError()
            )
        );
    }
    const DWORD attributes = data.dwFileAttributes;
    FindClose(find);
    if ((attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        throw SandboxError("sandbox path `" + path + "` traverses a Windows reparse point");
    }

    const std::string parent = parent_for_windows_path(full);
    const std::string long_name =
        remote_exec_win32::utf8_from_native(data.cFileName, "FindFirstFile");
    if (parent.empty() || long_name.empty()) {
        return full;
    }
    return lexical_normalize_for_policy(
        windows_path_policy(),
        join_for_policy(windows_path_policy(), parent, long_name)
    );
}

std::string canonicalize_existing_windows_path(const std::string& path) {
    const PathPolicy policy = windows_path_policy();
    const std::string full = full_windows_path_for_existing_path(path);
    std::string prefix;
    std::size_t start = 0U;

    if (full.size() >= 3 && full[1] == ':' && is_separator(policy, full[2])) {
        prefix = full.substr(0, 2);
        prefix.push_back('\\');
        start = 3U;
    } else if (full.rfind("\\\\", 0) == 0) {
        prefix = "\\\\";
        start = 2U;
    }

    std::string rebuilt = prefix;
    std::string current;
    for (std::size_t index = start; index <= full.size(); ++index) {
        if (index != full.size() && !is_separator(policy, full[index])) {
            current.push_back(full[index]);
            continue;
        }
        if (current.empty()) {
            continue;
        }

        const std::string probe = join_for_policy(policy, rebuilt, current);
        const std::string canonical_probe = long_windows_leaf_for_existing_path(probe);
        std::string canonical_name;
        if (!basename_for_policy(policy, canonical_probe, &canonical_name)
            || canonical_name.empty()) {
            canonical_name = current;
        }
        rebuilt = join_for_policy(policy, rebuilt, canonical_name);
        current.clear();
    }

    return lexical_normalize_for_policy(policy, rebuilt.empty() ? full : rebuilt);
}

std::string canonicalize_windows_for_sandbox(const std::string& path) {
    const PathPolicy policy = windows_path_policy();
    const std::string normalized = lexical_normalize_for_policy(policy, path);
    std::string probe = normalized;
    std::vector<std::string> missing_components;

    for (;;) {
        const remote_exec_win32::NativeString native_probe = native_from_utf8_path(probe);
        if (remote_exec_win32::get_file_attributes_native(native_probe.c_str())
            != INVALID_FILE_ATTRIBUTES) {
            std::string rebuilt = canonicalize_existing_windows_path(probe);
            for (std::vector<std::string>::const_reverse_iterator it = missing_components.rbegin();
                 it != missing_components.rend();
                 ++it) {
                rebuilt = join_for_policy(policy, rebuilt, *it);
            }
            return lexical_normalize_for_policy(policy, rebuilt);
        }

        const DWORD error = GetLastError();
        if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND) {
            throw SandboxError(
                "unable to canonicalize `" + normalized + "`: "
                + error_message_from_code(
                    remote_exec_win32::native_api_name("GetFileAttributes").c_str(),
                    error
                )
            );
        }

        const std::string name = basename_for_windows_path(probe);
        if (name.empty()) {
            return normalized;
        }
        missing_components.push_back(name);

        const std::string parent = parent_for_windows_path(probe);
        if (parent.empty() || parent == probe) {
            throw SandboxError(unable_to_resolve_ancestor_message(normalized));
        }
        probe = parent;
    }
}
#else
std::string basename_for_posix_path(std::string path) {
    while (path.size() > 1 && path[path.size() - 1] == '/') {
        path.erase(path.size() - 1);
    }
    if (path == "/") {
        return "";
    }
    const std::size_t slash = path.find_last_of('/');
    if (slash == std::string::npos) {
        return path;
    }
    return path.substr(slash + 1);
}

std::string parent_for_posix_path(std::string path) {
    while (path.size() > 1 && path[path.size() - 1] == '/') {
        path.erase(path.size() - 1);
    }
    const std::size_t slash = path.find_last_of('/');
    if (slash == std::string::npos) {
        return "";
    }
    if (slash == 0) {
        return "/";
    }
    return path.substr(0, slash);
}

std::string canonicalize_posix_for_sandbox(const std::string& path) {
    const PathPolicy policy = posix_path_policy();
    if (has_parent_component(path)) {
        return canonicalize_posix_with_parent_components(path);
    }
    const std::string normalized = lexical_normalize_for_policy(policy, path);
    std::string probe = normalized;
    std::vector<std::string> missing_components;

    for (;;) {
        struct stat info;
        errno = 0;
        const bool exists = ::lstat(probe.c_str(), &info) == 0;
        if (exists) {
            errno = 0;
            char* resolved = realpath(probe.c_str(), nullptr);
            if (resolved != nullptr) {
                std::string rebuilt(resolved);
                std::free(resolved);
                rebuilt = lexical_normalize_for_policy(policy, rebuilt);
                for (std::vector<std::string>::const_reverse_iterator it =
                         missing_components.rbegin();
                     it != missing_components.rend();
                     ++it) {
                    rebuilt = join_for_policy(policy, rebuilt, *it);
                }
                return lexical_normalize_for_policy(policy, rebuilt);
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

        const std::string name = basename_for_posix_path(probe);
        if (name.empty()) {
            throw SandboxError(unable_to_resolve_ancestor_message(normalized));
        }
        missing_components.push_back(name);

        const std::string parent = parent_for_posix_path(probe);
        if (parent.empty() || parent == probe) {
            throw SandboxError(unable_to_resolve_ancestor_message(normalized));
        }
        probe = parent;
    }
}
#endif

std::string compile_root(
    SandboxAccess access,
    const std::string& list_label,
    const std::string& raw
) {
    const PathPolicy policy = host_path_policy();
    if (!is_absolute_for_policy(policy, raw)) {
        throw SandboxError(
            std::string("sandbox ") + access_label(access) + "." + list_label + " path `" + raw
            + "` is not absolute"
        );
    }

    const std::string normalized = normalize_for_system(policy, raw);
    try {
        return canonicalize_for_sandbox(normalized);
    } catch (const SandboxError& ex) {
        throw SandboxError(
            std::string("sandbox ") + access_label(access) + "." + list_label + " path `"
            + normalized + "` is invalid: " + ex.what()
        );
    }
}

CompiledSandboxPathList compile_list(SandboxAccess access, const SandboxPathList& list) {
    CompiledSandboxPathList compiled;
    compiled.allow_present = list.allow_present || !list.allow.empty();
    for (std::size_t i = 0; i < list.allow.size(); ++i) {
        compiled.allow.push_back(compile_root(access, "allow", list.allow[i]));
    }
    for (std::size_t i = 0; i < list.deny.size(); ++i) {
        compiled.deny.push_back(compile_root(access, "deny", list.deny[i]));
    }
    return compiled;
}

} // namespace

std::string canonicalize_for_sandbox(const std::string& path) {
    const PathPolicy policy = host_path_policy();
#ifdef _WIN32
    if (policy.style == PATH_STYLE_WINDOWS) {
        return canonicalize_windows_for_sandbox(path);
    }
    return lexical_normalize_for_policy(policy, path);
#else
    (void)policy;
    return canonicalize_posix_for_sandbox(path);
#endif
}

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
                + "` is denied by sandbox rule `" + rules.deny[i] + "`"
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
        + "` is outside the configured sandbox"
    );
}

CompiledFilesystemSandbox compile_filesystem_sandbox(const FilesystemSandbox& sandbox) {
    CompiledFilesystemSandbox compiled;
    compiled.exec_cwd = compile_list(SANDBOX_EXEC_CWD, source_list(sandbox, SANDBOX_EXEC_CWD));
    compiled.read = compile_list(SANDBOX_READ, source_list(sandbox, SANDBOX_READ));
    compiled.write = compile_list(SANDBOX_WRITE, source_list(sandbox, SANDBOX_WRITE));
    return compiled;
}

void authorize_path(
    const CompiledFilesystemSandbox* sandbox,
    SandboxAccess access,
    const std::string& path
) {
    const PathPolicy policy = host_path_policy();
    if (!is_absolute_for_policy(policy, path)) {
        throw SandboxError(std::string("path `") + path + "` is not absolute");
    }

    if (sandbox_is_unrestricted(sandbox, access)) {
        return;
    }

    const std::string resolved = canonicalize_for_sandbox(path);
    authorize_canonical_path(sandbox, access, resolved);
}
