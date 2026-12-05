#define _POSIX_C_SOURCE 200112L

#include "rex/rex_mutex.h"
#include "rex/rex_log.h"

#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <sys/time.h>
#include <time.h>

struct rex_mutex {
    pthread_mutex_t value;
};

struct rex_condition {
    pthread_cond_t value;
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
    int rc;

    if (mutex == NULL)
        return;
    rc = pthread_mutex_destroy(&mutex->value);
    if (rc != 0) {
        rex_log_line log;

        rex_log_begin(&log, REX_LOG_WARN, "mutex", "destroy failed");
        rex_log_int(&log, "code", rc);
        rex_log_flush(&log);
    }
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
    if (pthread_cond_init(&condition->value, NULL) != 0) {
        free(condition);
        rex_error_set(err, REX_ERR_IO, "condition initialization failed");
        return REX_ERR_IO;
    }
    *out = condition;
    return REX_OK;
}

void rex_condition_destroy(rex_condition *condition)
{
    int rc;

    if (condition == NULL)
        return;
    rc = pthread_cond_destroy(&condition->value);
    if (rc != 0) {
        rex_log_line log;

        rex_log_begin(&log, REX_LOG_WARN, "condition", "destroy failed");
        rex_log_int(&log, "code", rc);
        rex_log_flush(&log);
    }
    free(condition);
}

rex_result rex_condition_wait(rex_condition *condition, rex_mutex *locked_mutex, rex_u32 timeout_ms)
{
    struct timeval now;
    struct timespec deadline;
    int rc;

    if (condition == NULL || locked_mutex == NULL)
        return REX_ERR_INVALID;
    if (gettimeofday(&now, NULL) != 0)
        return REX_ERR_IO;
    deadline.tv_sec = now.tv_sec + (time_t)(timeout_ms / 1000U);
    deadline.tv_nsec = (long)now.tv_usec * 1000L + (long)(timeout_ms % 1000U) * 1000000L;
    if (deadline.tv_nsec >= 1000000000L) {
        ++deadline.tv_sec;
        deadline.tv_nsec -= 1000000000L;
    }
    do {
        rc = pthread_cond_timedwait(&condition->value, &locked_mutex->value, &deadline);
    } while (rc == EINTR);
    if (rc == 0)
        return REX_OK;
    return rc == ETIMEDOUT ? REX_ERR_TIMEOUT : REX_ERR_IO;
}

rex_result rex_condition_signal(rex_condition *condition)
{
    if (condition == NULL)
        return REX_ERR_INVALID;
    return pthread_cond_signal(&condition->value) == 0 ? REX_OK : REX_ERR_IO;
}
