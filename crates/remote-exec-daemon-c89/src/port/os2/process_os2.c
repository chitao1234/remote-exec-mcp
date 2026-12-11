#include "rex/rex_platform.h"

#include <io.h>
#include <process.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define INCL_DOS
#define INCL_DOSERRORS
#define INCL_DOSEXCEPTIONS
#include <os2.h>

#include "rex/rex_buf.h"
#include "rex/rex_crash.h"
#include "rex/rex_encoding.h"
#include "rex/rex_log.h"
#include "rex/rex_runtime.h"
#include "rex/rex_text.h"
#include "rex/rex_time_raw.h"
#include "rex/rex_utf8.h"
#include "helper_os2_internal.h"
#include "native_os2_internal.h"
#include "pipe_os2_internal.h"

/* Stack painting across the peer suite peaked near 4 KiB in the reader
   thread; keep the normal thread stack with room to spare. */

typedef enum {
    EXACT_IO_OK = 0,
    EXACT_IO_FAILED,
    EXACT_IO_INTERRUPTED
} exact_io_result;

typedef struct {
    PID pid;
    HEV done;
    ULONG timeout_ms;
    volatile int finished;
    volatile int timed_out;
} spawn_watch;

#define SPAWN_WATCH_DISABLED 0
#define SPAWN_WATCH_STARTED 1
#define SPAWN_WATCH_FAILED (-1)

typedef struct {
    HFILE status_read;
    spawn_watch watch;
    HEV done;
    int tid;
    int started;
} spawn_start_state;

#if defined(REX_OS2_TEST)
static int test_fail_watchdog;

void rex_spawn_test_fail_watchdog(int enabled)
{
    test_fail_watchdog = enabled;
}

static int test_fail_spawner_mutex;
static int test_fail_waiter;
static int test_interrupt_api;
static unsigned test_interrupt_count;

void rex_os2_test_fail_spawner_mutex(int enabled)
{
    test_fail_spawner_mutex = enabled;
}

void rex_os2_test_fail_waiter(int enabled)
{
    test_fail_waiter = enabled;
}

void rex_os2_test_interrupt_api(int which)
{
    test_interrupt_api = which;
    rex_os2_helper_test_interrupt_api(which);
}

unsigned rex_os2_test_interrupt_count(void)
{
    return test_interrupt_count + rex_os2_helper_test_interrupt_count();
}

#endif

static void port_log(rex_log_level level, const char *message);
static void port_log_pid(rex_log_level level, const char *message, unsigned long pid);

static void spawn_watchdog(void *argument)
{
#if defined(REX_PLATFORM_OS2)
    EXCEPTIONREGISTRATIONRECORD crash_record;
#endif
    spawn_watch *watch = (spawn_watch *)argument;
    APIRET rc = DosWaitEventSem(watch->done, watch->timeout_ms);

#if defined(REX_PLATFORM_OS2)
    rex_crash_install(&crash_record);
#endif

    if (rc == ERROR_TIMEOUT && !watch->finished) {
        watch->timed_out = 1;
        rex_os2_kill_process_tree(watch->pid);
    }
#if defined(REX_PLATFORM_OS2)
    DosUnsetExceptionHandler(&crash_record);
#endif
    _endthread();
}

static char spawn_error_text[160];
static char port_error_text[160];

struct rex_spawner {
    HMTX spawn_mutex;
    rex_bool spawn_handle_valid;
    TID owner_tid;
};

typedef struct rex_wait rex_wait;

struct rex_wait {
    HMTX mutex;
    PID pid;
    rex_proc *proc;
    rex_u32 refs;
    HEV done;
    rex_bool done_valid;
};

struct rex_proc {
    rex_spawner *spawner;
    rex_block_pool *blocks;
    rex_source *source;
    PID pid;
    HFILE stdin_write;
    HFILE output_read;
    spawn_start_state start;
    int reader_tid;
    int writer_tid;
    rex_bool reader_started;
    rex_bool writer_started;
    rex_bool handles_valid;
    rex_wait *wait;
    HMTX mutex;
    HEV stdin_event;
    HEV threads_done;
    rex_u32 workers_running;
    rex_buf stdin_queue;
    rex_encoding *encoding;
    rex_buf output_carry;
    rex_bool fallback_logged;
    rex_bool stdin_closed;
    rex_bool stdin_abort;
    rex_bool stopping;
    rex_bool output_finish;
};

static void reap_pid(PID pid)
{
    RESULTCODES result_codes;
    PID waited = 0U;

    if (pid == 0U)
        return;
    memset(&result_codes, 0, sizeof(result_codes));
    {
        APIRET rc;

#if defined(REX_OS2_TEST)
        if (rex_os2_test_fail_api_value() == REX_OS2_TEST_FAIL_WAIT_CHILD)
            rc = ERROR_INVALID_HANDLE;
        else
#endif
        {
            do {
                rc = DosWaitChild(DCWA_PROCESS, DCWW_WAIT, &result_codes, &waited, pid);
            } while (rc == ERROR_INTERRUPT);
        }
        if (rc != NO_ERROR)
            rex_os2_log_failure(__FILE__, __LINE__, "DosWaitChild", rc, (unsigned long)pid);
    }
}

#if defined(REX_OS2_TEST)
void rex_os2_test_reap_proc(rex_proc *proc)
{
    PID pid;

    if (proc == NULL || proc->pid == 0U)
        return;
    pid = proc->pid;
    proc->pid = 0U;
    rex_os2_kill_process_tree(pid);
    reap_pid(pid);
}
#endif

static rex_bool proc_stopping(rex_proc *proc)
{
    rex_bool stopping = REX_FALSE;
    APIRET rc;

    rc = rex_os2_lock_mutex(proc->mutex);
    if (rc != NO_ERROR)
        return REX_TRUE;
    stopping = proc->stopping;
    rex_os2_release_mutex(proc->mutex);
    return stopping;
}

/* Workers signal only after their last proc access. Release waits for the
   counter instead of joining saved TIDs, which OS/2 reuses after exit. */
static rex_bool proc_output_finish(rex_proc *proc)
{
    rex_bool finish = REX_FALSE;

    if (rex_os2_lock_mutex(proc->mutex) == NO_ERROR) {
        finish = proc->output_finish;
        rex_os2_release_mutex(proc->mutex);
    }
    return finish;
}

void rex_proc_finish_output(rex_proc *proc)
{
    if (proc == NULL)
        return;
    if (rex_os2_lock_mutex(proc->mutex) == NO_ERROR) {
        proc->output_finish = REX_TRUE;
        rex_os2_release_mutex(proc->mutex);
    }
}

static void worker_done(rex_proc *proc)
{
    if (rex_os2_lock_mutex(proc->mutex) == NO_ERROR) {
        if (proc->workers_running > 0U) {
            --proc->workers_running;
            if (proc->workers_running == 0U)
                rex_os2_post_event(proc->threads_done);
        }
        rex_os2_release_mutex(proc->mutex);
    }
}

