#pragma once
#include "platform/platform_macro.h"

#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32

#include <stdexcept>
#include <string>
#include <vector>

#include <windows.h>

#include "platform/win32_error.h"
#include "platform/win32_native_string.h"

namespace remote_exec_win32 {

inline bool needs_explicit_exec_application(DWORD version) {
#ifdef REMOTE_EXEC_CPP_WINDOWS_NT3X
    const auto release = version & 0xffffU;
    return (version & 0x80000000UL) == 0U && (release == 0x0a03U || release == 0x3203U);
#else
    (void)version;
    return false;
#endif
}

// NT 3.1 and 3.5 cannot discover a quoted executable reliably when
// lpApplicationName is null. Resolve only the selected shell on those releases.
inline NativeString explicit_exec_application(const std::string& shell) {
    if (shell.empty())
        throw std::invalid_argument("exec shell is empty");
    const bool path_like = shell.find_first_of("/\\:") != std::string::npos;
    const auto name = native_from_utf8(shell, "exec shell resolution");
    std::vector<NativeChar> buffer(MAX_PATH);
    NativeChar* file_part = nullptr;
    if (!path_like) {
        const auto extension = native_from_ascii(".exe");
        for (;;) {
#ifdef REMOTE_EXEC_CPP_WINDOWS_ANSI_API
            const DWORD length = SearchPathA(
#else
            const DWORD length = SearchPathW(
#endif
                nullptr,
                name.c_str(),
                extension.c_str(),
                static_cast<DWORD>(buffer.size()),
                buffer.data(),
                &file_part
            );
            if (!length) {
                const DWORD error = GetLastError();
                throw std::runtime_error(
                    "resolving exec shell `" + shell
                    + "`: " + error_message_from_code(native_api_name("SearchPath").c_str(), error)
                );
            }
            if (length < buffer.size())
                return NativeString(buffer.data(), length);
            buffer.resize(static_cast<std::size_t>(length) + 1U);
        }
    }
    NativeString executable = name;
    const auto separator = shell.find_last_of("/\\:");
    if (shell.find('.', separator == std::string::npos ? 0U : separator + 1U) == std::string::npos)
        executable += native_from_ascii(".exe");
    for (;;) {
        const DWORD length = get_full_path_name_native(
            executable.c_str(),
            static_cast<DWORD>(buffer.size()),
            buffer.data(),
            &file_part
        );
        if (!length) {
            const DWORD error = GetLastError();
            throw std::runtime_error(
                "resolving exec shell `" + shell
                + "`: " + error_message_from_code(native_api_name("GetFullPathName").c_str(), error)
            );
        }
        if (length < buffer.size())
            return NativeString(buffer.data(), length);
        buffer.resize(static_cast<std::size_t>(length) + 1U);
    }
}

} // namespace remote_exec_win32

#endif
