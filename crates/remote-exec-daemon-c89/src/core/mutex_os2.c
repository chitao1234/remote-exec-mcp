#include "rex/rex_mutex.h"
#include "rex/rex_log.h"
#include "rex/rex_time.h"

#include <stdlib.h>

#define INCL_DOS
#define INCL_DOSERRORS
#include <os2.h>

struct rex_mutex {
    HMTX value;
};

struct rex_condition {
    HEV value;
};

#if defined(REX_OS2_TEST)
static int mutex_test_fail_api;

void rex_os2_mutex_test_fail_api(int which)
{
    mutex_test_fail_api = which;
}
#endif

rex_result rex_mutex_init(rex_mutex **out, rex_error *err)
{
    rex_mutex *mutex;
    APIRET rc;

    if (out == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid mutex output");
        return REX_ERR_INVALID;
    }
    *out = NULL;
    mutex = (rex_mutex *)calloc(1U, sizeof(*mutex));
    if (mutex == NULL) {
        rex_error_set(err, REX_ERR_NOMEM, "mutex allocation failed");
        return REX_ERR_NOMEM;
    }
    rc = DosCreateMutexSem(NULL, &mutex->value, 0UL, FALSE);
#if defined(REX_OS2_TEST)
    if (mutex_test_fail_api == REX_OS2_MUTEX_TEST_FAIL_MUTEX_CREATE)
        rc = ERROR_NOT_ENOUGH_MEMORY;
#endif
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
    APIRET rc;

    if (mutex == NULL)
        return;
    rc = DosCloseMutexSem(mutex->value);
    if (rc != NO_ERROR) {
        rex_log_line log;

        rex_log_begin(&log, REX_LOG_WARN, "mutex", "destroy failed");
        rex_log_apiret(&log, (unsigned long)rc);
        rex_log_flush(&log);
    }
    free(mutex);
}

rex_result rex_mutex_lock(rex_mutex *mutex)
{
    APIRET rc;

    if (mutex == NULL)
        return REX_ERR_INVALID;
    do {
        rc = DosRequestMutexSem(mutex->value, SEM_INDEFINITE_WAIT);
    } while (rc == ERROR_INTERRUPT);
    return (rc == NO_ERROR) ? REX_OK : REX_ERR_IO;
}

rex_result rex_mutex_unlock(rex_mutex *mutex)
{
    APIRET rc;

    if (mutex == NULL)
        return REX_ERR_INVALID;
    rc = DosReleaseMutexSem(mutex->value);
    return (rc == NO_ERROR) ? REX_OK : REX_ERR_IO;
}

rex_result rex_condition_init(rex_condition **out, rex_error *err)
{
    rex_condition *condition;
    APIRET rc;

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
    rc = DosCreateEventSem(NULL, &condition->value, 0UL, FALSE);
#if defined(REX_OS2_TEST)
    if (mutex_test_fail_api == REX_OS2_MUTEX_TEST_FAIL_EVENT_CREATE)
        rc = ERROR_NOT_ENOUGH_MEMORY;
#endif
    if (rc != NO_ERROR) {
        free(condition);
        rex_error_set(err, REX_ERR_IO, "condition initialization failed");
        return REX_ERR_IO;
    }
    *out = condition;
    return REX_OK;
}

void rex_condition_destroy(rex_condition *condition)
{
    APIRET rc;

    if (condition == NULL)
        return;
    rc = DosCloseEventSem(condition->value);
    if (rc != NO_ERROR) {
        rex_log_line log;

        rex_log_begin(&log, REX_LOG_WARN, "condition", "destroy failed");
        rex_log_apiret(&log, (unsigned long)rc);
        rex_log_flush(&log);
    }
    free(condition);
}

rex_result rex_condition_wait(rex_condition *condition, rex_mutex *locked_mutex, rex_u32 timeout_ms)
{
    APIRET rc;
    ULONG posted = 0U;
    ULONG remaining = (ULONG)timeout_ms;
    rex_time started;
    rex_bool timed;

    if (condition == NULL || locked_mutex == NULL)
        return REX_ERR_INVALID;
    /* Reset while still owning the predicate mutex. The publisher uses that
       mutex too, so a signal after unlock remains posted until this wait. */
    do {
        rc = DosResetEventSem(condition->value, &posted);
    } while (rc == ERROR_INTERRUPT);
    if (rc != NO_ERROR && rc != ERROR_ALREADY_RESET)
        return REX_ERR_IO;
    if (rex_mutex_unlock(locked_mutex) != REX_OK)
        return REX_ERR_IO;
    started = rex_time_now();
    timed = timeout_ms != 0U;
    for (;;) {
        rc = DosWaitEventSem(condition->value, remaining);
        if (rc != ERROR_INTERRUPT)
            break;
        if (timed) {
            rex_u64 elapsed = rex_duration_value(rex_time_since(started, rex_time_now()));

            if (elapsed >= (rex_u64)timeout_ms) {
                rc = ERROR_TIMEOUT;
                break;
            }
            remaining = (ULONG)((rex_u64)timeout_ms - elapsed);
        }
    }
    if (rex_mutex_lock(locked_mutex) != REX_OK)
        return REX_ERR_IO;
    if (rc == NO_ERROR)
        return REX_OK;
    return rc == ERROR_TIMEOUT ? REX_ERR_TIMEOUT : REX_ERR_IO;
}

rex_result rex_condition_signal(rex_condition *condition)
{
    APIRET rc;

    if (condition == NULL)
        return REX_ERR_INVALID;
    do {
        rc = DosPostEventSem(condition->value);
    } while (rc == ERROR_INTERRUPT);
    return rc == NO_ERROR || rc == ERROR_ALREADY_POSTED ? REX_OK : REX_ERR_IO;
}