static rex_bool wait_workers(rex_proc *proc)
{
    for (;;) {
        rex_bool done;
        APIRET rc;

        if (rex_os2_lock_mutex(proc->mutex) != NO_ERROR)
            return REX_FALSE;
        done = proc->workers_running == 0U;
        rex_os2_release_mutex(proc->mutex);
        if (done)
            return REX_TRUE;
        rc = DosWaitEventSem(proc->threads_done, SEM_INDEFINITE_WAIT);
        if (rc == ERROR_INTERRUPT)
            continue;
        if (rc != NO_ERROR) {
            rex_os2_log_failure(__FILE__, __LINE__, "DosWaitEventSem", rc, 0UL);
            return REX_FALSE;
        }
    }
}

static exact_io_result write_exact(HFILE handle, const void *data, ULONG len)
{
    const char *bytes = (const char *)data;
    ULONG offset = 0U;

    while (offset < len) {
        ULONG written = 0U;
        APIRET rc;

        if (rex_stop_requested())
            return EXACT_IO_INTERRUPTED;
#if defined(REX_OS2_TEST)
        if (rex_os2_test_fail_api_value() == REX_OS2_TEST_FAIL_WRITE)
            return EXACT_IO_FAILED;
#endif
        for (;;) {
            if (rex_stop_requested())
                return EXACT_IO_INTERRUPTED;
#if defined(REX_OS2_TEST)
            if (test_interrupt_api == REX_OS2_TEST_INTERRUPT_WRITE
                || test_interrupt_api == REX_OS2_TEST_INTERRUPT_STOP_WRITE) {
                int request_stop = test_interrupt_api == REX_OS2_TEST_INTERRUPT_STOP_WRITE;

                test_interrupt_api = REX_OS2_TEST_INTERRUPT_NONE;
                ++test_interrupt_count;
                if (request_stop)
                    rex_stop_request();
                rc = ERROR_INTERRUPT;
            } else
#endif
                rc = DosWrite(handle, (void *)(bytes + offset), len - offset, &written);
            if (rc != ERROR_INTERRUPT)
                break;
            if (rex_stop_requested())
                return EXACT_IO_INTERRUPTED;
        }
        if (rex_stop_requested())
            return EXACT_IO_INTERRUPTED;
        if (rc != NO_ERROR || written == 0U)
            return EXACT_IO_FAILED;
        offset += written;
    }
    return EXACT_IO_OK;
}

static int start_spawn_watch(spawn_watch *watch, PID pid, HEV *done, int *tid, ULONG timeout_ms)
{
    APIRET rc;

    if (timeout_ms == 0U)
        return SPAWN_WATCH_DISABLED;
#if defined(REX_OS2_TEST)
    if (test_fail_watchdog)
        return SPAWN_WATCH_FAILED;
#endif
    rc = DosCreateEventSem(NULL, done, 0UL, FALSE);
    if (rc != NO_ERROR)
        return SPAWN_WATCH_FAILED;
    watch->pid = pid;
    watch->done = *done;
    watch->timeout_ms = timeout_ms;
    watch->finished = 0;
    watch->timed_out = 0;
#if defined(REX_OS2_TEST)
    if (rex_os2_test_fail_api_value() == REX_OS2_TEST_FAIL_THREAD)
        *tid = -1;
    else
#endif
        *tid = _beginthread(spawn_watchdog, NULL, REX_OS2_THREAD_STACK, watch);
    if (*tid == -1) {
        rex_os2_close_event(*done);
        *done = 0;
        return SPAWN_WATCH_FAILED;
    }
    return SPAWN_WATCH_STARTED;
}

static void stop_spawn_watch(spawn_watch *watch, HEV done, int tid, int started)
{
    TID thread;

    if (started != SPAWN_WATCH_STARTED)
        return;
    watch->finished = 1;
    rex_os2_post_event(done);
    thread = (TID)tid;
    rex_os2_wait_thread(&thread);
    rex_os2_close_event(done);
}

static void start_state_cleanup(spawn_start_state *start)
{
    stop_spawn_watch(&start->watch, start->done, start->tid, start->started);
    start->started = SPAWN_WATCH_DISABLED;
    start->done = 0U;
    start->tid = -1;
    rex_os2_close_handle(&start->status_read);
}

static APIRET read_spawn_status(HFILE handle, void *buffer, ULONG capacity, ULONG *got)
{
    APIRET rc;

    for (;;) {
        if (rex_stop_requested())
            return ERROR_INTERRUPT;
        *got = 0U;
#if defined(REX_OS2_TEST)
        if (test_interrupt_api == REX_OS2_TEST_INTERRUPT_STATUS_READ
            || test_interrupt_api == REX_OS2_TEST_INTERRUPT_STOP_STATUS_READ) {
            int request_stop = test_interrupt_api == REX_OS2_TEST_INTERRUPT_STOP_STATUS_READ;

            test_interrupt_api = REX_OS2_TEST_INTERRUPT_NONE;
            ++test_interrupt_count;
            if (request_stop)
                rex_stop_request();
            rc = ERROR_INTERRUPT;
        } else
#endif
            rc = DosRead(handle, buffer, capacity, got);
        if (rc != ERROR_INTERRUPT || rex_stop_requested())
            return rc;
    }
}

