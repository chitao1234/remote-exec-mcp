#include <cctype>
#include <cstdint>
#include <string>

#ifdef _WIN32
#include "platform/tick_clock.h"
#include <windows.h>
#else
#include <cctype>
#include <errno.h>
#include <sys/time.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>
#endif

#include "core/text_utils.h"
#include "platform/platform.h"

namespace platform {

void initialize_process_error_mode() {
#ifdef _WIN32
    // Children inherit this unattended policy. SetErrorMode is process-wide;
    // preserve inherited flags once at startup, never toggle it around spawn.
    const UINT required = SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX;
    const UINT inherited = SetErrorMode(required);
    SetErrorMode(inherited | required);
#endif
}

std::uint64_t monotonic_ms() {
#ifdef _WIN32
    static detail::TickClock32 clock;
    return clock.sample([]() { return static_cast<std::uint32_t>(GetTickCount()); });
#else
#ifdef CLOCK_MONOTONIC
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
        return static_cast<std::uint64_t>(ts.tv_sec) * 1000ULL
               + static_cast<std::uint64_t>(ts.tv_nsec / 1000000L);
    }
#endif
    struct timeval tv;
    gettimeofday(&tv, nullptr);
    return static_cast<std::uint64_t>(tv.tv_sec) * 1000ULL
           + static_cast<std::uint64_t>(tv.tv_usec / 1000L);
#endif
}

void sleep_ms(unsigned long ms) {
#ifdef _WIN32
    Sleep(ms);
#else
    struct timespec requested;
    requested.tv_sec = static_cast<time_t>(ms / 1000UL);
    requested.tv_nsec = static_cast<long>((ms % 1000UL) * 1000000UL);
    while (nanosleep(&requested, &requested) != 0 && errno == EINTR) {
    }
#endif
}

std::string hostname() {
#ifdef _WIN32
    char buffer[MAX_COMPUTERNAME_LENGTH + 1];
    DWORD size = MAX_COMPUTERNAME_LENGTH + 1;
    if (GetComputerNameA(buffer, &size) == 0) {
        return "windows";
    }
    return std::string(buffer, size);
#else
    char buffer[256];
    if (gethostname(buffer, sizeof(buffer)) != 0) {
        return "posix";
    }
    buffer[sizeof(buffer) - 1] = '\0';
    return buffer;
#endif
}

std::string platform_name() {
#ifdef _WIN32
    return "windows";
#elif defined(__APPLE__) && defined(__MACH__)
    return "macos";
#else
    struct utsname uts;
    if (uname(&uts) == 0) {
        std::string sysname = lowercase_ascii(uts.sysname);
        return sysname.empty() ? "unix" : sysname;
    }
    return "unix";
#endif
}

std::string arch_name() {
#ifdef _WIN32
#if defined(_M_X64) || defined(__x86_64__)
    return "x86_64";
#elif defined(_M_IX86) || defined(__i386__)
    return "x86";
#elif defined(_M_ARM64) || defined(__aarch64__)
    return "aarch64";
#else
    return "unknown";
#endif
#elif defined(__APPLE__) && defined(__MACH__) && defined(__aarch64__)
    return "aarch64";
#else
    struct utsname uts;
    if (uname(&uts) == 0 && uts.machine[0] != '\0') {
        return uts.machine;
    }
    return "unknown";
#endif
}

bool is_absolute_path(const std::string& path) {
#ifdef _WIN32
    return (path.size() >= 3 && std::isalpha(static_cast<unsigned char>(path[0])) != 0
            && path[1] == ':' && (path[2] == '\\' || path[2] == '/'))
           || path.rfind("\\\\", 0) == 0 || path.rfind("//", 0) == 0;
#else
    return !path.empty() && path[0] == '/';
#endif
}

} // namespace platform
