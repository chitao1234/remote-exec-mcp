#include "native_os2_internal.h"
#include "helper_os2_internal.h"
#include "rex/rex_text.h"

#include <stdio.h>
#include <string.h>

static int os2_expected_failure(const char *api, APIRET rc)
{
    if (strcmp(api, "DosWaitThread") == 0 && rc == ERROR_INVALID_THREADID)
        return 1;
    if (strcmp(api, "DosKillProcess") == 0 && rc == ERROR_SIGNAL_PENDING)
        return 1;
    return 0;
}

void rex_os2_log_failure(
    const char *file,
    int line,
    const char *api,
    APIRET rc,
    unsigned long value
)
{
    rex_log_line log;

    if (os2_expected_failure(api, rc))
        return;
    rex_log_begin(&log, REX_LOG_WARN, "os2", "operation failed");
    rex_log_str(&log, "api", api);
    rex_log_apiret(&log, (unsigned long)rc);
    rex_log_uint(&log, "value", value);
    rex_log_str(&log, "file", file);
    rex_log_int(&log, "source_line", line);
    rex_log_flush(&log);
}

void rex_os2_kill_process_tree(PID pid)
{
    APIRET rc = DosKillProcess(DKP_PROCESSTREE, pid);

    if (rc != NO_ERROR)
        rex_os2_log_failure(__FILE__, __LINE__, "DosKillProcess", rc, (unsigned long)pid);
}

void rex_os2_wait_thread(TID *tid)
{
    APIRET rc = DosWaitThread(tid, DCWW_WAIT);

    if (rc != NO_ERROR)
        rex_os2_log_failure(__FILE__, __LINE__, "DosWaitThread", rc, (unsigned long)*tid);
}

TID rex_os2_current_tid(void)
{
    PTIB tib;
    PPIB pib;

    if (DosGetInfoBlocks(&tib, &pib) != NO_ERROR)
        return (TID)0;
    return (TID)tib->tib_ptib2->tib2_ultid;
}

APIRET rex_os2_lock_mutex(HMTX mutex)
{
    APIRET rc;

    do {
        rc = DosRequestMutexSem(mutex, SEM_INDEFINITE_WAIT);
    } while (rc == ERROR_INTERRUPT);
    return rc;
}

void rex_os2_release_mutex(HMTX mutex)
{
    APIRET rc = DosReleaseMutexSem(mutex);

    if (rc != NO_ERROR)
        rex_os2_log_failure(__FILE__, __LINE__, "DosReleaseMutexSem", rc, (unsigned long)mutex);
}

void rex_os2_post_event(HEV event)
{
    APIRET rc = DosPostEventSem(event);

    if (rc != NO_ERROR && rc != ERROR_ALREADY_POSTED)
        rex_os2_log_failure(__FILE__, __LINE__, "DosPostEventSem", rc, (unsigned long)event);
}

void rex_os2_close_mutex(HMTX mutex)
{
    APIRET rc = DosCloseMutexSem(mutex);

    if (rc != NO_ERROR)
        rex_os2_log_failure(__FILE__, __LINE__, "DosCloseMutexSem", rc, (unsigned long)mutex);
}

void rex_os2_close_event(HEV event)
{
    APIRET rc = DosCloseEventSem(event);

    if (rc != NO_ERROR)
        rex_os2_log_failure(__FILE__, __LINE__, "DosCloseEventSem", rc, (unsigned long)event);
}

void rex_os2_format_error(char *out, rex_size capacity, const char *prefix, unsigned long code)
{
    rex_text text;

    rex_text_init(&text, out, capacity);
    if (!rex_text_append(&text, prefix) || !rex_text_append_ulong(&text, code)
        || !rex_text_append(&text, ")"))
        out[0] = '\0';
}

#if defined(REX_OS2_TEST)
#include "rex/rex_spawn.h"
static int native_test_fail_api;
static int shared_test_fail_api;

void rex_os2_native_test_fail_api(int which)
{
    native_test_fail_api = which;
}

void rex_os2_test_fail_api(int which)
{
    shared_test_fail_api = which;
    rex_os2_helper_test_fail_api(which);
    rex_os2_native_test_fail_api(which);
}

int rex_os2_test_fail_api_value(void)
{
    return shared_test_fail_api;
}
#endif

rex_result rex_os2_set_inheritable(HFILE handle, rex_bool inheritable, rex_error *err)
{
    ULONG state = 0U;
    APIRET rc;
    char message[128];
    rex_text text;

    rc = DosQueryFHState(handle, &state);
    if (rc == NO_ERROR) {
        if (inheritable)
            state &= ~OPEN_FLAGS_NOINHERIT;
        else
            state |= OPEN_FLAGS_NOINHERIT;
        state &= (ULONG)(OPEN_FLAGS_WRITE_THROUGH | OPEN_FLAGS_FAIL_ON_ERROR | OPEN_FLAGS_NO_CACHE
                         | OPEN_FLAGS_NOINHERIT);
#if defined(REX_OS2_TEST)
        if (native_test_fail_api == REX_OS2_TEST_FAIL_HANDLE_STATE)
            rc = ERROR_INVALID_HANDLE;
        else
#endif
            rc = DosSetFHState(handle, state);
    }
    if (rc == NO_ERROR)
        return REX_OK;
    rex_text_init(&text, message, sizeof(message));
    (void)rex_text_append(&text, "cannot set OS/2 handle inheritance (error ");
    (void)rex_text_append_ulong(&text, (unsigned long)rc);
    (void)rex_text_append(&text, ")");
    rex_error_set(err, REX_ERR_IO, message);
    return REX_ERR_IO;
}

void rex_os2_close_handle(HFILE *handle)
{
    if (*handle != REX_OS2_NO_HANDLE) {
        APIRET rc = DosClose(*handle);
        if (rc != NO_ERROR)
            rex_os2_log_failure(__FILE__, __LINE__, "DosClose", rc, (unsigned long)*handle);
        *handle = REX_OS2_NO_HANDLE;
    }
}