static rex_result spawn_helper(
    rex_spawner *spawner,
    const rex_spawn_req *req,
    PID *pid_out,
    HFILE *stdin_write_out,
    HFILE *output_read_out,
    spawn_start_state *start_out,
    rex_error *err
)
{
    HFILE request_read = REX_OS2_NO_HANDLE;
    HFILE request_write = REX_OS2_NO_HANDLE;
    HFILE stdin_client = REX_OS2_NO_HANDLE;
    HFILE output_client = REX_OS2_NO_HANDLE;
    HFILE stdin_write = REX_OS2_NO_HANDLE;
    HFILE output_read = REX_OS2_NO_HANDLE;
    HPIPE stdin_server = 0U;
    HPIPE output_server = 0U;
    HFILE status_read = REX_OS2_NO_HANDLE;
    HFILE status_write = REX_OS2_NO_HANDLE;
    rex_helper_request request;
    char stdin_name[REX_OS2_PIPE_NAME_BYTES];
    char output_name[REX_OS2_PIPE_NAME_BYTES];
    char module[CCHMAXPATH];
    char object[CCHMAXPATH];
    char arguments[CCHMAXPATH + 128];
    const char *shell;
    const char *workdir;
    const char *command;
    RESULTCODES result_codes;
    PTIB tib;
    PPIB pib;
    APIRET rc;
    rex_bool locked = REX_FALSE;
    exact_io_result io_result;
    spawn_watch *watch = &start_out->watch;
    HEV watch_done = 0U;
    int watch_tid = -1;
    int watch_started = SPAWN_WATCH_DISABLED;
    rex_result result = REX_ERR_IO;

    memset(start_out, 0, sizeof(*start_out));
    start_out->status_read = REX_OS2_NO_HANDLE;
    start_out->tid = -1;
    start_out->started = SPAWN_WATCH_DISABLED;
    if (rex_stop_requested()) {
        rex_error_set(err, REX_ERR_INTERRUPTED, "stop requested during OS/2 spawn");
        return REX_ERR_INTERRUPTED;
    }
    shell = (req->shell != NULL && req->shell[0] != '\0') ? req->shell : getenv("COMSPEC");
    if (shell == NULL || shell[0] == '\0')
        shell = "cmd.exe";
    workdir = (req->workdir != NULL) ? req->workdir : "";
    command = (req->command != NULL) ? req->command : "";

    rc = DosRequestMutexSem(spawner->spawn_mutex, SEM_INDEFINITE_WAIT);
    if (rc != NO_ERROR) {
        rex_os2_format_error(
            port_error_text,
            sizeof(port_error_text),
            "cannot lock the spawn gate (error ",
            (unsigned long)rc
        );
        rex_error_set(err, REX_ERR_IO, port_error_text);
        return REX_ERR_IO;
    }
    locked = REX_TRUE;
    if (rex_stop_requested()) {
        rex_error_set(err, REX_ERR_INTERRUPTED, "stop requested during OS/2 spawn");
        result = REX_ERR_INTERRUPTED;
        goto done;
    }
    if (rex_platform_self_path(module, sizeof(module), err) != REX_OK)
        goto done;
    rc = DosCreatePipe(&request_read, &request_write, REX_OS2_PIPE_BYTES);
    if (rc == NO_ERROR)
        rc = DosCreatePipe(&status_read, &status_write, REX_OS2_PIPE_BYTES);
    if (rc != NO_ERROR) {
        rex_os2_format_error(
            port_error_text,
            sizeof(port_error_text),
            "cannot create OS/2 process pipes (error ",
            (unsigned long)rc
        );
        rex_error_set(err, REX_ERR_IO, port_error_text);
        goto done;
    }
    result = rex_os2_make_pipe_names(stdin_name, output_name, sizeof(stdin_name), err);
    if (result != REX_OK)
        goto done;
    result = rex_os2_create_named_pipe(
        stdin_name,
        NP_ACCESS_DUPLEX,
        REX_OS2_PIPE_BYTES,
        &stdin_server,
        &stdin_client,
        err
    );
    if (result != REX_OK)
        goto done;
    result = rex_os2_create_named_pipe(
        output_name,
        NP_ACCESS_DUPLEX,
        REX_OS2_OUTPUT_BYTES,
        &output_server,
        &output_client,
        err
    );
    if (result != REX_OK)
        goto done;
    result = REX_ERR_IO;
    stdin_write = (HFILE)stdin_server;
    output_read = (HFILE)output_server;
    stdin_server = 0U;
    output_server = 0U;
    if (rex_os2_set_inheritable(request_read, REX_TRUE, err) != REX_OK
        || rex_os2_set_inheritable(status_write, REX_TRUE, err) != REX_OK
        || rex_os2_set_inheritable(request_write, REX_FALSE, err) != REX_OK
        || rex_os2_set_inheritable(status_read, REX_FALSE, err) != REX_OK)
        goto done;

    memset(arguments, 0, sizeof(arguments));
    if (strlen(module) + 1U >= sizeof(arguments)) {
        rex_error_set(err, REX_ERR_INVALID, "daemon executable path is too long");
        result = REX_ERR_INVALID;
        goto done;
    }
    memcpy(arguments, module, strlen(module) + 1U);
    {
        rex_size offset = strlen(module) + 1U;
        rex_size remaining = sizeof(arguments) - offset;
        rex_text text;
        rex_text_init(&text, arguments + offset, remaining);
        if (!rex_text_append(&text, "--spawn-helper ")
            || !rex_text_append_long(&text, (long)request_read) || !rex_text_append_char(&text, ' ')
            || !rex_text_append_long(&text, (long)stdin_client) || !rex_text_append_char(&text, ' ')
            || !rex_text_append_long(&text, (long)output_client)
            || !rex_text_append_char(&text, ' ')
            || !rex_text_append_long(&text, (long)status_write)) {
            rex_error_set(err, REX_ERR_INVALID, "spawn helper arguments are too long");
            result = REX_ERR_INVALID;
            goto done;
        }
    }
    if (rex_stop_requested()) {
        rex_error_set(err, REX_ERR_INTERRUPTED, "stop requested during OS/2 spawn");
        result = REX_ERR_INTERRUPTED;
        goto done;
    }
    memset(object, 0, sizeof(object));
    memset(&result_codes, 0, sizeof(result_codes));
    rc = DosGetInfoBlocks(&tib, &pib);
    if (rc != NO_ERROR) {
        rex_error_set(err, REX_ERR_IO, "cannot query the daemon environment");
        goto done;
    }
#if defined(REX_OS2_TEST)
    if (rex_os2_test_fail_api_value() == REX_OS2_TEST_FAIL_EXEC_PGM)
        rc = ERROR_NOT_ENOUGH_MEMORY;
    else
#endif
        rc = DosExecPgm(
            object,
            (LONG)sizeof(object),
            EXEC_ASYNCRESULT,
            arguments,
            pib->pib_pchenv,
            &result_codes,
            module
        );
    if (rc != NO_ERROR) {
        if (rex_stop_requested()) {
            rex_error_set(err, REX_ERR_INTERRUPTED, "stop requested during OS/2 spawn");
            result = REX_ERR_INTERRUPTED;
            goto done;
        }
        rex_os2_format_error(
            spawn_error_text,
            sizeof(spawn_error_text),
            "cannot start the OS/2 spawn helper (error ",
            (unsigned long)rc
        );
        rex_error_set(err, REX_ERR_IO, spawn_error_text);
        goto done;
    }
    *pid_out = (PID)result_codes.codeTerminate;
    rex_os2_close_handle(&request_read);
    rex_os2_close_handle(&stdin_client);
    rex_os2_close_handle(&output_client);
    rex_os2_close_handle(&status_write);
    rex_os2_release_mutex(spawner->spawn_mutex);
    locked = REX_FALSE;
    memset(watch, 0, sizeof(*watch));
    if (rex_stop_requested())
        goto stop_requested;
    watch_started =
        start_spawn_watch(watch, *pid_out, &watch_done, &watch_tid, req->spawn_timeout_ms);
    if (watch_started == SPAWN_WATCH_FAILED) {
        rex_error_set(err, REX_ERR_IO, "cannot start the spawn watchdog");
        rex_os2_kill_process_tree(*pid_out);
        reap_pid(*pid_out);
        goto done;
    }

    memset(&request, 0, sizeof(request));
    request.workdir_len = (ULONG)strlen(workdir);
    request.shell_len = (ULONG)strlen(shell);
    request.command_len = (ULONG)strlen(command);
    request.flags = req->login ? REX_HELPER_LOGIN : 0U;
    io_result = write_exact(request_write, &request, (ULONG)sizeof(request));
    if (io_result == EXACT_IO_OK && request.workdir_len != 0U)
        io_result = write_exact(request_write, workdir, request.workdir_len);
    if (io_result == EXACT_IO_OK && request.shell_len != 0U)
        io_result = write_exact(request_write, shell, request.shell_len);
    if (io_result == EXACT_IO_OK && request.command_len != 0U)
        io_result = write_exact(request_write, command, request.command_len);
    if (io_result != EXACT_IO_OK) {
        if (io_result == EXACT_IO_INTERRUPTED || rex_stop_requested())
            goto stop_requested;
        rex_error_set(err, REX_ERR_IO, "cannot send the OS/2 spawn request");
        rex_os2_kill_process_tree(*pid_out);
        reap_pid(*pid_out);
        goto done;
    }
    rex_os2_close_handle(&request_write);

    if (rex_stop_requested())
        goto stop_requested;
    *stdin_write_out = stdin_write;
    *output_read_out = output_read;
    stdin_write = REX_OS2_NO_HANDLE;
    output_read = REX_OS2_NO_HANDLE;
    start_out->status_read = status_read;
    status_read = REX_OS2_NO_HANDLE;
    start_out->done = watch_done;
    start_out->tid = watch_tid;
    start_out->started = watch_started;
    watch_started = SPAWN_WATCH_DISABLED;
    watch_done = 0U;
    watch_tid = -1;
    result = REX_OK;
    goto done;

stop_requested:
    rex_error_set(err, REX_ERR_INTERRUPTED, "stop requested during OS/2 spawn");
    result = REX_ERR_INTERRUPTED;
    stop_spawn_watch(watch, watch_done, watch_tid, watch_started);
    watch_started = SPAWN_WATCH_DISABLED;
    rex_os2_kill_process_tree(*pid_out);
    rex_os2_close_handle(&request_read);
    rex_os2_close_handle(&request_write);
    rex_os2_close_handle(&stdin_client);
    rex_os2_close_handle(&output_client);
    rex_os2_close_handle(&stdin_write);
    rex_os2_close_handle(&output_read);
    rex_os2_close_handle(&status_read);
    rex_os2_close_handle(&status_write);
    if (stdin_server != 0U)
        rex_os2_close_handle((HFILE *)&stdin_server);
    if (output_server != 0U)
        rex_os2_close_handle((HFILE *)&output_server);
    reap_pid(*pid_out);

done:
    stop_spawn_watch(watch, watch_done, watch_tid, watch_started);
    rex_os2_close_handle(&request_read);
    rex_os2_close_handle(&request_write);
    rex_os2_close_handle(&stdin_client);
    rex_os2_close_handle(&output_client);
    rex_os2_close_handle(&stdin_write);
    rex_os2_close_handle(&output_read);
    if (stdin_server != 0U)
        rex_os2_close_handle((HFILE *)&stdin_server);
    if (output_server != 0U)
        rex_os2_close_handle((HFILE *)&output_server);
    rex_os2_close_handle(&status_read);
    rex_os2_close_handle(&status_write);
    if (locked)
        rex_os2_release_mutex(spawner->spawn_mutex);
    return result;
}

