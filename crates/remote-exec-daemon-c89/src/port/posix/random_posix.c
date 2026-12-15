#define _POSIX_C_SOURCE 200112L

#include "rex/rex_random.h"
#include "rex/rex_random_test.h"
#include "native_posix_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

#if defined(REX_PLATFORM_LINUX)
#include <sys/random.h>
#endif

#if defined(REX_PORT_TEST)
static int random_test_fail;

void rex_random_test_fail(int enabled)
{
    random_test_fail = enabled;
}
#endif

rex_result rex_random_bytes(void *out, rex_size length, rex_error *err)
{
    rex_u8 *cursor = (rex_u8 *)out;
    rex_size remaining = length;
    int fd;

    if (length == 0U)
        return REX_OK;
    if (out == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "random output buffer is null");
        return REX_ERR_INVALID;
    }
#if defined(REX_PORT_TEST)
    if (random_test_fail) {
        rex_error_set(err, REX_ERR_IO, "platform random source failed");
        return REX_ERR_IO;
    }
#endif
#if defined(REX_PLATFORM_LINUX)
    while (remaining != 0U) {
        ssize_t got = getrandom(cursor, remaining, 0U);

        if (got > 0) {
            cursor += got;
            remaining -= (rex_size)got;
            continue;
        }
        if (got == 0) {
            rex_error_set(err, REX_ERR_IO, "getrandom returned no bytes");
            return REX_ERR_IO;
        }
        if (errno == EINTR)
            continue;
        if (errno == ENOSYS)
            break;
        rex_error_set(err, REX_ERR_IO, "getrandom failed");
        return REX_ERR_IO;
    }
    if (remaining == 0U)
        return REX_OK;
#endif
    fd = open("/dev/urandom", O_RDONLY);
    if (fd < 0) {
        rex_error_set(err, REX_ERR_IO, "cannot open /dev/urandom");
        return REX_ERR_IO;
    }
    if (rex_posix_set_cloexec(fd, err) != REX_OK) {
        (void)close(fd);
        return REX_ERR_IO;
    }
    while (remaining != 0U) {
        ssize_t got = read(fd, cursor, remaining);

        if (got > 0) {
            cursor += got;
            remaining -= (rex_size)got;
            continue;
        }
        if (got < 0 && errno == EINTR)
            continue;
        if (got == 0)
            rex_error_set(err, REX_ERR_IO, "unexpected EOF from /dev/urandom");
        else
            rex_error_set(err, REX_ERR_IO, "cannot read /dev/urandom");
        (void)close(fd);
        return REX_ERR_IO;
    }
    (void)close(fd);
    return REX_OK;
}
