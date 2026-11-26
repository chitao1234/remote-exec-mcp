#pragma once
#include "platform/platform_macro.h"

#include <cerrno>
#include <cstddef>
#include <cstdio>

namespace stdio_retry {

inline std::size_t write_batch_size(std::size_t remaining) {
#ifdef REMOTE_EXEC_CPP_WINDOWS_NT3X
    // Large single CRT writes can stall for seconds on NT 3.x. Submit borrowed
    // bytes in smaller batches; callers retain their own progress/flush policy.
    return remaining > 64U * 1024U ? 64U * 1024U : remaining;
#else
    return remaining;
#endif
}

inline std::size_t fread_some(FILE* file, char* data, std::size_t size) {
    std::size_t offset = 0;
    while (offset < size) {
        errno = 0;
        const std::size_t received = std::fread(data + offset, 1, size - offset, file);
        offset += received;
        if (offset == size) {
            return offset;
        }
        if (std::ferror(file) != 0) {
#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
            if (errno == EINTR) {
                std::clearerr(file);
                continue;
            }
#endif
            return offset;
        }
        return offset;
    }
    return offset;
}

inline bool fwrite_all(FILE* file, const char* data, std::size_t size) {
    std::size_t offset = 0;
    while (offset < size) {
        errno = 0;
        const std::size_t written =
            std::fwrite(data + offset, 1, write_batch_size(size - offset), file);
        offset += written;
        if (offset == size) {
            return true;
        }
        if (std::ferror(file) != 0) {
#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
            if (errno == EINTR) {
                std::clearerr(file);
                continue;
            }
#endif
            return false;
        }
        if (written == 0U) {
            return false;
        }
    }
    return true;
}

} // namespace stdio_retry
