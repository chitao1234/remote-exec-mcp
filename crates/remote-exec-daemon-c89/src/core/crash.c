#include "rex/rex_types.h"

#if defined(__WATCOMC__)

#include <fcntl.h>
#include <io.h>
#include <process.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define INCL_DOS
#define INCL_DOSERRORS
#define INCL_DOSFILEMGR
#define INCL_DOSMEMMGR
#define INCL_DOSMODULEMGR
#define INCL_DOSEXCEPTIONS
#include <os2.h>

#include "rex/rex_crash.h"

#define CRASH_WORKER_STACK 65536U
#define CRASH_MEM_LIMIT (8U * 1024U * 1024U)

static int crash_file = -1;
static int crash_mem_file = -1;
static int crash_file_tried;
static volatile int crash_busy;
static volatile int crash_write_failed;
static ULONG crash_pid;
static char crash_mem_path[CCHMAXPATH];

static HEV crash_event;
static int crash_thread_ready;
static volatile int crash_pending;
static PEXCEPTIONREPORTRECORD crash_report;
static PCONTEXTRECORD crash_context;

static void crash_write(const char *text, ULONG length)
{
    int written;

    if (crash_file < 0 || text == NULL || length == 0U) {
        crash_write_failed = 1;
        return;
    }
    written = (int)write(crash_file, text, (int)length);
    if (written != (int)length)
        crash_write_failed = 1;
}

static void crash_put(const char *text)
{
    if (text != NULL)
        crash_write(text, (ULONG)strlen(text));
}

static void crash_hex(ULONG value, int digits)
{
    char text[9];
    int index;

    if (digits > 8)
        digits = 8;
    for (index = 0; index < digits; ++index) {
        ULONG nibble = (value >> ((digits - 1 - index) * 4)) & 0xFU;
        text[index] = (char)((nibble < 10U) ? ('0' + nibble)
                                            : ('A' + nibble - 10U));
    }
    text[digits] = '\0';
    crash_write(text, (ULONG)digits);
}

static void crash_module(const char *label, ULONG address)
{
    HMODULE module = 0U;
    ULONG object = 0U;
    ULONG offset = 0U;
    char name[CCHMAXPATH];
    APIRET rc;

    name[0] = '\0';
    crash_put(label);
    rc = DosQueryModFromEIP(
        &module,
        &object,
        (ULONG)sizeof(name),
        name,
        &offset,
        address
    );
    if (rc == NO_ERROR) {
        crash_put(" module=");
        crash_put(name);
        crash_put(" object=");
        crash_hex(object, 4);
        crash_put(" offset=");
        crash_hex(offset, 8);
    } else {
        crash_put(" module=<none> rc=");
        crash_hex((ULONG)rc, 8);
    }
    crash_put("\n");
}

static void crash_open(void)
{
    char path[CCHMAXPATH];
    const char *temp;
    PTIB tib;
    PPIB pib;

    if (crash_file_tried)
        return;
    crash_file_tried = 1;
    temp = getenv("TMP");
    if (temp == NULL || temp[0] == '\0')
        temp = getenv("TEMP");
    if (temp == NULL || temp[0] == '\0')
        temp = "C:\\";
    if (DosGetInfoBlocks(&tib, &pib) != NO_ERROR)
        return;
    crash_pid = pib->pib_ulpid;
    snprintf(
        path,
        sizeof(path),
        "%s\\C89CR%04lX.LOG",
        temp,
        (unsigned long)(crash_pid & 0xFFFFU)
    );
    snprintf(
        crash_mem_path,
        sizeof(crash_mem_path),
        "%s\\C89MEM%04lX.BIN",
        temp,
        (unsigned long)(crash_pid & 0xFFFFU)
    );
    crash_file = open(
        path,
        O_CREAT | O_WRONLY | O_TRUNC | O_BINARY,
        0666
    );
    crash_mem_file = open(
        crash_mem_path,
        O_CREAT | O_WRONLY | O_TRUNC | O_BINARY,
        0666
    );
}

static void crash_stack(PCONTEXTRECORD context)
{
    ULONG frame;
    unsigned depth;

    crash_put("stack:\n");
    if (context == NULL)
        return;
    frame = context->ctx_RegEbp;
    for (depth = 0U; depth < 24U; ++depth) {
        ULONG previous;
        ULONG return_address;

        if (frame == 0U || (frame & 3U) != 0U)
            break;
        if (frame < context->ctx_RegEsp
            || frame - context->ctx_RegEsp > 0x10000U)
            break;
        previous = *(const ULONG *)(frame);
        return_address = *(const ULONG *)(frame + 4U);
        crash_put("  #");
        crash_hex(depth, 2);
        crash_put(" ret=");
        crash_hex(return_address, 8);
        crash_module("", return_address);
        if (previous <= frame || previous - frame > 0x10000U)
            break;
        frame = previous;
    }
}