rex_result rex_spawner_open(rex_spawner **out, rex_error *err)
{
    rex_spawner *spawner;
    APIRET rc;

    if (out == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid spawner output");
        return REX_ERR_INVALID;
    }
    spawner = (rex_spawner *)calloc(1U, sizeof(*spawner));
    if (spawner == NULL) {
        rex_error_set(err, REX_ERR_NOMEM, "spawner allocation failed");
        return REX_ERR_NOMEM;
    }
    rc = DosCreateMutexSem(NULL, &spawner->spawn_mutex, 0UL, FALSE);
#if defined(REX_OS2_TEST)
    if (test_fail_spawner_mutex)
        rc = ERROR_NOT_ENOUGH_MEMORY;
#endif
    if (rc != NO_ERROR) {
        free(spawner);
        rex_os2_format_error(
            port_error_text,
            sizeof(port_error_text),
            "cannot create OS/2 spawn mutex (error ",
            (unsigned long)rc
        );
        rex_error_set(err, REX_ERR_IO, port_error_text);
        return REX_ERR_IO;
    }
    spawner->spawn_handle_valid = REX_TRUE;
    spawner->owner_tid = rex_os2_current_tid();
    *out = spawner;
    return REX_OK;
}

void rex_spawner_close(rex_spawner *spawner)
{
    if (spawner == NULL)
        return;
    if (spawner->spawn_handle_valid)
        rex_os2_close_mutex(spawner->spawn_mutex);
    free(spawner);
}

int rex_spawner_reap(void *ctx)
{
    /* OS/2 reaps each child in its own waiter thread. */
    REX_UNUSED(ctx);
    return 0;
}

static rex_bool output_all_ascii(const rex_u8 *data, rex_size len)
{
    rex_size index;

    for (index = 0U; index < len; ++index) {
        if (data[index] >= 0x80U)
            return REX_FALSE;
    }
    return REX_TRUE;
}

static rex_bool write_output_bytes(rex_proc *proc, const rex_u8 *data, rex_size len)
{
    rex_size offset = 0U;

    while (offset < len) {
        rex_size written = 0U;
        rex_result result;

        if (proc_stopping(proc))
            return REX_FALSE;
        result = rex_source_write_text(proc->source, data + offset, len - offset, &written, 100U);
        if (result == REX_ERR_AGAIN)
            continue;
        if (result != REX_OK) {
            if (result != REX_ERR_CLOSED)
                rex_source_finish(proc->source, result, REX_SOURCE_ERROR_READ, 0UL);
            return REX_FALSE;
        }
        if (written == 0U) {
            rex_source_finish(proc->source, REX_ERR_INTERNAL, REX_SOURCE_ERROR_READ, 0UL);
            return REX_FALSE;
        }
        offset += written;
    }
    return REX_TRUE;
}

static void log_encoding_fallback(rex_proc *proc)
{
    if (proc->fallback_logged)
        return;
    proc->fallback_logged = REX_TRUE;
    {
        rex_log_line line;
        rex_log_begin(&line, REX_LOG_DEBUG, "encoding", "output fallback");
        rex_log_str(&line, "to", "utf-8");
        rex_log_flush(&line);
    }
}

static void finish_reader_output(rex_proc *proc)
{
    rex_buf output;
    rex_bool fallback = REX_FALSE;
    rex_result encode_result;

    if (proc_stopping(proc))
        return;
    rex_buf_init(&output);
    encode_result = rex_encoding_output(
        proc->encoding,
        NULL,
        0U,
        &proc->output_carry,
        &output,
        REX_TRUE,
        &fallback,
        NULL
    );
    if (fallback)
        log_encoding_fallback(proc);
    if (encode_result != REX_OK) {
        rex_buf_free(&output);
        rex_source_finish(proc->source, encode_result, REX_SOURCE_ERROR_ENCODING, 0UL);
        return;
    }
    if (output.len != 0U && !write_output_bytes(proc, output.data, output.len)) {
        rex_buf_free(&output);
        return;
    }
    rex_buf_free(&output);
    if (!proc_stopping(proc))
        rex_source_finish(proc->source, REX_OK, REX_SOURCE_ERROR_NONE, 0UL);
}

static rex_bool proc_stdin_abort(rex_proc *proc)
{
    rex_bool abort = REX_FALSE;

    if (rex_os2_lock_mutex(proc->mutex) == NO_ERROR) {
        abort = proc->stdin_abort;
        rex_os2_release_mutex(proc->mutex);
    }
    return abort;
}

