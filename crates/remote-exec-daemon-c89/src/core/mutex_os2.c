#include "rex/rex_mutex.h"

#include <stdlib.h>

#define INCL_DOS
#define INCL_DOSERRORS
#include <os2.h>

struct rex_mutex {
    HMTX value;
};

rex_result rex_mutex_init(rex_mutex **out, rex_error *err)
{
    rex_mutex *mutex;
    APIRET rc;

    if (out == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid mutex output");
        return REX_ERR_INVALID;
    }
    mutex = (rex_mutex *)calloc(1U, sizeof(*mutex));
    if (mutex == NULL) {
        rex_error_set(err, REX_ERR_NOMEM, "mutex allocation failed");
        return REX_ERR_NOMEM;
    }
    rc = DosCreateMutexSem(NULL, &mutex->value, 0UL, FALSE);
    if (rc != NO_ERROR) {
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
    DosCloseMutexSem(mutex->value);
    free(mutex);
}

void rex_mutex_lock(rex_mutex *mutex)
{
    if (mutex != NULL)
        (void)DosRequestMutexSem(mutex->value, SEM_INDEFINITE_WAIT);
}

void rex_mutex_unlock(rex_mutex *mutex)
{
    if (mutex != NULL)
        (void)DosReleaseMutexSem(mutex->value);
}
