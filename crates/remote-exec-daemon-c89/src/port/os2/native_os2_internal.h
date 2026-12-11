#ifndef REX_NATIVE_OS2_INTERNAL_H
#define REX_NATIVE_OS2_INTERNAL_H

#define INCL_DOS
#define INCL_DOSERRORS
#include <os2.h>

#include "rex/rex_log.h"

#define REX_OS2_NO_HANDLE ((HFILE)0xFFFFFFFFUL)
/* Shared scheduling constants for the OS/2 workers and event loop. */
#define REX_OS2_WAIT_SLICE 100U
#define REX_OS2_THREAD_STACK (64U * 1024U)

/* Native leaf operations shared by the daemon and helper. These functions
   retain no state and never access process, worker or waiter records. */
void rex_os2_log_failure(
    const char *file,
    int line,
    const char *api,
    APIRET rc,
    unsigned long value
);
void rex_os2_kill_process_tree(PID pid);
void rex_os2_wait_thread(TID *tid);
TID rex_os2_current_tid(void);
APIRET rex_os2_lock_mutex(HMTX mutex);
void rex_os2_release_mutex(HMTX mutex);
void rex_os2_post_event(HEV event);
void rex_os2_close_mutex(HMTX mutex);
void rex_os2_close_event(HEV event);
void rex_os2_format_error(char *out, rex_size capacity, const char *prefix, unsigned long code);
rex_result rex_os2_set_inheritable(HFILE handle, rex_bool inheritable, rex_error *err);
#if defined(REX_OS2_TEST)
void rex_os2_native_test_fail_api(int which);
int rex_os2_test_fail_api_value(void);
#endif
/* Consumes and clears the caller's handle, including after a close error. */
void rex_os2_close_handle(HFILE *handle);

#endif