static rex_bool write_stdin_pipe(rex_proc *proc, const void *data, ULONG len)
{
    const char *bytes = (const char *)data;
    ULONG offset = 0U;

    while (offset < len) {
        ULONG written = 0U;
        APIRET rc;

        if (proc_stopping(proc) || proc_stdin_abort(proc))
            return REX_FALSE;
        rc = DosWrite(proc->stdin_write, (void *)(bytes + offset), len - offset, &written);
        if (rc == NO_ERROR && written != 0U) {
            offset += written;
            continue;
        }
        if (rc == ERROR_NO_DATA || (rc == NO_ERROR && written == 0U)) {
            DosSleep(1U);
            continue;
        }
        return REX_FALSE;
    }
    return REX_TRUE;
}

static int await_exec(rex_proc *proc)
{
    char status[256];
    ULONG got = 0U;
    ULONG status_len = 0U;
    APIRET rc;
    int started = 0;

    if (proc->start.status_read == REX_OS2_NO_HANDLE) {
        rex_source_start_failed(proc->source, REX_ERR_IO, 0UL);
        return 0;
    }
    rc = read_spawn_status(proc->start.status_read, status, 1U, &got);
    if (rc != NO_ERROR || got == 0U) {
        if (proc->start.watch.timed_out)
            rex_source_start_failed(proc->source, REX_ERR_TIMEOUT, 0UL);
        else if (rex_stop_requested())
            rex_source_start_failed(proc->source, REX_ERR_INTERRUPTED, 0UL);
        else
            rex_source_start_failed(proc->source, REX_ERR_INVALID, 0UL);
    } else if (status[0] == 'K') {
        rex_source_started(proc->source);
        started = 1;
    } else {
        status_len = 1U;
        for (;;) {
            if (status_len >= sizeof(status))
                break;
            rc = read_spawn_status(
                proc->start.status_read,
                status + status_len,
                (ULONG)(sizeof(status) - status_len),
                &got
            );
            if (rex_stop_requested() || rc != NO_ERROR || got == 0U)
                break;
            status_len += got;
        }
        status[(status_len < (ULONG)sizeof(status)) ? status_len : (ULONG)sizeof(status) - 1U] =
            '\0';
        if (rex_stop_requested()) {
            rex_source_start_failed(proc->source, REX_ERR_INTERRUPTED, 0UL);
        } else {
            rex_log_line line;

            rex_log_begin(&line, REX_LOG_WARN, "spawn", "helper reported an error");
            rex_log_str(&line, "message", status[0] == 'E' ? status + 1 : status);
            rex_log_flush(&line);
            rex_source_start_failed(proc->source, REX_ERR_INVALID, 0UL);
        }
    }
    start_state_cleanup(&proc->start);
    return started;
}

static void reader_main(void *argument)
{
#if defined(REX_PLATFORM_OS2)
    EXCEPTIONREGISTRATIONRECORD crash_record;
#endif
    rex_proc *proc = (rex_proc *)argument;
    rex_bool finish_selected = REX_FALSE;
    rex_bool finish_snapshot = REX_FALSE;
    rex_size finish_remaining = 0U;

#if defined(REX_PLATFORM_OS2)
    rex_crash_install(&crash_record);
#endif
    if (!await_exec(proc))
        goto done;
    for (;;) {
        rex_block *block = NULL;
        ULONG got = 0U;
        APIRET rc;

        while (block == NULL && !proc_stopping(proc)) {
            block = rex_block_acquire(proc->blocks);
            if (block == NULL)
                DosSleep(1U);
        }
        if (block == NULL)
            break;
        {
            ULONG actual = 0U;
            ULONG pipe_state = 0U;
            AVAILDATA avail;
            rex_size limit;
            rex_result writable;

            if (!finish_selected && proc_output_finish(proc))
                finish_selected = REX_TRUE;
            if (finish_selected && finish_snapshot && finish_remaining == 0U) {
                rex_block_release(proc->blocks, block);
                finish_reader_output(proc);
                break;
            }
            memset(&avail, 0, sizeof(avail));
            rc = DosPeekNPipe(
                proc->output_read,
                block->data,
                (ULONG)block->cap,
                &actual,
                &avail,
                &pipe_state
            );
            if (rc != NO_ERROR) {
                rex_block_release(proc->blocks, block);
                if (rc == ERROR_BROKEN_PIPE || rc == ERROR_PIPE_NOT_CONNECTED)
                    finish_reader_output(proc);
                else if (rc == ERROR_INTERRUPT)
                    continue;
                else if (!proc_stopping(proc))
                    rex_source_finish(
                        proc->source,
                        REX_ERR_IO,
                        REX_SOURCE_ERROR_READ,
                        (unsigned long)rc
                    );
                break;
            }
            if (avail.cbpipe == 0U) {
                rex_block_release(proc->blocks, block);
                if (finish_selected || pipe_state == NP_STATE_DISCONNECTED
                    || pipe_state == NP_STATE_CLOSING) {
                    finish_reader_output(proc);
                    break;
                }
                if (proc_stopping(proc))
                    break;
                DosSleep(1U);
                continue;
            }
            if (finish_selected && !finish_snapshot) {
                finish_remaining = (rex_size)avail.cbpipe;
                finish_snapshot = REX_TRUE;
            }
            limit = block->cap;
            if (finish_selected) {
                if (limit > finish_remaining)
                    limit = finish_remaining;
            } else if (limit > (rex_size)avail.cbpipe) {
                limit = (rex_size)avail.cbpipe;
            }
            writable = rex_source_writable(proc->source, limit, &limit, 100U);
            if (writable != REX_OK) {
                rex_block_release(proc->blocks, block);
                if (writable == REX_ERR_AGAIN) {
                    DosSleep(1U);
                    continue;
                }
                if (writable != REX_ERR_CLOSED)
                    rex_source_finish(proc->source, writable, REX_SOURCE_ERROR_READ, 0UL);
                break;
            }
            rc = DosRead(proc->output_read, block->data, (ULONG)limit, &got);
        }
        if (rc == NO_ERROR && got != 0U) {
            if (finish_selected && finish_remaining >= (rex_size)got)
                finish_remaining -= (rex_size)got;
            if (proc->encoding == NULL
                || (proc->output_carry.len == 0U
                    && (rex_encoding_is_identity(proc->encoding)
                            ? rex_utf8_valid(block->data, (rex_size)got)
                            : output_all_ascii(block->data, (rex_size)got)))) {
                rex_bool written = write_output_bytes(proc, block->data, (rex_size)got);

                rex_block_release(proc->blocks, block);
                if (!written)
                    break;
                continue;
            }
            {
                rex_buf output;
                rex_bool fallback = REX_FALSE;
                rex_result encode_result;
                rex_buf_init(&output);
                encode_result = rex_encoding_output(
                    proc->encoding,
                    block->data,
                    (rex_size)got,
                    &proc->output_carry,
                    &output,
                    REX_FALSE,
                    &fallback,
                    NULL
                );
                rex_block_release(proc->blocks, block);
                if (fallback)
                    log_encoding_fallback(proc);
                if (encode_result != REX_OK) {
                    rex_buf_free(&output);
                    rex_source_finish(proc->source, encode_result, REX_SOURCE_ERROR_ENCODING, 0UL);
                    break;
                }
                if (!write_output_bytes(proc, output.data, output.len)) {
                    rex_buf_free(&output);
                    break;
                }
                rex_buf_free(&output);
                continue;
            }
        }
        rex_block_release(proc->blocks, block);
        if ((rc == NO_ERROR && got == 0U) || rc == ERROR_NO_DATA || rc == ERROR_INTERRUPT)
            continue;
        if (rc == ERROR_BROKEN_PIPE || rc == ERROR_PIPE_NOT_CONNECTED)
            finish_reader_output(proc);
        else if (!proc_stopping(proc))
            rex_source_finish(proc->source, REX_ERR_IO, REX_SOURCE_ERROR_READ, (unsigned long)rc);
        break;
    }
done:
    rex_os2_close_handle(&proc->output_read);
    worker_done(proc);
#if defined(REX_PLATFORM_OS2)
    DosUnsetExceptionHandler(&crash_record);
#endif
    _endthread();
}

