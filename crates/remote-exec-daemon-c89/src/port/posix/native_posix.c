#define _POSIX_C_SOURCE 200112L

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>

#include "native_posix_internal.h"

void rex_posix_log_failure(
    const char *file,
    int line,
    const char *api,
    int error,
    unsigned long value
)
{
    rex_log_line log;

    rex_log_begin(&log, REX_LOG_WARN, "posix", "operation failed");
    rex_log_str(&log, "api", api);
    rex_log_errno(&log, error);
    rex_log_uint(&log, "value", value);
    rex_log_str(&log, "file", file);
    rex_log_int(&log, "source_line", line);
    rex_log_flush(&log);
}

void rex_posix_fail(rex_error *err, const char *stage)
{
    int saved = errno;
    char message[160];

    snprintf(message, sizeof(message), "%s (errno=%d)", stage, saved);
    rex_error_set(err, REX_ERR_IO, message);
}

void rex_posix_set_nonblocking(int fd)
{
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) {
        rex_posix_log_failure(__FILE__, __LINE__, "fcntl(F_GETFL)", errno, (unsigned long)fd);
        return;
    }
    if (fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0)
        rex_posix_log_failure(__FILE__, __LINE__, "fcntl(O_NONBLOCK)", errno, (unsigned long)fd);
}

void rex_posix_set_cloexec(int fd)
{
    int flags = fcntl(fd, F_GETFD, 0);
    if (flags < 0) {
        rex_posix_log_failure(__FILE__, __LINE__, "fcntl(F_GETFD)", errno, (unsigned long)fd);
        return;
    }
    if (fcntl(fd, F_SETFD, flags | FD_CLOEXEC) < 0)
        rex_posix_log_failure(__FILE__, __LINE__, "fcntl(FD_CLOEXEC)", errno, (unsigned long)fd);
}
