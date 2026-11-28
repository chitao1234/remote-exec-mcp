/*
 * OS/2 supervising debugger for the C89 daemon.
 *
 * Starts the target under EXEC_TRACE, connects with DosDebug, stops at the
 * first fatal exception, dumps the exception report, the thread context and
 * every debuggee thread stack, then terminates the debuggee with DBG_C_Term.
 * The system never gets a chance to raise its own exception popup.
 */

#define INCL_DOS
#define INCL_DOSPROCESS
#define INCL_DOSERRORS
#define INCL_DOSEXCEPTIONS
#define INCL_DOSMODULEMGR
#include <os2.h>

#include <fcntl.h>
#include <io.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sup_core.h"

#define SUP_PAGE 4096U
#define SUP_MAX_STACK (64U * 1024U * 1024U)
#define SUP_MAX_THREADS 64U
#define SUP_OBJ_MTE 0x10000000UL

static int log_fd = -1;
static int mem_fd = -1;

static TID sup_tids[SUP_MAX_THREADS];
static unsigned sup_tid_count;

static void sup_text(const char *text)
{
    int written;

    if (log_fd < 0 || text == NULL)
        return;
    written = (int)write(log_fd, text, (int)strlen(text));
    if (written != (int)strlen(text)) {
        static int reported;
        if (!reported) {
            reported = 1;
            fprintf(stderr, "supervisor: log write failed\n");
        }
    }
}

static void sup_hex(ULONG value, int digits)
{
    char text[9];

    sup_hex_text(text, (unsigned long)value, digits);
    sup_text(text);
}

static void sup_kv(const char *name, ULONG value)
{
    sup_text(name);
    sup_hex(value, 8);
}

static void sup_remember_tid(TID tid)
{
    unsigned index;

    if (tid == 0U)
        return;
    for (index = 0U; index < sup_tid_count; ++index) {
        if (sup_tids[index] == tid)
            return;
    }
    if (sup_tid_count < SUP_MAX_THREADS)
        sup_tids[sup_tid_count++] = tid;
}

/* DBG_C_ReadMem only returns a word; the buffer variant is what actually
   copies a range out of the debuggee. */
static int sup_read(const uDB_t *base, ULONG address, void *buffer, ULONG length)
{
    uDB_t cmd = *base;

    if (length == 0U || length > SUP_PAGE)
        return 0;
    cmd.Cmd = DBG_C_ReadMemBuf;
    cmd.Addr = address;
    cmd.Buffer = (ULONG)buffer;
    cmd.Len = length;
    if (DosDebug((PVOID)&cmd) != NO_ERROR)
        return 0;
    return cmd.Cmd == DBG_N_Success;
}

/* Resolve a debuggee address through the debugger, not through the
   supervisor's own module table. */
static void sup_object(const uDB_t *base, const char *label, ULONG address)
{
    uDB_t cmd = *base;

    cmd.Cmd = DBG_C_AddrToObject;
    cmd.Addr = address;
    sup_text(label);
    if (DosDebug((PVOID)&cmd) == NO_ERROR && cmd.Cmd == DBG_N_Success) {
        sup_kv(" object=", cmd.Buffer);
        sup_kv(" size=", cmd.Len);
        sup_kv(" flags=", (ULONG)cmd.Value);
        if (((ULONG)cmd.Value & SUP_OBJ_MTE) != 0U) {
            sup_kv(" mte=", cmd.MTE);
            sup_kv(" offset=", address - cmd.Buffer);
        }
    } else {
        sup_kv(" object=<none> value=", (ULONG)cmd.Value);
    }
    sup_text("\n");
}

/* Write one image page for every page in [start, end).  Pages that the
   debuggee does not have committed are stored as zeroes so offsets in the
   image stay meaningful; gaps are counted and reported. */
