#ifndef REX_NATIVE_OS2_INTERNAL_H
#define REX_NATIVE_OS2_INTERNAL_H

#define INCL_DOS
#define INCL_DOSERRORS
#include <os2.h>

#include "rex/rex_log.h"

#define REX_OS2_NO_HANDLE ((HFILE)0xFFFFFFFFUL)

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
void rex_os2_set_inheritable(HFILE handle, rex_bool inheritable);
/* Consumes and clears the caller's handle, including after a close error. */
void rex_os2_close_handle(HFILE *handle);

#endif
