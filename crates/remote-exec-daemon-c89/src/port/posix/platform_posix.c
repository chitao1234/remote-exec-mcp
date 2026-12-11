#include "rex/rex_platform.h"
#include "rex/rex_types.h"
#include "rex/rex_error.h"

#include <unistd.h>

const char *rex_platform_name(void)
{
    return "posix";
}

rex_result rex_platform_self_path(char *path, rex_size capacity, rex_error *err)
{
    if (path == NULL || capacity == 0U) {
        rex_error_set(err, REX_ERR_INVALID, "invalid self path buffer");
        return REX_ERR_INVALID;
    }
#if defined(REX_PLATFORM_LINUX)
    {
        ssize_t length = readlink("/proc/self/exe", path, capacity - 1U);
        if (length > 0 && (rex_size)length < capacity) {
            path[length] = '\0';
            return REX_OK;
        }
    }
#endif
    rex_error_set(err, REX_ERR_UNSUPPORTED, "cannot resolve the executable path");
    return REX_ERR_UNSUPPORTED;
}
