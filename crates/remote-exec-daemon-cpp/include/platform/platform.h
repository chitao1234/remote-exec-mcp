#pragma once
#include "platform/platform_macro.h"

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
#include "remote_exec_cpp_config.h"
#endif

namespace errno_error {
namespace detail {

#if defined(REMOTE_EXEC_CPP_PLATFORM_POSIX) && REMOTE_EXEC_CPP_HAVE_STRERROR_R
// strerror_r has different return types on GNU (char*) vs POSIX XSI (int).
inline std::string strerror_result(int ret, char* buffer, int errnum) {
    if (ret == 0) {
        return std::string(buffer);
    }
    return "errno " + std::to_string(errnum);
}

inline std::string strerror_result(char* ret, char*, int errnum) {
    if (ret != nullptr) {
        return std::string(ret);
    }
    return "errno " + std::to_string(errnum);
}
#endif

inline std::string fallback_message(int errnum) {
    return "errno " + std::to_string(errnum);
}

} // namespace detail

inline std::string message_from_errno(int errnum) {
#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
    const char* message = std::strerror(errnum);
    if (message != nullptr) {
        return std::string(message);
    }
    return detail::fallback_message(errnum);
#elif defined(REMOTE_EXEC_CPP_PLATFORM_POSIX) && REMOTE_EXEC_CPP_HAVE_STRERROR_R
    char buffer[256];
    buffer[0] = '\0';
    return detail::strerror_result(strerror_r(errnum, buffer, sizeof(buffer)), buffer, errnum);
#else
    return detail::fallback_message(errnum);
#endif
}

inline std::string operation_failed(const std::string& operation, int errnum) {
    return operation + " failed: " + message_from_errno(errnum);
}

} // namespace errno_error

namespace platform {

// Executable startup only: call before creating threads or child processes.
void initialize_process_error_mode();

std::uint64_t monotonic_ms();
void sleep_ms(unsigned long ms);

std::string hostname();
std::string platform_name();
std::string arch_name();

std::string resolve_default_shell(
    const std::string& configured_default_shell,
    const std::string& windows_posix_root = std::string()
);
std::string selected_shell(
    const std::string& shell_override,
    const std::string& default_shell,
    const std::string& windows_posix_root = std::string()
);
bool should_set_chere_invoking(
    const std::string& shell,
    const std::string& windows_posix_root = std::string()
);
std::vector<std::string> shell_argv(
    const std::string& shell,
    bool login,
    const std::string& command
);

} // namespace platform
