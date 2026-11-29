#define _POSIX_C_SOURCE 200112L

#include "rex/rex_mutex.h"

#include <pthread.h>
#include <stdlib.h>

struct rex_mutex {
    pthread_mutex_t value;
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
    if (pthread_mutex_init(&mutex->value, NULL) != 0) {
        free(mutex);
        rex_error_set(err, REX_ERR_IO, "mutex initialization failed");
        return REX_ERR_IO;
    }
    *out = mutex;
    return REX_OK;
}

void rex_mutex_destroy(rex_mutex *mutex)
{
    if (mutex == NULL)
        return;
    pthread_mutex_destroy(&mutex->value);
    free(mutex);
}

rex_result rex_mutex_lock(rex_mutex *mutex)
{
    if (mutex == NULL)
        return REX_ERR_INVALID;
    return (pthread_mutex_lock(&mutex->value) == 0) ? REX_OK : REX_ERR_IO;
}

rex_result rex_mutex_unlock(rex_mutex *mutex)
{
    if (mutex == NULL)
        return REX_ERR_INVALID;
    return (pthread_mutex_unlock(&mutex->value) == 0) ? REX_OK : REX_ERR_IO;
}
