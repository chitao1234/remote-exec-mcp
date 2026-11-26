#include "platform/platform_macro.h"
#include <chrono>
#include <cstdint>
#include <string>
#include <thread>

#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
#include <windows.h>
#elif defined(REMOTE_EXEC_CPP_PLATFORM_POSIX)
#include <sys/utsname.h>
#include <unistd.h>
#endif

#include "core/text_utils.h"
#include "platform/platform.h"

namespace platform {

void initialize_process_error_mode() {
#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
    // Children inherit this unattended policy. SetErrorMode is process-wide;
    // preserve inherited flags once at startup, never toggle it around spawn.
    const UINT required = SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX;
    const UINT inherited = SetErrorMode(required);
    SetErrorMode(inherited | required);
#endif
}

std::uint64_t monotonic_ms() {
    // steady_clock's epoch is unspecified. Flip the sign bit to map its signed
    // millisecond count into unsigned space without changing chronological order.
    const auto milliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(
                                  std::chrono::steady_clock::now().time_since_epoch()
    )
                                  .count();
    const auto signed_milliseconds = static_cast<std::int64_t>(milliseconds);
    return static_cast<std::uint64_t>(signed_milliseconds) ^ (std::uint64_t(1U) << 63U);
}

void sleep_ms(unsigned long ms) {
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

std::string hostname() {
#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
    char buffer[MAX_COMPUTERNAME_LENGTH + 1];
    DWORD size = MAX_COMPUTERNAME_LENGTH + 1;
    if (GetComputerNameA(buffer, &size) == 0) {
        return "windows";
    }
    return std::string(buffer, size);
#elif defined(REMOTE_EXEC_CPP_PLATFORM_POSIX)
    char buffer[256];
    if (gethostname(buffer, sizeof(buffer)) != 0) {
        return "posix";
    }
    buffer[sizeof(buffer) - 1] = '\0';
    return buffer;
#endif
}

std::string platform_name() {
#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
    return "windows";
#elif defined(REMOTE_EXEC_CPP_PLATFORM_MACOS)
    return "macos";
#elif defined(REMOTE_EXEC_CPP_PLATFORM_POSIX)
    struct utsname uts;
    if (uname(&uts) == 0) {
        std::string sysname = lowercase_ascii(uts.sysname);
        return sysname.empty() ? "unix" : sysname;
    }
    return "unix";
#endif
}

std::string arch_name() {
#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
#if defined(_M_X64) || defined(__x86_64__)
    return "x86_64";
#elif defined(_M_IX86) || defined(__i386__)
    return "x86";
#elif defined(_M_ARM64) || defined(__aarch64__)
    return "aarch64";
#else
    return "unknown";
#endif
#elif defined(REMOTE_EXEC_CPP_PLATFORM_MACOS) && defined(__aarch64__)
    return "aarch64";
#elif defined(REMOTE_EXEC_CPP_PLATFORM_POSIX)
    struct utsname uts;
    if (uname(&uts) == 0 && uts.machine[0] != '\0') {
        return uts.machine;
    }
    return "unknown";
#endif
}

} // namespace platform
