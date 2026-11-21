#include "policy/filesystem_sandbox.h"

#include <vector>
#include <windows.h>

#include "core/exception_message.h"
#include "platform/path_utils.h"
#include "platform/win32_error.h"
#include "platform/win32_native_string.h"

namespace {

remote_exec_win32::NativeString native_from_utf8_path(const std::string& value) {
    try {
        return remote_exec_win32::native_from_utf8(value, "sandbox path");
    } catch (const std::exception& ex) {
        throw SandboxError(
            std::string("unable to convert path for Win32: ")
            + exception_message(std::current_exception())
        );
    }
}

std::string utf8_from_native_path(const remote_exec_win32::NativeString& value) {
    try {
        return remote_exec_win32::utf8_from_native(value, "sandbox path");
    } catch (const std::exception& ex) {
        throw SandboxError(
            std::string("unable to convert Win32 path to UTF-8: ")
            + exception_message(std::current_exception())
        );
    }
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
            return path_utils::lexical_normalize(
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

    const std::string parent = path_utils::parent_directory(full);
    const std::string long_name =
        remote_exec_win32::utf8_from_native(data.cFileName, "FindFirstFile");
    if (parent.empty() || long_name.empty()) {
        return full;
    }
    return path_utils::lexical_normalize(path_utils::join_path(parent, long_name));
}

std::string canonicalize_existing_windows_path(const std::string& path) {
    const std::string full = full_windows_path_for_existing_path(path);
    path_utils::AbsolutePathPrefix parsed;
    if (!path_utils::parse_absolute_path_prefix(full, &parsed))
        throw SandboxError("canonical Windows path has no absolute root");
    // Drive and UNC-share roots are anchors, not entries to probe with
    // FindFirstFile. Resolve spelling/reparse status only below this root.
    const std::string prefix = parsed.value;
    const std::size_t start = parsed.start;

    std::string rebuilt = prefix;
    std::string current;
    for (std::size_t index = start; index <= full.size(); ++index) {
        if (index != full.size() && full[index] != '\\' && full[index] != '/') {
            current.push_back(full[index]);
            continue;
        }
        if (current.empty()) {
            continue;
        }

        const std::string probe = path_utils::join_path(rebuilt, current);
        const std::string canonical_probe = long_windows_leaf_for_existing_path(probe);
        const std::string canonical_name = path_utils::leaf_name(canonical_probe);
        rebuilt = path_utils::join_path(rebuilt, canonical_name.empty() ? current : canonical_name);
        current.clear();
    }

    return path_utils::lexical_normalize(rebuilt.empty() ? full : rebuilt);
}

} // namespace

std::string canonicalize_for_sandbox(const std::string& path) {
    const std::string normalized = path_utils::lexical_normalize(path);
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
                rebuilt = path_utils::join_path(rebuilt, *it);
            }
            return path_utils::lexical_normalize(rebuilt);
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

        const std::string name = path_utils::leaf_name(probe);
        if (name.empty()) {
            return normalized;
        }
        missing_components.push_back(name);

        const std::string parent = path_utils::parent_directory(probe);
        if (parent.empty() || parent == probe) {
            throw SandboxError("unable to resolve an existing ancestor for `" + normalized + "`");
        }
        probe = parent;
    }
}