static void writer_main(void *argument)
{
#if defined(REX_PLATFORM_OS2)
    EXCEPTIONREGISTRATIONRECORD crash_record;
#endif
    rex_proc *proc = (rex_proc *)argument;

#if defined(REX_PLATFORM_OS2)
    rex_crash_install(&crash_record);
#endif

    for (;;) {
        rex_buf batch;
        rex_size batch_len;
        rex_bool closed;
        ULONG posted;
        APIRET rc;

        rc = DosWaitEventSem(proc->stdin_event, REX_OS2_WAIT_SLICE);
        if (rc == NO_ERROR)
            DosResetEventSem(proc->stdin_event, &posted);
        rex_buf_init(&batch);
        rc = rex_os2_lock_mutex(proc->mutex);
        if (rc != NO_ERROR)
            break;
        if (proc->stdin_queue.len != 0U) {
            batch = proc->stdin_queue;
            rex_buf_init(&proc->stdin_queue);
        }
        batch_len = batch.len;
        closed = proc->stdin_closed;
        rex_os2_release_mutex(proc->mutex);

        if (batch_len != 0U) {
            rex_bool ok = write_stdin_pipe(proc, batch.data, (ULONG)batch.len);
            rex_buf_free(&batch);
            if (!ok) {
                if (!proc_stopping(proc) && !proc_stdin_abort(proc))
                    port_log(REX_LOG_ERROR, "stdin write failed");
                rex_stdin_close(proc);
                rex_os2_close_handle(&proc->stdin_write);
                break;
            }
        }
        if (proc_stopping(proc) || (closed && batch_len == 0U)) {
            rex_os2_close_handle(&proc->stdin_write);
            break;
        }
    }
    worker_done(proc);
#if defined(REX_PLATFORM_OS2)
    DosUnsetExceptionHandler(&crash_record);
#endif
    _endthread();
}

static void wait_free(rex_wait *wait)
{
    if (wait == NULL)
        return;
    if (wait->done_valid) {
        rex_os2_close_event(wait->done);
        wait->done_valid = REX_FALSE;
    }
    rex_os2_close_mutex(wait->mutex);
    free(wait);
}

static rex_wait *wait_create(rex_proc *proc)
{
    rex_wait *wait = (rex_wait *)calloc(1U, sizeof(*wait));
    APIRET rc;

    if (wait == NULL)
        return NULL;
    rc = DosCreateMutexSem(NULL, &wait->mutex, 0UL, FALSE);
    if (rc != NO_ERROR) {
        free(wait);
        return NULL;
    }
    rc = DosCreateEventSem(NULL, &wait->done, 0UL, FALSE);
    if (rc != NO_ERROR) {
        rex_os2_close_mutex(wait->mutex);
        free(wait);
        return NULL;
    }
    wait->done_valid = REX_TRUE;
    wait->pid = proc->pid;
    wait->proc = proc;
    wait->refs = 2U;
    return wait;
}

static void wait_destroy(rex_wait *wait)
{
    wait_free(wait);
}

static rex_bool wait_detach(rex_wait *wait)
{
    rex_bool free_here = REX_FALSE;
    APIRET rc;

    if (wait == NULL)
        return REX_TRUE;
    rc = rex_os2_lock_mutex(wait->mutex);
    if (rc != NO_ERROR) {
        rex_os2_log_failure(__FILE__, __LINE__, "DosRequestMutexSem(wait)", rc, 0UL);
        return REX_FALSE;
    }
    wait->proc = NULL;
    if (wait->refs > 1U)
        --wait->refs;
    else {
        wait->refs = 0U;
        free_here = REX_TRUE;
    }
    rex_os2_release_mutex(wait->mutex);
    if (free_here)
        wait_free(wait);
    return REX_TRUE;
}

static void waiter_main(void *argument)
{
#if defined(REX_PLATFORM_OS2)
    EXCEPTIONREGISTRATIONRECORD crash_record;
#endif
    rex_wait *wait = (rex_wait *)argument;
    RESULTCODES result_codes;
    PID waited = 0U;
    PID pid;
    APIRET rc;
    APIRET wait_rc;
    rex_result wait_result = REX_OK;
    int code = 0;
    int signal_number = 0;
    rex_bool free_here = REX_FALSE;

#if defined(REX_PLATFORM_OS2)
    rex_crash_install(&crash_record);
#endif

    /* The waiter owns a reference and pid is immutable after publication. */
    pid = wait->pid;

    memset(&result_codes, 0, sizeof(result_codes));
    do {
#if defined(REX_OS2_TEST)
        if (test_fail_waiter)
            wait_rc = ERROR_INVALID_HANDLE;
        else if (test_interrupt_api == REX_OS2_TEST_INTERRUPT_WAIT_CHILD) {
            test_interrupt_api = REX_OS2_TEST_INTERRUPT_NONE;
            ++test_interrupt_count;
            wait_rc = ERROR_INTERRUPT;
        } else
#endif
            wait_rc = DosWaitChild(DCWA_PROCESS, DCWW_WAIT, &result_codes, &waited, pid);
    } while (wait_rc == ERROR_INTERRUPT);
    if (wait_rc != NO_ERROR) {
        wait_result = REX_ERR_IO;
    } else if (result_codes.codeTerminate == TC_EXIT) {
        code = (int)result_codes.codeResult;
    } else if (result_codes.codeTerminate == TC_KILLPROCESS) {
        signal_number = 9;
    } else {
        code = 1;
    }
    rc = rex_os2_lock_mutex(wait->mutex);
    if (rc == NO_ERROR) {
        rex_proc *proc = wait->proc;

        if (proc != NULL) {
            if (wait_result == REX_OK && rex_os2_lock_mutex(proc->mutex) == NO_ERROR) {
                proc->pid = 0U;
                rex_os2_release_mutex(proc->mutex);
            }
            /* Holding the lease through publication prevents detach/free
               from racing the source's preallocated ready notification. */
            rex_source_exited(
                proc->source,
                code,
                signal_number,
                wait_result,
                (unsigned long)wait_rc
            );
        }
        if (wait->refs > 1U)
            --wait->refs;
        else {
            wait->refs = 0U;
            free_here = REX_TRUE;
        }
        rex_os2_release_mutex(wait->mutex);
    } else {
        rex_os2_log_failure(__FILE__, __LINE__, "DosRequestMutexSem(wait)", rc, 0UL);
    }

    /* Completion means the child has been reaped and the waiter has finished
       all access to the process record. The owner still holds one reference
       until it observes this event and detaches. */
    rex_os2_post_event(wait->done);
    if (free_here)
        wait_free(wait);
#if defined(REX_PLATFORM_OS2)
    DosUnsetExceptionHandler(&crash_record);
#endif
    _endthread();
}

