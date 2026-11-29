#ifndef REX_CRASH_H
#define REX_CRASH_H

#include "rex/rex_platform.h"

#if defined(REX_PLATFORM_OS2)
#define INCL_DOSEXCEPTIONS
#include <os2.h>
/* Installs a per-thread exception handler that writes the faulting module
   and object offset to %TMP%\C89CR<pid>.LOG before the system popup.
   The registration record must remain on the registering thread's stack.
   Unregister it with DosUnsetExceptionHandler before its scope returns. */
void rex_crash_install(EXCEPTIONREGISTRATIONRECORD *record);
#else
void rex_crash_install(void *record);
#endif

#endif
