#ifndef REX_NATIVE_POSIX_INTERNAL_H
#define REX_NATIVE_POSIX_INTERNAL_H

#include "rex/rex_error.h"
#include "rex/rex_log.h"

/* Shared native leaf operations. No loop, spawner or proc layout is exposed. */
void rex_posix_log_failure(
    const char *file,
    int line,
    const char *api,
    int error,
    unsigned long value
);
void rex_posix_fail(rex_error *err, const char *stage);
rex_result rex_posix_set_nonblocking(int fd, rex_error *err);
rex_result rex_posix_set_cloexec(int fd, rex_error *err);
/* Returns the read end of the process stop wake pipe, or -1 before install. */
int rex_posix_stop_fd(void);

#endif
