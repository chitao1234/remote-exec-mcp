#define _POSIX_C_SOURCE 200112L

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>

#include "native_posix_internal.h"
#include "rex/rex_text.h"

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
    rex_text text;

    rex_text_init(&text, message, sizeof(message));
    (void)rex_text_append(&text, stage);
    (void)rex_text_append(&text, " (errno=");
    (void)rex_text_append_long(&text, (long)saved);
    (void)rex_text_append(&text, ")");
    rex_error_set(err, REX_ERR_IO, message);
}

#if defined(REX_PORT_TEST)
#include "rex/rex_posix_test.h"
static int native_test_command;
static unsigned native_test_occurrence;

void rex_posix_native_test_fail(int cloexec, unsigned occurrence)
{
    native_test_command = cloexec ? F_SETFD : F_SETFL;
    native_test_occurrence = occurrence;
}
#endif

static rex_result set_flags(int fd, int get, int set, int extra, rex_error *err)
{
    int flags = fcntl(fd, get, 0);
    int result;

    if (flags < 0) {
        rex_posix_fail(err, get == F_GETFL ? "fcntl(F_GETFL) failed" : "fcntl(F_GETFD) failed");
        return REX_ERR_IO;
    }
#if defined(REX_PORT_TEST)
    if (set == native_test_command && native_test_occurrence != 0U
        && --native_test_occurrence == 0U) {
        errno = EIO;
        result = -1;
    } else
#endif
        result = fcntl(fd, set, flags | extra);
    if (result < 0) {
        rex_posix_fail(
            err,
            set == F_SETFL ? "fcntl(O_NONBLOCK) failed" : "fcntl(FD_CLOEXEC) failed"
        );
        return REX_ERR_IO;
    }
    return REX_OK;
}

rex_result rex_posix_set_nonblocking(int fd, rex_error *err)
{
    return set_flags(fd, F_GETFL, F_SETFL, O_NONBLOCK, err);
}

rex_result rex_posix_set_cloexec(int fd, rex_error *err)
{
    return set_flags(fd, F_GETFD, F_SETFD, FD_CLOEXEC, err);
}