static void sup_dump_pages(const uDB_t *base, ULONG start, ULONG end)
{
    static char page[SUP_PAGE];
    ULONG address;
    ULONG bytes = 0U;
    ULONG gaps = 0U;
    ULONG gap_start = 0U;
    int in_gap = 0;

    if (mem_fd < 0 || end <= start || end - start > SUP_MAX_STACK)
        return;
    for (address = start; address < end; address += SUP_PAGE) {
        ULONG chunk = SUP_PAGE;
        int ok;

        if (end - address < chunk)
            chunk = end - address;
        ok = sup_read(base, address, page, chunk);
        if (ok) {
            if (in_gap) {
                sup_kv("  gap ", gap_start);
                sup_kv(" .. ", address);
                sup_text("\n");
                in_gap = 0;
            }
        } else {
            if (!in_gap) {
                gap_start = address;
                in_gap = 1;
            }
            memset(page, 0, sizeof(page));
            gaps++;
        }
        if (write(mem_fd, page, (int)chunk) != (int)chunk)
            break;
        bytes += chunk;
    }
    if (in_gap) {
        sup_kv("  gap ", gap_start);
        sup_kv(" .. ", end);
        sup_text("\n");
    }
    sup_kv("memory_start=", start);
    sup_kv(" memory_end=", start + bytes);
    sup_kv(" memory_bytes=", bytes);
    sup_kv(" gaps=", gaps);
    sup_text("\n");
}

static int sup_thread_regs(const uDB_t *base, TID tid, uDB_t *regs)
{
    *regs = *base;
    regs->Cmd = DBG_C_ReadReg;
    regs->Pid = base->Pid;
    regs->Tid = tid;
    if (DosDebug((PVOID)regs) != NO_ERROR)
        return 0;
    return regs->Cmd == DBG_N_Success;
}

static int sup_thread_bounds(
    const uDB_t *base,
    TID tid,
    uDB_t *regs,
    ULONG *start,
    ULONG *end
)
{
    TIB tib;

    if (!sup_thread_regs(base, tid, regs))
        return 0;
    if (regs->FSBase == 0U)
        return 0;
    memset(&tib, 0, sizeof(tib));
    if (!sup_read(base, regs->FSBase, &tib, (ULONG)sizeof(tib)))
        return 0;
    /* tib_pstack is the low end of the stack object and tib_pstacklimit
       is the high end; the stack grows down toward tib_pstack. */
    if (!sup_stack_range(
            (unsigned long)tib.tib_pstack,
            (unsigned long)tib.tib_pstacklimit,
            (unsigned long)SUP_MAX_STACK,
            start,
            end
        ))
        return 0;
    if (regs->ESP < *start || regs->ESP >= *end)
        return 0;
    return 1;
}

static void sup_dump_thread(
    const uDB_t *base,
    TID tid,
    ULONG *seen,
    unsigned *seen_count,
    int verbose
)
{
    uDB_t regs;
    ULONG start = 0U;
    ULONG end = 0U;
    unsigned index;

    if (!sup_thread_bounds(base, tid, &regs, &start, &end)) {
        if (verbose) {
            sup_kv("thread tid=", (ULONG)tid);
            sup_text(" no stack\n");
        }
        return;
    }
    sup_kv("thread tid=", (ULONG)tid);
    for (index = 0U; index < *seen_count; ++index) {
        if (seen[index] == start) {
            sup_text(" duplicate stack\n");
            return;
        }
    }
    if (*seen_count < SUP_MAX_THREADS)
        seen[(*seen_count)++] = start;
    sup_kv(" fsbase=", regs.FSBase);
    sup_kv(" eip=", regs.EIP);
    sup_kv(" esp=", regs.ESP);
    sup_kv(" ebp=", regs.EBP);
    sup_kv(" stack_low=", start);
    sup_kv(" stack_high=", end);
    sup_text("\n");
    sup_dump_pages(base, start, end);
    sup_kv("esp_offset=", regs.ESP - start);
    if (regs.EBP >= start && regs.EBP < end)
        sup_kv(" ebp_offset=", regs.EBP - start);
    sup_text("\n");
}

static void sup_dump_threads(
    const uDB_t *base,
    PEXCEPTIONREPORTRECORD report
)
{
    ULONG seen[SUP_MAX_THREADS];
    unsigned seen_count = 0U;
    unsigned index;

    sup_dump_thread(base, base->Tid, seen, &seen_count, 1);
    for (index = 0U; index < sup_tid_count; ++index) {
        if (sup_tids[index] != base->Tid)
            sup_dump_thread(base, sup_tids[index], seen, &seen_count, 1);
    }
    /* A thread created right before the fault may not have produced a
       ThreadCreate notification yet; probe the small TID range directly. */
    for (index = 0U; index < SUP_MAX_THREADS; ++index) {
        TID tid = (TID)(index + 1U);
        if (tid != base->Tid)
            sup_dump_thread(base, tid, seen, &seen_count, 0);
    }
    if (seen_count == 0U
        && report != NULL
        && report->ExceptionNum == XCPT_GUARD_PAGE_VIOLATION
        && (report->ExceptionInfo[1] & 0xFFFU) == 0U) {
        ULONG guard = report->ExceptionInfo[1];
        sup_text("stack fallback\n");
        sup_dump_pages(base, guard + SUP_PAGE, guard + SUP_PAGE + 0x10000U);
    }
}

