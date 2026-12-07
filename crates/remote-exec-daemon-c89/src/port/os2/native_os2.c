#include "native_os2_internal.h"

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

static void set_handle_state(HFILE handle, ULONG extra, ULONG clear)
{
    ULONG state = 0U;
    APIRET rc;

    if (handle == REX_OS2_NO_HANDLE)
        return;
    rc = DosQueryFHState(handle, &state);
    if (rc == NO_ERROR) {
        state = (state | extra) & ~clear;
        state &= (ULONG)(OPEN_FLAGS_WRITE_THROUGH | OPEN_FLAGS_FAIL_ON_ERROR | OPEN_FLAGS_NO_CACHE
                         | OPEN_FLAGS_NOINHERIT);
        rc = DosSetFHState(handle, state);
        if (rc != NO_ERROR)
            rex_os2_log_failure(__FILE__, __LINE__, "DosSetFHState", rc, (unsigned long)handle);
    } else {
        rex_os2_log_failure(__FILE__, __LINE__, "DosQueryFHState", rc, (unsigned long)handle);
        if (extra != 0UL) {
            rc = DosSetFHState(handle, extra);
            if (rc != NO_ERROR)
                rex_os2_log_failure(__FILE__, __LINE__, "DosSetFHState", rc, (unsigned long)handle);
        }
    }
}

void rex_os2_set_inheritable(HFILE handle, rex_bool inheritable)
{
    set_handle_state(
        handle,
        inheritable ? 0UL : OPEN_FLAGS_NOINHERIT,
        inheritable ? OPEN_FLAGS_NOINHERIT : 0UL
    );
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
