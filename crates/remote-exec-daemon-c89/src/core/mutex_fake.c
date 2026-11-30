#include "rex/rex_mutex.h"

#include <stdlib.h>

struct rex_mutex {
    int unused;
};

struct rex_condition {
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

rex_result rex_condition_init(rex_condition **out, rex_error *err)
{
    rex_condition *condition;

    if (out == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid condition output");
        return REX_ERR_INVALID;
    }
    *out = NULL;
    condition = (rex_condition *)calloc(1U, sizeof(*condition));
    if (condition == NULL) {
        rex_error_set(err, REX_ERR_NOMEM, "condition allocation failed");
        return REX_ERR_NOMEM;
    }
    *out = condition;
    return REX_OK;
}

void rex_condition_destroy(rex_condition *condition)
{
    free(condition);
}

rex_result rex_condition_wait(rex_condition *condition, rex_mutex *locked_mutex,
    rex_u32 timeout_ms)
{
    REX_UNUSED(timeout_ms);
    if (condition == NULL || locked_mutex == NULL)
        return REX_ERR_INVALID;
    return REX_ERR_TIMEOUT;
}

rex_result rex_condition_signal(rex_condition *condition)
{
    return condition != NULL ? REX_OK : REX_ERR_INVALID;
}
