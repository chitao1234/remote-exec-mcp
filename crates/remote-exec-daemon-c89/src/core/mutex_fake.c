#include "rex/rex_mutex.h"

#include <stdlib.h>

struct rex_mutex {
    int unused;
};

rex_result rex_mutex_init(rex_mutex **out, rex_error *err)
{
    rex_mutex *mutex;

    if (out == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid mutex output");
        return REX_ERR_INVALID;
    }
    mutex = (rex_mutex *)calloc(1U, sizeof(*mutex));
    if (mutex == NULL) {
        rex_error_set(err, REX_ERR_NOMEM, "mutex allocation failed");
        return REX_ERR_NOMEM;
    }
    *out = mutex;
    return REX_OK;
}

void rex_mutex_destroy(rex_mutex *mutex)
{
    free(mutex);
}

rex_result rex_mutex_lock(rex_mutex *mutex)
{
    REX_UNUSED(mutex);
    return REX_OK;
}

rex_result rex_mutex_unlock(rex_mutex *mutex)
{
    REX_UNUSED(mutex);
    return REX_OK;
}