/* Runs on a healthy thread stack, so both the query and the writes are
   safe even when the faulting thread has exhausted its own stack. */
static void crash_dump_memory(
    PEXCEPTIONREPORTRECORD report,
    PCONTEXTRECORD context
)
{
    ULONG guard;
    ULONG size = 0U;
    ULONG flags = 0U;
    APIRET rc;
    const char *start;
    ULONG written = 0U;

    if (report == NULL || context == NULL)
        return;
    if (report->ExceptionNum != XCPT_GUARD_PAGE_VIOLATION)
        return;
    guard = report->ExceptionInfo[1];
    if ((guard & 0xFFFU) != 0U)
        return;
    if (context->ctx_RegEsp <= guard
        || context->ctx_RegEsp - guard > 0x10000U)
        return;
    start = (const char *)(guard + 0x1000U);
    rc = DosQueryMem((PVOID)start, &size, &flags);
    if (rc != NO_ERROR || (flags & PAG_COMMIT) == 0U || size == 0U)
        size = 64U * 1024U;
    if (size > CRASH_MEM_LIMIT)
        size = CRASH_MEM_LIMIT;
    crash_put("memory query rc=");
    crash_hex(rc, 8);
    crash_put(" flags=");
    crash_hex(flags, 8);
    crash_put(" size=");
    crash_hex(size, 8);
    crash_put("\n");
    if (crash_mem_file < 0)
        return;
    while (written < size) {
        ULONG chunk = size - written;
        int rc_write;
        if (chunk > 65536U)
            chunk = 65536U;
        rc_write = write(
            crash_mem_file,
            start + written,
            (int)chunk
        );
        if (rc_write <= 0)
            break;
        written += (ULONG)rc_write;
    }
    crash_put("memory dumped bytes=");
    crash_hex(written, 8);
    crash_put(" path=");
    crash_put(crash_mem_path);
    crash_put("\n");
}

static void crash_report_write_failure(void)
{
    static const char message[] = "c89: crash log write failed\n";

    if (crash_write_failed)
        write(2, message, (int)(sizeof(message) - 1U));
}

static void crash_write_all(
    PEXCEPTIONREPORTRECORD report,
    PCONTEXTRECORD context
)
{
    unsigned index;

    crash_put("\n--- c89 exception ---\n");
    if (report != NULL) {
        crash_put("num=");
        crash_hex(report->ExceptionNum, 8);
        crash_put(" address=");
        crash_hex((ULONG)report->ExceptionAddress, 8);
        crash_module(" fault", (ULONG)report->ExceptionAddress);
        crash_put("params=");
        crash_hex(report->cParameters, 8);
        for (index = 0U;
             index < report->cParameters && index < EXCEPTION_MAXIMUM_PARAMETERS;
             ++index) {
            crash_put(" p");
            crash_hex(index, 1);
            crash_put("=");
            crash_hex(report->ExceptionInfo[index], 8);
            if (index == 1U)
                crash_module(" target", report->ExceptionInfo[index]);
        }
        crash_put("\n");
    }
    if (context != NULL) {
        crash_put("eip=");
        crash_hex(context->ctx_RegEip, 8);
        crash_put(" esp=");
        crash_hex(context->ctx_RegEsp, 8);
        crash_put(" ebp=");
        crash_hex(context->ctx_RegEbp, 8);
        crash_put(" eflags=");
        crash_hex(context->ctx_EFlags, 8);
        crash_put(" cs=");
        crash_hex(context->ctx_SegCs, 4);
        crash_put(" ss=");
        crash_hex(context->ctx_SegSs, 4);
        crash_put("\n");
        crash_put("eax=");
        crash_hex(context->ctx_RegEax, 8);
        crash_put(" ebx=");
        crash_hex(context->ctx_RegEbx, 8);
        crash_put(" ecx=");
        crash_hex(context->ctx_RegEcx, 8);
        crash_put(" edx=");
        crash_hex(context->ctx_RegEdx, 8);
        crash_put(" esi=");
        crash_hex(context->ctx_RegEsi, 8);
        crash_put(" edi=");
        crash_hex(context->ctx_RegEdi, 8);
        crash_put("\n");
    }
    crash_stack(context);
    crash_dump_memory(report, context);
    crash_put("--- end ---\n");
}