static void sup_dump_context(PCONTEXTRECORD context)
{
    if (context == NULL)
        return;
    sup_kv("eip=", context->ctx_RegEip);
    sup_kv(" esp=", context->ctx_RegEsp);
    sup_kv(" ebp=", context->ctx_RegEbp);
    sup_kv(" eflags=", context->ctx_EFlags);
    sup_kv(" cs=", context->ctx_SegCs);
    sup_kv(" ss=", context->ctx_SegSs);
    sup_text("\n");
    sup_kv("eax=", context->ctx_RegEax);
    sup_kv(" ebx=", context->ctx_RegEbx);
    sup_kv(" ecx=", context->ctx_RegEcx);
    sup_kv(" edx=", context->ctx_RegEdx);
    sup_kv(" esi=", context->ctx_RegEsi);
    sup_kv(" edi=", context->ctx_RegEdi);
    sup_text("\n");
    sup_kv("ds=", context->ctx_SegDs);
    sup_kv(" es=", context->ctx_SegEs);
    sup_kv(" fs=", context->ctx_SegFs);
    sup_kv(" gs=", context->ctx_SegGs);
    sup_text("\n");
}

static void sup_dump_report(PEXCEPTIONREPORTRECORD report)
{
    unsigned index;

    if (report == NULL)
        return;
    sup_kv("num=", report->ExceptionNum);
    sup_kv(" flags=", report->fHandlerFlags);
    sup_kv(" addr=", (ULONG)report->ExceptionAddress);
    sup_kv(" params=", report->cParameters);
    for (index = 0U;
         index < report->cParameters && index < EXCEPTION_MAXIMUM_PARAMETERS;
         ++index) {
        sup_text(" p");
        sup_hex(index, 1);
        sup_text("=");
        sup_hex(report->ExceptionInfo[index], 8);
    }
    sup_text("\n");
}

static ULONG sup_terminate(uDB_t *base)
{
    uDB_t term = *base;

    term.Cmd = DBG_C_Term;
    term.Tid = 0U;
    term.Value = 0U;
    return (ULONG)DosDebug((PVOID)&term);
}