static rex_bool start_thread(int *tid, void (*entry)(void *), void *argument)
{
    *tid = _beginthread(entry, NULL, REX_OS2_THREAD_STACK, argument);
    return *tid != -1;
}

static rex_bool start_worker(rex_proc *proc, int *tid, void (*entry)(void *))
{
    if (rex_os2_lock_mutex(proc->mutex) != NO_ERROR)
        return REX_FALSE;
    ++proc->workers_running;
    rex_os2_release_mutex(proc->mutex);
    if (!start_thread(tid, entry, proc)) {
        worker_done(proc);
        return REX_FALSE;
    }
    return REX_TRUE;
}

static rex_result convert_spawn_request(
    const rex_spawn_req *request,
    rex_spawn_req *converted,
    char **command,
    char **workdir,
    char **shell,
    rex_error *err
)
{
    rex_result result;

    *command = NULL;
    *workdir = NULL;
    *shell = NULL;
    *converted = *request;
    result = rex_encoding_input(request->command, command, err);
    if (result != REX_OK)
        goto done;
    converted->command = *command;
    if (request->workdir != NULL) {
        result = rex_encoding_input(request->workdir, workdir, err);
        if (result != REX_OK)
            goto done;
        converted->workdir = *workdir;
    }
    if (request->shell != NULL) {
        result = rex_encoding_input(request->shell, shell, err);
        if (result != REX_OK)
            goto done;
        converted->shell = *shell;
    }
    return REX_OK;

done:
    free(*command);
    free(*workdir);
    free(*shell);
    *command = NULL;
    *workdir = NULL;
    *shell = NULL;
    return result;
}

rex_result rex_spawn(
    rex_spawner *spawner,
    rex_block_pool *blocks,
    const rex_spawn_req *req,
    rex_u64 token,
    rex_proc **out,
    rex_error *err
)
{
    rex_proc *proc;
    PID pid = 0U;
    HFILE stdin_write = REX_OS2_NO_HANDLE;
    HFILE output_read = REX_OS2_NO_HANDLE;
    rex_spawn_req converted;
    char *converted_command = NULL;
    char *converted_workdir = NULL;
    char *converted_shell = NULL;
    rex_result result;
    APIRET rc;

    REX_UNUSED(token);
    if (out != NULL)
        *out = NULL;
    if (spawner == NULL || blocks == NULL || req == NULL || req->command == NULL
        || req->source == NULL || out == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid spawn request");
        return REX_ERR_INVALID;
    }
    if (spawner->owner_tid != 0 && rex_os2_current_tid() != spawner->owner_tid) {
        rex_log_fatal_error("spawn", "spawn from non-owner thread");
        rex_error_set(err, REX_ERR_INVALID, "spawn must run on the spawner owner thread");
        return REX_ERR_INVALID;
    }
    proc = (rex_proc *)calloc(1U, sizeof(*proc));
    if (proc == NULL) {
        rex_error_set(err, REX_ERR_NOMEM, "process allocation failed");
        return REX_ERR_NOMEM;
    }
    proc->spawner = spawner;
    proc->blocks = blocks;
    proc->source = req->source;
    rex_source_retain(proc->source);
    proc->stdin_write = REX_OS2_NO_HANDLE;
    proc->output_read = REX_OS2_NO_HANDLE;
    proc->start.status_read = REX_OS2_NO_HANDLE;
    proc->start.tid = -1;
    proc->start.started = SPAWN_WATCH_DISABLED;
    proc->reader_tid = -1;
    proc->writer_tid = -1;
    result = convert_spawn_request(
        req,
        &converted,
        &converted_command,
        &converted_workdir,
        &converted_shell,
        err
    );
    if (result != REX_OK) {
        rex_source_release(proc->source);
        free(proc);
        return result;
    }
    result = spawn_helper(spawner, &converted, &pid, &stdin_write, &output_read, &proc->start, err);
    free(converted_command);
    free(converted_workdir);
    free(converted_shell);
    if (result != REX_OK) {
        rex_source_release(proc->source);
        free(proc);
        return result;
    }
    proc->pid = pid;
    port_log_pid(REX_LOG_DEBUG, "proc spawned", (unsigned long)pid);
    proc->stdin_write = stdin_write;
    proc->output_read = output_read;
    rex_buf_init(&proc->stdin_queue);
    rc = DosCreateMutexSem(NULL, &proc->mutex, 0UL, FALSE);
    if (rc != NO_ERROR) {
        start_state_cleanup(&proc->start);
        rex_os2_kill_process_tree(pid);
        reap_pid(pid);
        rex_os2_close_handle(&proc->stdin_write);
        rex_os2_close_handle(&proc->output_read);
        rex_source_release(proc->source);
        free(proc);
        rex_error_set(err, REX_ERR_IO, "cannot create the process mutex");
        return REX_ERR_IO;
    }
    rc = DosCreateEventSem(NULL, &proc->stdin_event, 0UL, FALSE);
    if (rc != NO_ERROR) {
        rex_os2_close_mutex(proc->mutex);
        start_state_cleanup(&proc->start);
        rex_os2_kill_process_tree(pid);
        reap_pid(pid);
        rex_os2_close_handle(&proc->stdin_write);
        rex_os2_close_handle(&proc->output_read);
        rex_source_release(proc->source);
        free(proc);
        rex_error_set(err, REX_ERR_IO, "cannot create the stdin event");
        return REX_ERR_IO;
    }
    rc = DosCreateEventSem(NULL, &proc->threads_done, 0UL, FALSE);
    if (rc != NO_ERROR) {
        rex_os2_close_event(proc->stdin_event);
        rex_os2_close_mutex(proc->mutex);
        start_state_cleanup(&proc->start);
        rex_os2_kill_process_tree(pid);
        reap_pid(pid);
        rex_os2_close_handle(&proc->stdin_write);
        rex_os2_close_handle(&proc->output_read);
        rex_source_release(proc->source);
        free(proc);
        rex_error_set(err, REX_ERR_IO, "cannot create the worker completion event");
        return REX_ERR_IO;
    }
    proc->handles_valid = REX_TRUE;
    rex_buf_init(&proc->output_carry);
    result = rex_encoding_create(&proc->encoding, err);
    if (result != REX_OK)
        goto setup_failed;
    proc->wait = wait_create(proc);
    if (proc->wait == NULL) {
        rex_error_set(err, REX_ERR_NOMEM, "cannot create the wait record");
        result = REX_ERR_NOMEM;
        goto setup_failed;
    }
    {
        int waiter_tid = -1;
        if (!start_thread(&waiter_tid, waiter_main, proc->wait)) {
            rex_error_set(err, REX_ERR_IO, "cannot start the wait thread");
            result = REX_ERR_IO;
            goto setup_failed;
        }
    }
    if (!start_worker(proc, &proc->reader_tid, reader_main)) {
        rex_error_set(err, REX_ERR_IO, "cannot start the output thread");
        rex_proc_release(proc);
        return REX_ERR_IO;
    }
    proc->reader_started = REX_TRUE;
    if (!start_worker(proc, &proc->writer_tid, writer_main)) {
        rex_error_set(err, REX_ERR_IO, "cannot start the stdin thread");
        rex_proc_release(proc);
        return REX_ERR_IO;
    }
    proc->writer_started = REX_TRUE;
    *out = proc;
    return REX_OK;

setup_failed:
    /* No waiter or I/O worker has accepted ownership yet. */
    start_state_cleanup(&proc->start);
    wait_destroy(proc->wait);
    rex_os2_close_event(proc->threads_done);
    rex_os2_close_event(proc->stdin_event);
    rex_os2_close_mutex(proc->mutex);
    rex_os2_close_handle(&proc->stdin_write);
    rex_os2_close_handle(&proc->output_read);
    rex_encoding_destroy(proc->encoding);
    rex_os2_kill_process_tree(pid);
    reap_pid(pid);
    rex_source_release(proc->source);
    free(proc);
    return result;
}