static void crash_worker(void *argument)
{
    ULONG count = 0U;

    REX_UNUSED(argument);
    for (;;) {
        if (DosWaitEventSem(crash_event, SEM_INDEFINITE_WAIT) != NO_ERROR)
            break;
        DosResetEventSem(crash_event, &count);
        if (!crash_pending)
            continue;
        crash_write_all(crash_report, crash_context);
        crash_report_write_failure();
        (void)DosKillProcess(DKP_PROCESS, crash_pid);
        DosExit(EXIT_PROCESS, 1);
    }
    _endthread();
}

static int crash_is_fatal(ULONG number)
{
    /* A guard page fault can be normal OS/2 stack growth. Leave it to the
       system rather than parking the thread before its stack can grow. */
    switch (number) {
    case XCPT_ACCESS_VIOLATION:
    case XCPT_ILLEGAL_INSTRUCTION:
    case XCPT_INTEGER_DIVIDE_BY_ZERO:
    case XCPT_INTEGER_OVERFLOW:
    case XCPT_PRIVILEGED_INSTRUCTION:
    case XCPT_DATATYPE_MISALIGNMENT:
    case XCPT_UNABLE_TO_GROW_STACK:
        return 1;
    default:
        return 0;
    }
}

static ULONG APIENTRY crash_handler(
    PEXCEPTIONREPORTRECORD report,
    PEXCEPTIONREGISTRATIONRECORD registration,
    PCONTEXTRECORD context,
    PVOID dispatch
)
{
    REX_UNUSED(registration);
    REX_UNUSED(dispatch);
    if (report == NULL || !crash_is_fatal(report->ExceptionNum))
        return XCPT_CONTINUE_SEARCH;
    if (crash_busy)
        return XCPT_CONTINUE_SEARCH;
    crash_busy = 1;
    /* Record the original fault before handing off.  The worker needs a
       healthy stack; this short record still fits on the faulting one. */
    crash_put("\n--- c89 exception (handler) ---\n");
    crash_put("num=");
    crash_hex(report->ExceptionNum, 8);
    crash_put(" addr=");
    crash_hex((ULONG)report->ExceptionAddress, 8);
    if (context != NULL) {
        crash_put(" eip=");
        crash_hex(context->ctx_RegEip, 8);
        crash_put(" esp=");
        crash_hex(context->ctx_RegEsp, 8);
        crash_put(" ebp=");
        crash_hex(context->ctx_RegEbp, 8);
    }
    crash_put("\n");
    crash_report = report;
    crash_context = context;
    crash_pending = 1;
    if (crash_thread_ready
        && DosPostEventSem(crash_event) == NO_ERROR) {
        /* Never return to the dispatcher: the worker dumps and exits the
           process from a healthy stack, so no system popup is shown. */
        for (;;)
            DosSleep(1000U);
    }
    crash_write_all(report, context);
    crash_report_write_failure();
    (void)DosKillProcess(DKP_PROCESS, crash_pid);
    DosExit(EXIT_PROCESS, 1);
    return XCPT_CONTINUE_SEARCH;
}

void rex_crash_install(EXCEPTIONREGISTRATIONRECORD *record)
{
    if (record == NULL)
        return;
    crash_open();
    if (!crash_thread_ready && crash_event == 0U) {
        if (DosCreateEventSem(NULL, &crash_event, 0UL, FALSE) != NO_ERROR) {
            crash_event = 0U;
        } else if (_beginthread(
                       crash_worker,
                       NULL,
                       CRASH_WORKER_STACK,
                       NULL
                   )
                   == -1) {
            DosCloseEventSem(crash_event);
            crash_event = 0U;
        } else {
            crash_thread_ready = 1;
        }
    }
    record->prev_structure = NULL;
    record->ExceptionHandler = crash_handler;
    {
        APIRET rc = DosSetExceptionHandler(record);
        if (rc != NO_ERROR) {
            fprintf(
                stderr,
                "c89: cannot install exception handler rc=%lu\n",
                (unsigned long)rc
            );
        }
    }
}

#else

#include "rex/rex_crash.h"
#include "rex/rex_types.h"

void rex_crash_install(void *record)
{
    REX_UNUSED(record);
}

#endif