int main(int argc, char **argv)
{
    RESULTCODES codes;
    uDB_t db;
    char args[CCHMAXPATH * 2U];
    char objname[CCHMAXPATH];
    char temp[CCHMAXPATH];
    char path[CCHMAXPATH];
    const char *tmp;
    const char *log_dir = NULL;
    APIRET rc;
    PID pid;
    int first = 1;

    if (argc >= 2 && strcmp(argv[1], "--help") == 0) {
        printf("usage: supervisor [--log-dir <dir>] <program> [args...]\n");
        return 0;
    }
    if (argc >= 2 && strcmp(argv[1], "--log-dir") == 0) {
        if (argc < 4) {
            printf("usage: supervisor [--log-dir <dir>] <program> [args...]\n");
            return 2;
        }
        log_dir = argv[2];
        first = 3;
    }
    if (argc <= first) {
        printf("usage: supervisor [--log-dir <dir>] <program> [args...]\n");
        return 2;
    }
    if (!sup_build_args(args, sizeof(args), argc - first, argv + first)) {
        printf("supervisor: command line too long\n");
        return 2;
    }

    tmp = log_dir;
    if (tmp == NULL || tmp[0] == '\0')
        tmp = getenv("C89DBG_DIR");
    if (tmp == NULL || tmp[0] == '\0')
        tmp = getenv("TMP");
    if (tmp == NULL || tmp[0] == '\0')
        tmp = getenv("TEMP");
    if (tmp == NULL || tmp[0] == '\0')
        tmp = "C:\\";
    if (!sup_join_path(temp, sizeof(temp), tmp, "C89DBG.LOG")
        || !sup_join_path(path, sizeof(path), tmp, "C89DBG.BIN")) {
        printf("supervisor: log path too long\n");
        return 1;
    }
    log_fd = open(temp, O_CREAT | O_WRONLY | O_TRUNC | O_BINARY, 0666);
    mem_fd = open(path, O_CREAT | O_WRONLY | O_TRUNC | O_BINARY, 0666);

    sup_text("supervisor args=");
    sup_text(argv[first]);
    sup_text("\n");
    objname[0] = '\0';
    rc = DosExecPgm(
        objname,
        (LONG)sizeof(objname),
        EXEC_TRACE,
        args,
        NULL,
        &codes,
        argv[first]
    );
    sup_kv("spawn rc=", (ULONG)rc);
    sup_text("\n");
    if (rc != NO_ERROR) {
        printf("supervisor: cannot start %s (rc=%lu)\n",
               argv[first], (unsigned long)rc);
        goto done;
    }
    pid = (PID)codes.codeTerminate;
    sup_kv("pid=", (ULONG)pid);
    sup_kv(" tid=", (ULONG)codes.codeResult);
    sup_text("\n");
    sup_remember_tid((TID)codes.codeResult);

    memset(&db, 0, sizeof(db));
    db.Pid = (ULONG)pid;
    db.Tid = 0U;
    db.Cmd = DBG_C_Connect;
    db.Value = DBG_L_386;
    db.Addr = 1U;
    rc = DosDebug((PVOID)&db);
    sup_kv("connect rc=", (ULONG)rc);
    sup_kv(" cmd=", (ULONG)db.Cmd);
    sup_text("\n");
    if (rc != NO_ERROR || db.Cmd != DBG_N_Success) {
        printf("supervisor: cannot connect (rc=%lu)\n", (unsigned long)rc);
        goto done;
    }

    db.Cmd = DBG_C_Go;
    db.Value = 0U;
    for (;;) {
        rc = DosDebug((PVOID)&db);
        if (rc != NO_ERROR) {
            sup_kv("debug rc=", (ULONG)rc);
            sup_text("\n");
            break;
        }
        sup_remember_tid((TID)db.Tid);
        sup_kv("event=", (ULONG)db.Cmd);
        sup_kv(" pid=", db.Pid);
        sup_kv(" tid=", db.Tid);
        sup_kv(" value=", (ULONG)db.Value);
        sup_text("\n");
        if (db.Cmd == DBG_N_Exception) {
            if (db.Value == 0U) {
                /* pre-first chance: only breakpoint and single step */
                sup_text("pre-first chance\n");
            } else {
                PEXCEPTIONREPORTRECORD report = NULL;
                PCONTEXTRECORD context = NULL;
                EXCEPTIONREPORTRECORD report_copy;
                CONTEXTRECORD context_copy;

                memset(&report_copy, 0, sizeof(report_copy));
                memset(&context_copy, 0, sizeof(context_copy));
                if (db.Buffer != 0U
                    && sup_read(
                           &db,
                           db.Buffer,
                           &report_copy,
                           (ULONG)sizeof(report_copy)
                       )) {
                    report = &report_copy;
                }
                if (db.Len != 0U
                    && sup_read(
                           &db,
                           db.Len,
                           &context_copy,
                           (ULONG)sizeof(context_copy)
                       )) {
                    context = &context_copy;
                }
                if (report != NULL
                    && sup_is_guard_page((unsigned long)report->ExceptionNum)) {
                    /* OS/2 grows an ordinary stack by moving its guard page.
                       Pass it back so the kernel can commit the next page. */
                    sup_kv("guard page=", report->ExceptionInfo[1]);
                    sup_text(" continue\n");
                } else {
                    sup_text("--- exception ---\n");
                    sup_dump_report(report);
                    sup_dump_context(context);
                    if (context != NULL)
                        sup_object(&db, "fault", context->ctx_RegEip);
                    sup_dump_threads(&db, report);
                    sup_text("--- end ---\n");
                    rc = sup_terminate(&db);
                    sup_kv("terminate rc=", (ULONG)rc);
                    sup_text("\n");
                    break;
                }
            }
        } else if (db.Cmd == DBG_N_ProcTerm) {
            sup_kv("exit code=", (ULONG)db.Value);
            sup_text("\n");
            break;
        } else if (db.Cmd == DBG_N_Error) {
            sup_kv("debug error=", (ULONG)db.Value);
            sup_text("\n");
            break;
        }
        db.Cmd = DBG_C_Continue;
        /* First and last chance both go to the system's stack-growth
           handler; it commits the page after the last chance. */
        db.Value = XCPT_CONTINUE_SEARCH;
    }

done:
    if (log_fd >= 0)
        close(log_fd);
    if (mem_fd >= 0)
        close(mem_fd);
    return 0;
}
