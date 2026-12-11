#include "rex/rex_time_raw.h"
#include "native_os2_internal.h"

rex_time rex_time_now(void)
{
    static rex_u32 last_raw;
    static rex_u64 epoch_ms;
    ULONG raw;
    rex_time now;
    APIRET rc;

    raw = 0U;
    rc = DosQuerySysInfo(QSV_MS_COUNT, QSV_MS_COUNT, &raw, (ULONG)sizeof(raw));
    if (rc != NO_ERROR)
        rex_os2_log_failure(__FILE__, __LINE__, "DosQuerySysInfo", rc, 0UL);
    DosEnterCritSec();
    /* QSV_MS_COUNT is a 32-bit boot millisecond counter that wraps about
       every 49.7 days. Extend it so deadlines keep increasing. */
    now = rex_time_extend_u32((rex_u32)raw, &last_raw, &epoch_ms);
    DosExitCritSec();
    return now;
}