rex_result rex_stdin_submit(rex_proc *proc, const void *data, rex_size len, rex_error *err)
{
    rex_result result;
    APIRET rc;

    if (proc == NULL || (data == NULL && len != 0U)) {
        rex_error_set(err, REX_ERR_INVALID, "invalid stdin submit");
        return REX_ERR_INVALID;
    }
    rc = rex_os2_lock_mutex(proc->mutex);
    if (rc != NO_ERROR) {
        rex_error_set(err, REX_ERR_IO, "cannot lock the process mutex");
        return REX_ERR_IO;
    }
    if (proc->stdin_closed) {
        rex_os2_release_mutex(proc->mutex);
        rex_error_set(err, REX_ERR_CLOSED, "stdin is closed");
        return REX_ERR_CLOSED;
    }
    /* The writer takes the whole queue as one batch. Refusing a second batch
       bounds pending stdin to one written and one queued slice. */
    if (proc->stdin_queue.len != 0U) {
        rex_os2_release_mutex(proc->mutex);
        rex_error_set(err, REX_ERR_AGAIN, "stdin queue is full");
        return REX_ERR_AGAIN;
    }
    result = rex_buf_append(&proc->stdin_queue, data, len, err);
    rex_os2_release_mutex(proc->mutex);
    if (result == REX_OK)
        rex_os2_post_event(proc->stdin_event);
    return result;
}

void rex_stdin_close(rex_proc *proc)
{
    if (proc == NULL)
        return;
    if (rex_os2_lock_mutex(proc->mutex) == NO_ERROR) {
        proc->stdin_closed = REX_TRUE;
        rex_os2_release_mutex(proc->mutex);
    }
    rex_os2_post_event(proc->stdin_event);
}

static PID proc_terminate(rex_proc *proc)
{
    PID pid = 0U;
    APIRET rc;

    if (proc == NULL)
        return 0U;
    rc = rex_os2_lock_mutex(proc->mutex);
    if (rc == NO_ERROR) {
        proc->stdin_closed = REX_TRUE;
        proc->stdin_abort = REX_TRUE;
        pid = proc->pid;
        rex_os2_release_mutex(proc->mutex);
    } else {
        pid = proc->pid;
    }
    rex_os2_post_event(proc->stdin_event);
    if (pid != 0U)
        rex_os2_kill_process_tree(pid);
    return pid;
}

static void proc_cancel_io(rex_proc *proc)
{
    if (proc == NULL)
        return;
    if (rex_os2_lock_mutex(proc->mutex) == NO_ERROR) {
        proc->stopping = REX_TRUE;
        proc->stdin_closed = REX_TRUE;
        proc->stdin_abort = REX_TRUE;
        rex_os2_release_mutex(proc->mutex);
    }
    rex_os2_post_event(proc->stdin_event);
    rex_source_cancel(proc->source);
}

static void proc_cancel(rex_proc *proc)
{
    PID pid;

    pid = proc_terminate(proc);
    proc_cancel_io(proc);
    (void)pid;
}

void rex_proc_interrupt(rex_proc *proc)
{
    /* OS/2 has no SIGINT; terminate the process tree instead. */
    proc_terminate(proc);
}

void rex_proc_kill(rex_proc *proc)
{
    proc_terminate(proc);
}

static void port_log(rex_log_level level, const char *message)
{
    rex_log_line line;

    rex_log_begin(&line, level, "port", message);
    rex_log_flush(&line);
}

static void port_log_pid(rex_log_level level, const char *message, unsigned long pid)
{
    rex_log_line line;

    rex_log_begin(&line, level, "port", message);
    rex_log_uint(&line, "pid", pid);
    rex_log_flush(&line);
}

static void proc_release_common(rex_proc *proc, rex_bool terminate)
{
    if (proc == NULL)
        return;
    port_log(REX_LOG_DEBUG, "proc release start");
    if (terminate)
        proc_cancel(proc);
    else
        proc_cancel_io(proc);
    /* Keep the process record alive until its child waiter has reaped the
       helper and finished publishing the exit result. */
    if (proc->wait != NULL && proc->wait->done_valid) {
        APIRET rc;

        do {
            rc = DosWaitEventSem(proc->wait->done, SEM_INDEFINITE_WAIT);
        } while (rc == ERROR_INTERRUPT);
        if (rc != NO_ERROR) {
            rex_os2_log_failure(__FILE__, __LINE__, "DosWaitEventSem(proc exit)", rc, 0UL);
            return;
        }
    }
    if (!wait_detach(proc->wait)) {
        port_log(REX_LOG_ERROR, "proc release could not detach waiter");
        return;
    }
    proc->wait = NULL;
    if (!wait_workers(proc)) {
        /* A worker still references this process; leave it allocated rather
           than freeing memory the worker may still touch. */
        port_log(REX_LOG_ERROR, "proc release abandoned");
        return;
    }
    start_state_cleanup(&proc->start);
    rex_os2_close_handle(&proc->stdin_write);
    rex_os2_close_handle(&proc->output_read);
    rex_buf_free(&proc->stdin_queue);
    rex_buf_free(&proc->output_carry);
    rex_encoding_destroy(proc->encoding);
    if (proc->handles_valid) {
        rex_os2_close_event(proc->threads_done);
        rex_os2_close_event(proc->stdin_event);
        rex_os2_close_mutex(proc->mutex);
    }
    rex_source_release(proc->source);
    free(proc);
    port_log(REX_LOG_DEBUG, "proc release done");
}

void rex_proc_release(rex_proc *proc)
{
    proc_release_common(proc, REX_TRUE);
}

void rex_proc_release_retired(rex_proc *proc)
{
    proc_release_common(proc, REX_FALSE);
}
