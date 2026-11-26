#include "platform/platform_macro.h"
#include <cerrno>
#include <cstdio>
#include <cstdlib>

#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
#include <windows.h>
#elif defined(REMOTE_EXEC_CPP_PLATFORM_POSIX)
#include <time.h>
#endif

namespace {

bool parse_milliseconds(const char* text, unsigned long* value) {
    if (text == nullptr || text[0] == '\0')
        return false;
    char* end = nullptr;
    errno = 0;
    const unsigned long parsed = std::strtoul(text, &end, 10);
    if (errno != 0 || end == text || *end != '\0')
        return false;
    *value = parsed;
    return true;
}

void wait_milliseconds(unsigned long milliseconds) {
#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
    Sleep(milliseconds);
#elif defined(REMOTE_EXEC_CPP_PLATFORM_POSIX)
    struct timespec delay;
    delay.tv_sec = static_cast<time_t>(milliseconds / 1000UL);
    delay.tv_nsec = static_cast<long>((milliseconds % 1000UL) * 1000000UL);
    while (nanosleep(&delay, &delay) != 0 && errno == EINTR) {
    }
#endif
}

bool copy_file_to_stdout(const char* path) {
    std::FILE* input = std::fopen(path, "rb");
    if (input == nullptr)
        return false;

    char buffer[4096];
    bool ok = true;
    while (true) {
        const std::size_t received = std::fread(buffer, 1U, sizeof(buffer), input);
        if (received != 0U && std::fwrite(buffer, 1U, received, stdout) != received) {
            ok = false;
            break;
        }
        if (received < sizeof(buffer)) {
            ok = std::feof(input) != 0;
            break;
        }
    }
    if (std::fclose(input) != 0)
        ok = false;
    if (ok && std::fflush(stdout) != 0)
        ok = false;
    return ok;
}

} // namespace

// A deliberately tiny process fixture for remote exec tests. It emits an
// optional file and then waits so a test can issue control requests against a
// session that is guaranteed to remain alive. It uses only the platform CRT
// and does not depend on a shell command being available on legacy Windows.
int main(int argc, char** argv) {
    if (argc != 2 && argc != 3)
        return 2;

    unsigned long milliseconds = 0UL;
    if (!parse_milliseconds(argv[1], &milliseconds))
        return 2;
    if (argc == 3 && !copy_file_to_stdout(argv[2]))
        return 1;
    wait_milliseconds(milliseconds);
    return 0;
}
