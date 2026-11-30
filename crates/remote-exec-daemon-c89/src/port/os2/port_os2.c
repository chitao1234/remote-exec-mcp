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
#include "rex/rex_port.h"

/* Stack painting across the peer suite peaked near 4 KiB in the reader
   thread; keep the normal thread stack with room to spare. */
#define REX_OS2_THREAD_STACK (64U * 1024U)
#define REX_OS2_PIPE_BYTES 4096U
#define REX_OS2_OUTPUT_BYTES 16384U
#define REX_OS2_WAIT_SLICE 100U
#define REX_OS2_MAX_REQUEST (1024U * 1024U)
#define REX_OS2_NO_HANDLE ((HFILE)0xFFFFFFFFUL)
#define REX_OS2_PIPE_NAME_BYTES 64U

typedef struct {
    ULONG workdir_len;
    ULONG shell_len;
    ULONG command_len;
    ULONG flags;
} rex_helper_request;

enum {
    REX_HELPER_LOGIN = 1U
};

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

#if defined(REX_OS2_TEST)
static int test_fail_watchdog;

void rex_port_test_fail_watchdog(int enabled)
{
    test_fail_watchdog = enabled;
}
#endif

static void kill_process_tree(PID pid);
static void wait_thread(TID *tid);
static void port_log(rex_port *port, rex_log_level level, const char *message);
static void port_log_pid(
    rex_port *port,
    rex_log_level level,
    const char *message,
    unsigned long pid
);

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
        kill_process_tree(watch->pid);
    }
#if defined(REX_PLATFORM_OS2)
    DosUnsetExceptionHandler(&crash_record);
#endif
    _endthread();
}

static volatile sig_atomic_t rex_stop_flag;
static char spawn_error_text[160];
static char port_error_text[160];

static void stop_handler(int signal_number)
{
    REX_UNUSED(signal_number);
    rex_stop_flag = 1;
}

struct rex_port {
    rex_log_level level;
    rex_block_pool *blocks;
    HMTX mutex;
    HMTX spawn_mutex;
    HEV wake;
    rex_bool handles_valid;
    rex_bool spawn_handle_valid;
    rex_event *events;
    rex_size head;
    rex_size count;
    rex_size capacity;
    rex_u32 spawn_sequence;
#if defined(REX_OS2_TEST)
    unsigned fail_output_posts;
#endif
};

typedef struct rex_wait rex_wait;

struct rex_wait {
    HMTX mutex;
    rex_port *port;
    rex_u64 token;
    PID pid;
    rex_proc *proc;
    rex_u32 refs;
};

struct rex_proc {
    rex_port *port;
    rex_u64 token;
    PID pid;
    HFILE stdin_write;
    HFILE output_read;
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
    /* Produced bytes include queued events; the reader owns production and
       the loop advances the limit after submitting output to the peer. */
    rex_u64 output_produced;
    rex_u64 output_limit;
    rex_u64 output_pending;
    rex_u32 output_window_bytes;
    rex_bool capture_failed;
};

static int os2_expected_failure(const char *api, APIRET rc)
{
    if (strcmp(api, "DosWaitThread") == 0 && rc == ERROR_INVALID_THREADID)
        return 1;
    if (strcmp(api, "DosKillProcess") == 0 && rc == ERROR_SIGNAL_PENDING)
        return 1;
    return 0;
}

static void log_os2_failure(
    const char *file,
    int line,
    const char *api,
    APIRET rc,
    unsigned long value
)
{
    if (os2_expected_failure(api, rc))
        return;
    fprintf(
        stderr,
        "os2 %s failed rc=%lu value=%lu at %s:%d\n",
        api,
        (unsigned long)rc,
        value,
        file,
        line
    );
}

static void kill_process_tree(PID pid)
{
    APIRET rc = DosKillProcess(DKP_PROCESSTREE, pid);

    if (rc != NO_ERROR)
        log_os2_failure(__FILE__, __LINE__, "DosKillProcess", rc, (unsigned long)pid);
}

static void wait_thread(TID *tid)
{
    APIRET rc = DosWaitThread(tid, DCWW_WAIT);

    if (rc != NO_ERROR)
        log_os2_failure(__FILE__, __LINE__, "DosWaitThread", rc, (unsigned long)*tid);
}

static void release_mutex(HMTX mutex)
{
    APIRET rc = DosReleaseMutexSem(mutex);

    if (rc != NO_ERROR)
        log_os2_failure(__FILE__, __LINE__, "DosReleaseMutexSem", rc, (unsigned long)mutex);
}

static void post_event(HEV event)
{
    APIRET rc = DosPostEventSem(event);

    if (rc != NO_ERROR && rc != ERROR_ALREADY_POSTED)
        log_os2_failure(__FILE__, __LINE__, "DosPostEventSem", rc, (unsigned long)event);
}

static void close_mutex(HMTX mutex)
{
    APIRET rc = DosCloseMutexSem(mutex);

    if (rc != NO_ERROR)
        log_os2_failure(__FILE__, __LINE__, "DosCloseMutexSem", rc, (unsigned long)mutex);
}

static void close_event(HEV event)
{
    APIRET rc = DosCloseEventSem(event);

    if (rc != NO_ERROR)
        log_os2_failure(__FILE__, __LINE__, "DosCloseEventSem", rc, (unsigned long)event);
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
        state &= (ULONG)(OPEN_FLAGS_WRITE_THROUGH
            | OPEN_FLAGS_FAIL_ON_ERROR
            | OPEN_FLAGS_NO_CACHE
            | OPEN_FLAGS_NOINHERIT);
        rc = DosSetFHState(handle, state);
        if (rc != NO_ERROR)
            log_os2_failure(__FILE__, __LINE__, "DosSetFHState", rc, (unsigned long)handle);
    } else {
        log_os2_failure(__FILE__, __LINE__, "DosQueryFHState", rc, (unsigned long)handle);
        if (extra != 0UL) {
            rc = DosSetFHState(handle, extra);
            if (rc != NO_ERROR)
                log_os2_failure(__FILE__, __LINE__, "DosSetFHState", rc, (unsigned long)handle);
        }
    }
}

static void set_noinherit(HFILE handle)
{
    set_handle_state(handle, OPEN_FLAGS_NOINHERIT, 0UL);
}

static void set_inheritable(HFILE handle)
{
    set_handle_state(handle, 0UL, OPEN_FLAGS_NOINHERIT);
}

/* DosSetCurrentDir rejects a trailing separator; keep drive roots intact. */
static void normalize_workdir(char *path)
{
    size_t length = strlen(path);

    while (length > 1U) {
        char last = path[length - 1U];
        if (last != '\\' && last != '/')
            break;
        if (length == 3U && path[1] == ':')
            break;
        path[--length] = '\0';
    }
}

static int env_entry_filtered(const char *entry)
{
    return strnicmp(entry, "LANG=", 5U) == 0
        || strnicmp(entry, "LC_", 3U) == 0;
}

/* Children get a POSIX-style UTF-8 locale; inherited LC_* would override it. */
static char *build_child_environment(PPIB pib)
{
    static const char overrides[] =
        "LANG=C.UTF-8\0"
        "LC_CTYPE=C.UTF-8\0"
        "LC_ALL=C.UTF-8";
    char *source;
    char *cursor;
    char *result;
    char *target;
    rex_size retained = 0U;
    rex_size total;

    if (pib == NULL || pib->pib_pchenv == NULL)
        return NULL;
    source = (char *)pib->pib_pchenv;
    cursor = source;
    while (*cursor != '\0') {
        rex_size length = strlen(cursor);
        if (!env_entry_filtered(cursor))
            retained += length + 1U;
        cursor += length + 1U;
    }
    total = retained + sizeof(overrides) + 1U;
    result = (char *)malloc(total);
    if (result == NULL)
        return NULL;
    target = result;
    cursor = source;
    while (*cursor != '\0') {
        rex_size length = strlen(cursor);
        if (!env_entry_filtered(cursor)) {
            memcpy(target, cursor, length + 1U);
            target += length + 1U;
        }
        cursor += length + 1U;
    }
    memcpy(target, overrides, sizeof(overrides));
    target += sizeof(overrides);
    *target = '\0';
    return result;
}

static void close_handle(HFILE *handle)
{
    if (*handle != REX_OS2_NO_HANDLE) {
        APIRET rc = DosClose(*handle);
        if (rc != NO_ERROR)
            log_os2_failure(__FILE__, __LINE__, "DosClose", rc, (unsigned long)*handle);
        *handle = REX_OS2_NO_HANDLE;
    }
}

static void reap_pid(PID pid)
{
    RESULTCODES result_codes;
    PID waited = 0U;

    if (pid == 0U)
        return;
    memset(&result_codes, 0, sizeof(result_codes));
    {
        APIRET rc = DosWaitChild(
            DCWA_PROCESS,
            DCWW_WAIT,
            &result_codes,
            &waited,
            pid
        );
        if (rc != NO_ERROR)
            log_os2_failure(__FILE__, __LINE__, "DosWaitChild", rc, (unsigned long)pid);
    }
}

static rex_bool post_proc_event(
    rex_proc *proc,
    rex_event_type type,
    rex_block *block,
    rex_size len,
    int code,
    int signal_number,
    rex_result result
)
{
    rex_event event;
    APIRET rc;

    if (type == REX_EVENT_OUTPUT) {
        rc = DosRequestMutexSem(proc->mutex, SEM_INDEFINITE_WAIT);
        if (rc != NO_ERROR) {
            log_os2_failure(__FILE__, __LINE__, "DosRequestMutexSem", rc, 0UL);
            if (block != NULL)
                rex_block_release(proc->port->blocks, block);
            return REX_FALSE;
        }
        proc->output_produced += (rex_u64)len;
        proc->output_pending += (rex_u64)len;
        release_mutex(proc->mutex);
    }

    memset(&event, 0, sizeof(event));
    event.type = type;
    event.token = proc->token;
    event.proc = proc;
    event.block = block;
    event.len = len;
    event.code = code;
    event.signal = signal_number;
    event.result = result;
    {
        rex_result post_result = rex_port_post_event(proc->port, &event, NULL);
        if (post_result != REX_OK) {
            log_os2_failure(
                __FILE__,
                __LINE__,
                "rex_port_post_event",
                (int)post_result,
                (unsigned long)event.token
            );
            if (block != NULL)
                rex_block_release(proc->port->blocks, block);
            if (type == REX_EVENT_OUTPUT || type == REX_EVENT_OUTPUT_EOF
                || type == REX_EVENT_ERROR) {
                rc = DosRequestMutexSem(proc->mutex, SEM_INDEFINITE_WAIT);
                if (rc == NO_ERROR) {
                    if (type == REX_EVENT_OUTPUT) {
                        if (proc->output_pending >= (rex_u64)len)
                            proc->output_pending -= (rex_u64)len;
                        else
                            proc->output_pending = 0U;
                    }
                    proc->capture_failed = REX_TRUE;
                    release_mutex(proc->mutex);
                } else {
                    log_os2_failure(__FILE__, __LINE__, "DosRequestMutexSem", rc, 0UL);
                }
                rex_port_wake(proc->port);
            }
            return REX_FALSE;
        }
    }
    return REX_TRUE;
}

static rex_bool proc_stopping(rex_proc *proc)
{
    rex_bool stopping = REX_FALSE;
    APIRET rc;

    rc = DosRequestMutexSem(proc->mutex, SEM_INDEFINITE_WAIT);
    if (rc != NO_ERROR)
        return REX_TRUE;
    stopping = proc->stopping;
    release_mutex(proc->mutex);
    return stopping;
}

/* Workers signal only after their last proc access. Release waits for the
   counter instead of joining saved TIDs, which OS/2 reuses after exit. */
static rex_bool proc_output_finish(rex_proc *proc)
{
    rex_bool finish = REX_FALSE;

    if (DosRequestMutexSem(proc->mutex, SEM_INDEFINITE_WAIT) == NO_ERROR) {
        finish = proc->output_finish;
        release_mutex(proc->mutex);
    }
    return finish;
}

void rex_proc_finish_output(rex_proc *proc)
{
    if (proc == NULL)
        return;
    if (DosRequestMutexSem(proc->mutex, SEM_INDEFINITE_WAIT) == NO_ERROR) {
        proc->output_finish = REX_TRUE;
        release_mutex(proc->mutex);
    }
}

static void worker_done(rex_proc *proc)
{
    if (DosRequestMutexSem(proc->mutex, SEM_INDEFINITE_WAIT) == NO_ERROR) {
        if (proc->workers_running > 0U) {
            --proc->workers_running;
            if (proc->workers_running == 0U)
                post_event(proc->threads_done);
        }
        release_mutex(proc->mutex);
    }
}

static rex_bool wait_workers(rex_proc *proc)
{
    for (;;) {
        rex_bool done;
        APIRET rc;

        if (DosRequestMutexSem(proc->mutex, SEM_INDEFINITE_WAIT) != NO_ERROR)
            return REX_FALSE;
        done = proc->workers_running == 0U;
        release_mutex(proc->mutex);
        if (done)
            return REX_TRUE;
        rc = DosWaitEventSem(proc->threads_done, SEM_INDEFINITE_WAIT);
        if (rc == ERROR_INTERRUPT)
            continue;
        if (rc != NO_ERROR) {
            log_os2_failure(__FILE__, __LINE__, "DosWaitEventSem", rc, 0UL);
            return REX_FALSE;
        }
    }
}

static rex_bool read_exact(HFILE handle, void *data, ULONG len)
{
    char *bytes = (char *)data;
    ULONG offset = 0U;

    while (offset < len) {
        ULONG got = 0U;
        APIRET rc = DosRead(handle, bytes + offset, len - offset, &got);
        if (rc != NO_ERROR || got == 0U)
            return REX_FALSE;
        offset += got;
    }
    return REX_TRUE;
}

static rex_bool write_exact(HFILE handle, const void *data, ULONG len)
{
    const char *bytes = (const char *)data;
    ULONG offset = 0U;

    while (offset < len) {
        ULONG written = 0U;
        APIRET rc = DosWrite(handle, (void *)(bytes + offset), len - offset, &written);
        if (rc != NO_ERROR || written == 0U)
            return REX_FALSE;
        offset += written;
    }
    return REX_TRUE;
}

static rex_bool text_equal_ci(const char *left, const char *right)
{
    while (*left != '\0' && *right != '\0') {
        char a = *left;
        char b = *right;
        if (a >= 'A' && a <= 'Z')
            a = (char)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z')
            b = (char)(b - 'A' + 'a');
        if (a != b)
            return REX_FALSE;
        ++left;
        ++right;
    }
    return *left == '\0' && *right == '\0';
}

static rex_bool shell_is_cmd(const char *shell)
{
    const char *base = shell;
    const char *cursor;

    for (cursor = shell; *cursor != '\0'; ++cursor) {
        if (*cursor == '\\' || *cursor == '/' || *cursor == ':')
            base = cursor + 1;
    }
    return text_equal_ci(base, "cmd") || text_equal_ci(base, "cmd.exe")
        || text_equal_ci(base, "cmd32") || text_equal_ci(base, "cmd32.exe")
        || text_equal_ci(base, "4os2") || text_equal_ci(base, "4os2.exe");
}

static void helper_failure(HFILE status, const char *message)
{
    char buffer[256];
    ULONG written = 0U;
    int length;

    length = snprintf(buffer, sizeof(buffer), "E%s", message);
    if (length < 0)
        length = 0;
    if (length >= (int)sizeof(buffer))
        length = (int)sizeof(buffer) - 1;
    {
        APIRET rc = DosWrite(status, buffer, (ULONG)length, &written);
        if (rc != NO_ERROR || written != (ULONG)length)
            log_os2_failure(__FILE__, __LINE__, "DosWrite", rc, written);
    }
}

/* OS/2 CRT argument quoting: double quotes group, \" is a literal quote. */
static size_t quoted_argument_size(const char *text)
{
    size_t size = 2U;
    size_t backslashes = 0U;

    for (; *text != '\0'; ++text) {
        if (*text == '\\') {
            ++backslashes;
            continue;
        }
        if (*text == '"')
            size += backslashes * 2U + 2U;
        else
            size += backslashes + 1U;
        backslashes = 0U;
    }
    return size + backslashes * 2U;
}

static char *write_quoted_argument(char *out, const char *text)
{
    size_t backslashes = 0U;

    *out++ = '"';
    for (; *text != '\0'; ++text) {
        if (*text == '\\') {
            ++backslashes;
            continue;
        }
        if (*text == '"') {
            while (backslashes > 0U) {
                *out++ = '\\';
                *out++ = '\\';
                --backslashes;
            }
            *out++ = '\\';
            *out++ = '"';
        } else {
            while (backslashes > 0U) {
                *out++ = '\\';
                --backslashes;
            }
            *out++ = *text;
        }
    }
    while (backslashes > 0U) {
        *out++ = '\\';
        *out++ = '\\';
        --backslashes;
    }
    *out++ = '"';
    return out;
}

static char *build_child_command(
    const char *shell,
    int cmd_shell,
    int login,
    const char *command
)
{
    const char *prefix[2];
    int prefix_count = 0;
    int index;
    size_t shell_len = strlen(shell);
    size_t command_size;
    size_t length;
    char *buffer;
    char *cursor;

    if (cmd_shell) {
        prefix[prefix_count++] = "/c";
        command_size = strlen(command);
    } else {
        if (login)
            prefix[prefix_count++] = "-l";
        prefix[prefix_count++] = "-c";
        /* sh -c receives exactly one argument, so quote the command. */
        command_size = quoted_argument_size(command);
    }

    length = shell_len + 1U + 2U + 1U + command_size;
    for (index = 0; index < prefix_count; ++index) {
        length += strlen(prefix[index]);
        if (index != 0)
            ++length;
    }
    buffer = (char *)malloc(length);
    if (buffer == NULL)
        return NULL;
    memcpy(buffer, shell, shell_len + 1U);
    cursor = buffer + shell_len + 1U;
    for (index = 0; index < prefix_count; ++index) {
        size_t part = strlen(prefix[index]);
        if (index != 0)
            *cursor++ = ' ';
        memcpy(cursor, prefix[index], part);
        cursor += part;
    }
    *cursor++ = ' ';
    if (cmd_shell) {
        memcpy(cursor, command, command_size);
        cursor += command_size;
    } else {
        cursor = write_quoted_argument(cursor, command);
    }
    *cursor++ = '\0';
    *cursor = '\0';
    return buffer;
}

int rex_spawn_helper(int argc, char **argv)
{
    rex_helper_request request;
    HFILE request_read = REX_OS2_NO_HANDLE;
    HFILE stdin_read = REX_OS2_NO_HANDLE;
    HFILE output_write = REX_OS2_NO_HANDLE;
    HFILE status_write = REX_OS2_NO_HANDLE;
    char *payload = NULL;
    char *workdir;
    char *shell;
    char *command;
    char *child_command = NULL;
    int child_pid = -1;
    int child_status = 0;
    int exit_code = 1;
    RESULTCODES child_codes;
    PTIB tib;
    PPIB pib;
    char *child_env = NULL;
    APIRET rc;

    if (argc != 6)
        return 1;
    request_read = (HFILE)atoi(argv[2]);
    stdin_read = (HFILE)atoi(argv[3]);
    output_write = (HFILE)atoi(argv[4]);
    status_write = (HFILE)atoi(argv[5]);
    if (!read_exact(request_read, &request, (ULONG)sizeof(request))) {
        helper_failure(status_write, "cannot read spawn request");
        return 127;
    }
    if (request.workdir_len > REX_OS2_MAX_REQUEST
        || request.shell_len > REX_OS2_MAX_REQUEST
        || request.command_len > REX_OS2_MAX_REQUEST
        || request.workdir_len + request.shell_len + request.command_len
            > REX_OS2_MAX_REQUEST) {
        helper_failure(status_write, "spawn request is too large");
        return 127;
    }
    payload = (char *)malloc(
        (rex_size)(request.workdir_len + request.shell_len + request.command_len + 3U)
    );
    if (payload == NULL) {
        helper_failure(status_write, "spawn request allocation failed");
        return 127;
    }
    if (request.workdir_len != 0U
        && !read_exact(request_read, payload, request.workdir_len)) {
        helper_failure(status_write, "cannot read workdir");
        return 127;
    }
    workdir = payload;
    workdir[request.workdir_len] = '\0';
    shell = payload + request.workdir_len + 1U;
    if (request.shell_len != 0U
        && !read_exact(request_read, shell, request.shell_len)) {
        helper_failure(status_write, "cannot read shell");
        return 127;
    }
    shell[request.shell_len] = '\0';
    command = shell + request.shell_len + 1U;
    if (request.command_len != 0U
        && !read_exact(request_read, command, request.command_len)) {
        helper_failure(status_write, "cannot read command");
        return 127;
    }
    command[request.command_len] = '\0';
    close_handle(&request_read);

    if (dup2(stdin_read, 0) < 0 || dup2(output_write, 1) < 0
        || dup2(output_write, 2) < 0) {
        helper_failure(status_write, "cannot redirect standard handles");
        return 127;
    }
    if (stdin_read != REX_OS2_NO_HANDLE && stdin_read > 2)
        close_handle(&stdin_read);
    if (output_write != REX_OS2_NO_HANDLE && output_write > 2)
        close_handle(&output_write);
    set_inheritable(0);
    set_inheritable(1);
    set_inheritable(2);

    if (workdir[0] != '\0') {
        char message[160];
        normalize_workdir(workdir);
        rc = DosSetCurrentDir(workdir);
        if (rc != NO_ERROR) {
            snprintf(
                message,
                sizeof(message),
                "cannot change working directory to %s (error %lu)",
                workdir,
                (unsigned long)rc
            );
            helper_failure(status_write, message);
            return 126;
        }
    }
    if (shell[0] == '\0')
        shell = (char *)"cmd.exe";

    child_command = build_child_command(
        shell,
        shell_is_cmd(shell),
        (request.flags & REX_HELPER_LOGIN) != 0U,
        command
    );
    if (child_command == NULL) {
        free(payload);
        helper_failure(status_write, "child command allocation failed");
        return 127;
    }

    /*
     * OpenWatcom implements exec* on OS/2 as spawn + exit, which would
     * orphan the shell from the daemon. Keep the helper as the shell's
     * parent instead: signal readiness, wait, and forward its exit code.
     * Call DosExecPgm directly so the shell definitely inherits the pipe
     * handles rather than opening a new session.
     */
    set_noinherit(status_write);
    memset(&child_codes, 0, sizeof(child_codes));
    rc = DosGetInfoBlocks(&tib, &pib);
    if (rc == NO_ERROR)
        child_env = build_child_environment(pib);
    rc = DosExecPgm(
        NULL,
        0,
        EXEC_ASYNCRESULT,
        child_command,
        child_env,
        &child_codes,
        shell
    );
    free(child_env);
    free(child_command);
    free(payload);
    payload = NULL;
    if (rc != NO_ERROR) {
        char message[128];
        snprintf(message, sizeof(message), "cannot start shell (error %lu)", (unsigned long)rc);
        helper_failure(status_write, message);
        return 127;
    }
    child_pid = (int)child_codes.codeTerminate;
    if (child_pid <= 0) {
        helper_failure(status_write, "shell start returned no process");
        return 127;
    }
    {
        ULONG written = 0U;
        APIRET write_rc = DosWrite(status_write, "K", 1U, &written);
        if (write_rc != NO_ERROR || written != 1U) {
            kill_process_tree((PID)child_pid);
            cwait(&child_status, child_pid, WAIT_CHILD);
            return 127;
        }
    }
    close_handle(&status_write);
    if (close(0) != 0)
        log_os2_failure(__FILE__, __LINE__, "close(0)", (APIRET)errno, 0UL);
    if (close(1) != 0)
        log_os2_failure(__FILE__, __LINE__, "close(1)", (APIRET)errno, 1UL);
    if (close(2) != 0)
        log_os2_failure(__FILE__, __LINE__, "close(2)", (APIRET)errno, 2UL);
    if (cwait(&child_status, child_pid, WAIT_CHILD) < 0)
        child_status = 1 << 8;
    exit_code = (child_status & 0xFF) == 0 ? ((child_status >> 8) & 0xFF) : 1;
    DosExit(EXIT_PROCESS, (ULONG)exit_code);
    return exit_code;
}

static rex_bool own_module_path(char *path, rex_size capacity, rex_error *err)
{
    PTIB tib;
    PPIB pib;
    APIRET rc;

    rc = DosGetInfoBlocks(&tib, &pib);
    if (rc != NO_ERROR) {
        rex_error_set(err, REX_ERR_IO, "cannot query the daemon module");
        return REX_FALSE;
    }
    rc = DosQueryModuleName((HMODULE)pib->pib_hmte, (ULONG)capacity, path);
    if (rc != NO_ERROR) {
        rex_error_set(err, REX_ERR_IO, "cannot query the daemon executable path");
        return REX_FALSE;
    }
    return REX_TRUE;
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
    *tid = _beginthread(spawn_watchdog, NULL, REX_OS2_THREAD_STACK, watch);
    if (*tid == -1) {
        close_event(*done);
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
    post_event(done);
    thread = (TID)tid;
    wait_thread(&thread);
    close_event(done);
}

typedef struct {
    HPIPE server;
    APIRET rc;
    HEV done;
    HEV started;
} np_connect_state;

static void np_connect_thread(void *argument)
{
    np_connect_state *state = (np_connect_state *)argument;

    post_event(state->started);
    state->rc = DosConnectNPipe(state->server);
    post_event(state->done);
    _endthread();
}

typedef struct {
    char name[REX_OS2_PIPE_NAME_BYTES];
    HFILE client;
    APIRET rc;
    HEV done;
} np_client_state;

static void np_client_thread(void *argument)
{
    np_client_state *state = (np_client_state *)argument;
    ULONG action = 0U;
    int attempt;

    for (attempt = 0; attempt < 1000; ++attempt) {
        state->rc = DosOpen(
            state->name,
            &state->client,
            &action,
            0UL,
            FILE_NORMAL,
            OPEN_ACTION_OPEN_IF_EXISTS,
            OPEN_SHARE_DENYNONE | OPEN_ACCESS_READWRITE,
            0UL
        );
        if (state->rc == NO_ERROR)
            break;
        if (state->rc != ERROR_PIPE_BUSY && state->rc != ERROR_PIPE_NOT_CONNECTED)
            break;
        DosSleep(1U);
    }
    post_event(state->done);
    _endthread();
}

static void make_pipe_name(
    char *buffer,
    rex_size capacity,
    rex_port *port,
    rex_u64 token,
    ULONG sequence,
    const char *suffix
)
{
    PTIB tib;
    PPIB pib;
    ULONG pid = 0U;

    if (DosGetInfoBlocks(&tib, &pib) == NO_ERROR)
        pid = pib->pib_ulpid;
    snprintf(
        buffer,
        capacity,
        "\\pipe\\c89-%08lx-%08lx%08lx-%08lx-%08lx-%s",
        (unsigned long)pid,
        (unsigned long)(token >> 32U),
        (unsigned long)token,
        (unsigned long)port,
        sequence,
        suffix
    );
}

static rex_result create_named_pipe(
    const char *name,
    ULONG access,
    ULONG buffer_size,
    HPIPE *server_out,
    HFILE *client_out,
    rex_error *err
)
{
    HPIPE server = 0U;
    HFILE client = REX_OS2_NO_HANDLE;
    HEV done = 0U;
    HEV started = 0U;
    HEV client_done = 0U;
    np_connect_state state;
    np_client_state client_state;
    TID thread;
    TID client_thread;
    APIRET rc;
    int tid;
    int client_tid;

    rc = DosCreateNPipe(
        (char *)name,
        &server,
        access | NP_NOINHERIT,
        NP_WAIT | NP_TYPE_BYTE | NP_READMODE_BYTE | 1U,
        buffer_size,
        buffer_size,
        0UL
    );
    if (rc != NO_ERROR) {
        snprintf(
            port_error_text,
            sizeof(port_error_text),
            "cannot create named pipe (error %lu)",
            (unsigned long)rc
        );
        rex_error_set(err, REX_ERR_IO, port_error_text);
        return REX_ERR_IO;
    }
    rc = DosCreateEventSem(NULL, &done, 0UL, FALSE);
    if (rc != NO_ERROR) {
        close_handle((HFILE *)&server);
        snprintf(
            port_error_text,
            sizeof(port_error_text),
            "cannot create named pipe event (error %lu)",
            (unsigned long)rc
        );
        rex_error_set(err, REX_ERR_IO, port_error_text);
        return REX_ERR_IO;
    }
    rc = DosCreateEventSem(NULL, &started, 0UL, FALSE);
    if (rc != NO_ERROR) {
        close_event(done);
        close_handle((HFILE *)&server);
        rex_error_set(err, REX_ERR_IO, "cannot create the named pipe start event");
        return REX_ERR_IO;
    }
    rc = DosCreateEventSem(NULL, &client_done, 0UL, FALSE);
    if (rc != NO_ERROR) {
        close_event(started);
        close_event(done);
        close_handle((HFILE *)&server);
        rex_error_set(err, REX_ERR_IO, "cannot create the named pipe client event");
        return REX_ERR_IO;
    }
    memset(&state, 0, sizeof(state));
    state.server = server;
    state.done = done;
    state.started = started;
    memset(&client_state, 0, sizeof(client_state));
    strncpy(client_state.name, name, sizeof(client_state.name) - 1U);
    client_state.client = REX_OS2_NO_HANDLE;
    client_state.done = client_done;
    tid = _beginthread(np_connect_thread, NULL, REX_OS2_THREAD_STACK, &state);
    if (tid == -1) {
        close_event(started);
        close_event(client_done);
        close_event(done);
        close_handle((HFILE *)&server);
        rex_error_set(err, REX_ERR_IO, "cannot start named pipe threads");
        return REX_ERR_IO;
    }
    rc = DosWaitEventSem(started, 5000UL);
    close_event(started);
    if (rc != NO_ERROR) {
        close_event(client_done);
        close_event(done);
        close_handle((HFILE *)&server);
        thread = (TID)tid;
        wait_thread(&thread);
        rex_error_set(err, REX_ERR_IO, "named pipe connect thread did not start");
        return REX_ERR_IO;
    }
    client_tid = _beginthread(
        np_client_thread,
        NULL,
        REX_OS2_THREAD_STACK,
        &client_state
    );
    if (client_tid == -1) {
        close_event(client_done);
        close_event(done);
        close_handle((HFILE *)&server);
        thread = (TID)tid;
        wait_thread(&thread);
        rex_error_set(err, REX_ERR_IO, "cannot start named pipe threads");
        return REX_ERR_IO;
    }
    rc = DosWaitEventSem(client_done, 5000UL);
    if (rc != NO_ERROR || client_state.rc != NO_ERROR
        || client_state.client == REX_OS2_NO_HANDLE) {
        close_handle((HFILE *)&server);
        client_thread = (TID)client_tid;
        wait_thread(&client_thread);
        thread = (TID)tid;
        wait_thread(&thread);
        close_event(client_done);
        close_event(done);
        snprintf(
            port_error_text,
            sizeof(port_error_text),
            "cannot open named pipe client (error %lu/%lu)",
            (unsigned long)rc,
            (unsigned long)client_state.rc
        );
        rex_error_set(err, REX_ERR_IO, port_error_text);
        return REX_ERR_IO;
    }
    client = client_state.client;
    rc = DosWaitEventSem(done, 5000UL);
    if (rc != NO_ERROR || state.rc != NO_ERROR) {
        close_handle(&client);
        close_handle((HFILE *)&server);
        thread = (TID)tid;
        wait_thread(&thread);
        close_event(client_done);
        close_event(done);
        snprintf(
            port_error_text,
            sizeof(port_error_text),
            "cannot connect named pipe (error %lu/%lu)",
            (unsigned long)rc,
            (unsigned long)state.rc
        );
        rex_error_set(err, REX_ERR_IO, port_error_text);
        return REX_ERR_IO;
    }
    close_event(client_done);
    close_event(done);
    rc = DosSetNPHState(server, NP_NOWAIT);
    if (rc != NO_ERROR) {
        close_handle(&client);
        close_handle((HFILE *)&server);
        snprintf(
            port_error_text,
            sizeof(port_error_text),
            "cannot set named pipe nonblocking (error %lu)",
            (unsigned long)rc
        );
        rex_error_set(err, REX_ERR_IO, port_error_text);
        return REX_ERR_IO;
    }
    *server_out = server;
    *client_out = client;
    return REX_OK;
}

static rex_result spawn_helper(
    rex_port *port,
    const rex_spawn_req *req,
    rex_u64 token,
    PID *pid_out,
    HFILE *stdin_write_out,
    HFILE *output_read_out,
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
    ULONG sequence;
    char module[CCHMAXPATH];
    char object[CCHMAXPATH];
    char arguments[CCHMAXPATH + 128];
    char status[256];
    const char *shell;
    const char *workdir;
    const char *command;
    RESULTCODES result_codes;
    PTIB tib;
    PPIB pib;
    APIRET rc;
    ULONG got = 0U;
    ULONG status_len = 0U;
    rex_bool locked = REX_FALSE;
    spawn_watch watch;
    HEV watch_done = 0U;
    int watch_tid = -1;
    int watch_started = SPAWN_WATCH_DISABLED;
    rex_result result = REX_ERR_IO;

    shell = (req->shell != NULL && req->shell[0] != '\0') ? req->shell : getenv("COMSPEC");
    if (shell == NULL || shell[0] == '\0')
        shell = "cmd.exe";
    workdir = (req->workdir != NULL) ? req->workdir : "";
    command = (req->command != NULL) ? req->command : "";

    rc = DosRequestMutexSem(port->spawn_mutex, SEM_INDEFINITE_WAIT);
    if (rc != NO_ERROR) {
        snprintf(
            port_error_text,
            sizeof(port_error_text),
            "cannot lock the spawn gate (error %lu)",
            (unsigned long)rc
        );
        rex_error_set(err, REX_ERR_IO, port_error_text);
        return REX_ERR_IO;
    }
    locked = REX_TRUE;
    if (!own_module_path(module, sizeof(module), err))
        goto done;
    rc = DosCreatePipe(&request_read, &request_write, REX_OS2_PIPE_BYTES);
    if (rc == NO_ERROR)
        rc = DosCreatePipe(&status_read, &status_write, REX_OS2_PIPE_BYTES);
    if (rc != NO_ERROR) {
        snprintf(
            port_error_text,
            sizeof(port_error_text),
            "cannot create OS/2 process pipes (error %lu)",
            (unsigned long)rc
        );
        rex_error_set(err, REX_ERR_IO, port_error_text);
        goto done;
    }
    sequence = ++port->spawn_sequence;
    make_pipe_name(stdin_name, sizeof(stdin_name), port, token, sequence, "in");
    make_pipe_name(output_name, sizeof(output_name), port, token, sequence, "out");
    result = create_named_pipe(
        stdin_name,
        NP_ACCESS_DUPLEX,
        REX_OS2_PIPE_BYTES,
        &stdin_server,
        &stdin_client,
        err
    );
    if (result != REX_OK)
        goto done;
    result = create_named_pipe(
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
    set_inheritable(request_read);
    set_inheritable(status_write);
    set_noinherit(request_write);
    set_noinherit(status_read);

    memset(arguments, 0, sizeof(arguments));
    if (strlen(module) + 1U >= sizeof(arguments)) {
        rex_error_set(err, REX_ERR_INVALID, "daemon executable path is too long");
        result = REX_ERR_INVALID;
        goto done;
    }
    memcpy(arguments, module, strlen(module) + 1U);
    snprintf(
        arguments + strlen(module) + 1U,
        sizeof(arguments) - strlen(module) - 1U,
        "--spawn-helper %d %d %d %d",
        (int)request_read,
        (int)stdin_client,
        (int)output_client,
        (int)status_write
    );
    memset(object, 0, sizeof(object));
    memset(&result_codes, 0, sizeof(result_codes));
    rc = DosGetInfoBlocks(&tib, &pib);
    if (rc != NO_ERROR) {
        rex_error_set(err, REX_ERR_IO, "cannot query the daemon environment");
        goto done;
    }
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
        snprintf(
            spawn_error_text,
            sizeof(spawn_error_text),
            "cannot start the OS/2 spawn helper (error %lu)",
            (unsigned long)rc
        );
        rex_error_set(err, REX_ERR_IO, spawn_error_text);
        goto done;
    }
    *pid_out = (PID)result_codes.codeTerminate;
    close_handle(&request_read);
    close_handle(&stdin_client);
    close_handle(&output_client);
    close_handle(&status_write);
    release_mutex(port->spawn_mutex);
    locked = REX_FALSE;
    memset(&watch, 0, sizeof(watch));
    watch_started = start_spawn_watch(
        &watch,
        *pid_out,
        &watch_done,
        &watch_tid,
        req->spawn_timeout_ms
    );
    if (watch_started == SPAWN_WATCH_FAILED) {
        rex_error_set(err, REX_ERR_IO, "cannot start the spawn watchdog");
        kill_process_tree(*pid_out);
        reap_pid(*pid_out);
        goto done;
    }

    memset(&request, 0, sizeof(request));
    request.workdir_len = (ULONG)strlen(workdir);
    request.shell_len = (ULONG)strlen(shell);
    request.command_len = (ULONG)strlen(command);
    request.flags = req->login ? REX_HELPER_LOGIN : 0U;
    if (!write_exact(request_write, &request, (ULONG)sizeof(request))
        || (request.workdir_len != 0U
            && !write_exact(request_write, workdir, request.workdir_len))
        || (request.shell_len != 0U && !write_exact(request_write, shell, request.shell_len))
        || (request.command_len != 0U
            && !write_exact(request_write, command, request.command_len))) {
        rex_error_set(err, REX_ERR_IO, "cannot send the OS/2 spawn request");
        kill_process_tree(*pid_out);
        reap_pid(*pid_out);
        goto done;
    }
    close_handle(&request_write);

    if (DosRead(status_read, status, 1U, &got) != NO_ERROR || got == 0U) {
        if (watch.timed_out) {
            rex_error_set(err, REX_ERR_TIMEOUT, "shell start timed out");
            result = REX_ERR_TIMEOUT;
        } else {
            rex_error_set(err, REX_ERR_INVALID, "spawn helper exited before starting the shell");
            result = REX_ERR_INVALID;
        }
        kill_process_tree(*pid_out);
        reap_pid(*pid_out);
        goto done;
    }
    status_len = 1U;
    if (status[0] != 'K') {
        for (;;) {
            if (status_len >= sizeof(status))
                break;
            if (DosRead(
                    status_read,
                    status + status_len,
                    (ULONG)(sizeof(status) - status_len),
                    &got
                )
                != NO_ERROR
                || got == 0U)
                break;
            status_len += got;
        }
        status[(status_len < (ULONG)sizeof(status))
            ? status_len
            : (ULONG)sizeof(status) - 1U] = '\0';
        rex_error_set(
            err,
            REX_ERR_INVALID,
            status[0] == 'E' ? status + 1 : status
        );
        result = REX_ERR_INVALID;
        kill_process_tree(*pid_out);
        reap_pid(*pid_out);
        goto done;
    }
    close_handle(&status_read);
    if (watch.timed_out) {
        rex_error_set(err, REX_ERR_TIMEOUT, "shell start timed out");
        kill_process_tree(*pid_out);
        reap_pid(*pid_out);
        goto done;
    }
    *stdin_write_out = stdin_write;
    *output_read_out = output_read;
    stdin_write = REX_OS2_NO_HANDLE;
    output_read = REX_OS2_NO_HANDLE;
    result = REX_OK;

done:
    stop_spawn_watch(&watch, watch_done, watch_tid, watch_started);
    close_handle(&request_read);
    close_handle(&request_write);
    close_handle(&stdin_client);
    close_handle(&output_client);
    close_handle(&stdin_write);
    close_handle(&output_read);
    if (stdin_server != 0U)
        close_handle((HFILE *)&stdin_server);
    if (output_server != 0U)
        close_handle((HFILE *)&output_server);
    close_handle(&status_read);
    close_handle(&status_write);
    if (locked)
        release_mutex(port->spawn_mutex);
    return result;
}

static rex_bool ensure_events(rex_port *port, rex_error *err)
{
    rex_size capacity;
    rex_event *events;

    if (port->head == port->count) {
        port->head = 0U;
        port->count = 0U;
    }
    if (port->count < port->capacity)
        return REX_TRUE;
    if (port->head > 0U) {
        memmove(
            port->events,
            port->events + port->head,
            (port->count - port->head) * sizeof(*port->events)
        );
        port->count -= port->head;
        port->head = 0U;
        if (port->count < port->capacity)
            return REX_TRUE;
    }
    capacity = (port->capacity == 0U) ? 8U : port->capacity * 2U;
    events = (rex_event *)realloc(port->events, capacity * sizeof(*events));
    if (events == NULL) {
        rex_error_set(err, REX_ERR_NOMEM, "port event allocation failed");
        return REX_FALSE;
    }
    port->events = events;
    port->capacity = capacity;
    return REX_TRUE;
}

rex_result rex_port_open(rex_port **out, rex_error *err)
{
    rex_port *port;
    APIRET rc;

    if (out == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid port output");
        return REX_ERR_INVALID;
    }
    port = (rex_port *)calloc(1U, sizeof(*port));
    if (port == NULL) {
        rex_error_set(err, REX_ERR_NOMEM, "port allocation failed");
        return REX_ERR_NOMEM;
    }
    rc = DosCreateMutexSem(NULL, &port->mutex, 0UL, FALSE);
    if (rc != NO_ERROR) {
        free(port);
        snprintf(
            port_error_text,
            sizeof(port_error_text),
            "cannot create OS/2 port mutex (error %lu)",
            (unsigned long)rc
        );
        rex_error_set(err, REX_ERR_IO, port_error_text);
        return REX_ERR_IO;
    }
    rc = DosCreateMutexSem(NULL, &port->spawn_mutex, 0UL, FALSE);
    if (rc != NO_ERROR) {
        close_mutex(port->mutex);
        free(port);
        snprintf(
            port_error_text,
            sizeof(port_error_text),
            "cannot create OS/2 spawn mutex (error %lu)",
            (unsigned long)rc
        );
        rex_error_set(err, REX_ERR_IO, port_error_text);
        return REX_ERR_IO;
    }
    port->spawn_handle_valid = REX_TRUE;
    rc = DosCreateEventSem(NULL, &port->wake, 0UL, FALSE);
    if (rc != NO_ERROR) {
        close_mutex(port->spawn_mutex);
        close_mutex(port->mutex);
        free(port);
        snprintf(
            port_error_text,
            sizeof(port_error_text),
            "cannot create OS/2 port event (error %lu)",
            (unsigned long)rc
        );
        rex_error_set(err, REX_ERR_IO, port_error_text);
        return REX_ERR_IO;
    }
    port->handles_valid = REX_TRUE;
    port->level = REX_LOG_INFO;
    rex_stop_flag = 0;
    if (signal(SIGTERM, stop_handler) == SIG_ERR)
        log_os2_failure(__FILE__, __LINE__, "signal(SIGTERM)", (APIRET)errno, 0UL);
    if (signal(SIGINT, stop_handler) == SIG_ERR)
        log_os2_failure(__FILE__, __LINE__, "signal(SIGINT)", (APIRET)errno, 0UL);
    *out = port;
    return REX_OK;
}

void rex_port_close(rex_port *port)
{
    if (port == NULL)
        return;
    if (port->handles_valid)
        close_event(port->wake);
    if (port->spawn_handle_valid)
        close_mutex(port->spawn_mutex);
    if (port->handles_valid)
        close_mutex(port->mutex);
    free(port->events);
    free(port);
}

const char *rex_port_name(const rex_port *port)
{
    REX_UNUSED(port);
    return "os2";
}

rex_result rex_port_self_path(char *path, rex_size capacity, rex_error *err)
{
    if (path == NULL || capacity == 0U) {
        rex_error_set(err, REX_ERR_INVALID, "invalid self path buffer");
        return REX_ERR_INVALID;
    }
    if (!own_module_path(path, capacity, err))
        return (err != NULL && err->code != REX_OK) ? err->code : REX_ERR_IO;
    return REX_OK;
}

rex_u64 rex_port_now_ms(rex_port *port)
{
    ULONG ms;

    REX_UNUSED(port);
    ms = 0U;
    {
        APIRET rc = DosQuerySysInfo(
            QSV_MS_COUNT,
            QSV_MS_COUNT,
            &ms,
            (ULONG)sizeof(ms)
        );
        if (rc != NO_ERROR)
            log_os2_failure(__FILE__, __LINE__, "DosQuerySysInfo", rc, 0UL);
    }
    return (rex_u64)ms;
}

void rex_port_set_log_level(rex_port *port, rex_log_level level)
{
    if (port != NULL)
        port->level = level;
}

void rex_port_set_block_pool(rex_port *port, rex_block_pool *pool)
{
    if (port != NULL)
        port->blocks = pool;
}

rex_result rex_port_post_event(rex_port *port, const rex_event *event, rex_error *err)
{
    APIRET rc;

    if (port == NULL || event == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid event post");
        return REX_ERR_INVALID;
    }
    rc = DosRequestMutexSem(port->mutex, SEM_INDEFINITE_WAIT);
    if (rc != NO_ERROR) {
        snprintf(
            port_error_text,
            sizeof(port_error_text),
            "cannot lock OS/2 port mutex (error %lu)",
            (unsigned long)rc
        );
        rex_error_set(err, REX_ERR_IO, port_error_text);
        return REX_ERR_IO;
    }
#if defined(REX_OS2_TEST)
    if (event->type == REX_EVENT_OUTPUT && port->fail_output_posts != 0U) {
        --port->fail_output_posts;
        release_mutex(port->mutex);
        rex_error_set(err, REX_ERR_NOMEM, "injected output event allocation failure");
        return REX_ERR_NOMEM;
    }
#endif
    if (!ensure_events(port, err)) {
        release_mutex(port->mutex);
        return REX_ERR_NOMEM;
    }
    port->events[port->count] = *event;
    ++port->count;
    release_mutex(port->mutex);
    post_event(port->wake);
    return REX_OK;
}

#if defined(REX_OS2_TEST)
void rex_port_test_fail_output_posts(rex_port *port, unsigned count)
{
    if (port == NULL)
        return;
    if (DosRequestMutexSem(port->mutex, SEM_INDEFINITE_WAIT) == NO_ERROR) {
        port->fail_output_posts = count;
        release_mutex(port->mutex);
    }
}
#endif

void rex_port_wake(rex_port *port)
{
    if (port != NULL && port->handles_valid)
        post_event(port->wake);
}

int rex_port_stop_requested(const rex_port *port)
{
    REX_UNUSED(port);
    return rex_stop_flag != 0;
}

void rex_proc_output_advance(rex_proc *proc, rex_u64 submitted_offset)
{
    rex_u64 limit;

    if (proc == NULL)
        return;
    if (DosRequestMutexSem(proc->mutex, SEM_INDEFINITE_WAIT) != NO_ERROR)
        return;
    if (proc->output_window_bytes != 0U) {
        if (submitted_offset > (rex_u64)-1 - proc->output_window_bytes)
            limit = (rex_u64)-1;
        else
            limit = submitted_offset + proc->output_window_bytes;
        if (limit > proc->output_limit)
            proc->output_limit = limit;
    }
    release_mutex(proc->mutex);
}

void rex_proc_output_consumed(rex_proc *proc, rex_size len)
{
    if (proc == NULL)
        return;
    if (DosRequestMutexSem(proc->mutex, SEM_INDEFINITE_WAIT) != NO_ERROR)
        return;
    if (proc->output_pending >= (rex_u64)len)
        proc->output_pending -= (rex_u64)len;
    else
        proc->output_pending = 0U;
    release_mutex(proc->mutex);
}

rex_bool rex_proc_output_failed(rex_proc *proc)
{
    rex_bool failed;

    if (proc == NULL)
        return REX_FALSE;
    if (DosRequestMutexSem(proc->mutex, SEM_INDEFINITE_WAIT) != NO_ERROR)
        return REX_FALSE;
    failed = proc->capture_failed && proc->output_pending == 0U;
    release_mutex(proc->mutex);
    return failed;
}

static rex_bool proc_capture_failed(rex_proc *proc)
{
    rex_bool failed;

    if (DosRequestMutexSem(proc->mutex, SEM_INDEFINITE_WAIT) != NO_ERROR)
        return REX_TRUE;
    failed = proc->capture_failed;
    release_mutex(proc->mutex);
    return failed;
}

static rex_size proc_output_budget(rex_proc *proc, rex_size capacity)
{
    rex_u64 available;

    if (DosRequestMutexSem(proc->mutex, SEM_INDEFINITE_WAIT) != NO_ERROR)
        return 0U;
    if (proc->output_window_bytes != 0U) {
        if (proc->output_limit <= proc->output_produced)
            capacity = 0U;
        else {
            available = proc->output_limit - proc->output_produced;
            if (available < (rex_u64)capacity)
                capacity = (rex_size)available;
        }
    }
    release_mutex(proc->mutex);
    return capacity;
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

static rex_bool post_output_bytes(rex_proc *proc, const rex_u8 *data, rex_size len)
{
    rex_size offset = 0U;

    while (offset < len) {
        rex_block *block;
        rex_size chunk;

        if (proc_stopping(proc) || proc_capture_failed(proc))
            return REX_FALSE;
        chunk = proc_output_budget(proc, len - offset);
        if (chunk == 0U) {
            DosSleep(1);
            continue;
        }
        block = rex_block_acquire(proc->port->blocks);
        if (block == NULL) {
            DosSleep(1);
            continue;
        }
        if (chunk > block->cap)
            chunk = block->cap;
        memcpy(block->data, data + offset, chunk);
        block->len = chunk;
        if (!post_proc_event(proc, REX_EVENT_OUTPUT, block, chunk, 0, 0, REX_OK))
            return REX_FALSE;
        offset += chunk;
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
        rex_log_flush(proc->port, &line);
    }
}

static rex_bool post_reader_eof(rex_proc *proc)
{
    rex_buf output;
    rex_bool fallback = REX_FALSE;
    rex_result encode_result;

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
        post_proc_event(proc, REX_EVENT_ERROR, NULL, 0U, 0, 0, encode_result);
        return REX_FALSE;
    }
    if (output.len != 0U
        && !post_output_bytes(proc, output.data, output.len)) {
        rex_buf_free(&output);
        return REX_FALSE;
    }
    rex_buf_free(&output);
    return post_proc_event(proc, REX_EVENT_OUTPUT_EOF, NULL, 0U, 0, 0, REX_OK);
}

static rex_bool proc_stdin_abort(rex_proc *proc)
{
    rex_bool abort = REX_FALSE;

    if (DosRequestMutexSem(proc->mutex, SEM_INDEFINITE_WAIT) == NO_ERROR) {
        abort = proc->stdin_abort;
        release_mutex(proc->mutex);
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
        rc = DosWrite(
            proc->stdin_write,
            (void *)(bytes + offset),
            len - offset,
            &written
        );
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

static void reader_main(void *argument)
{
#if defined(REX_PLATFORM_OS2)
    EXCEPTIONREGISTRATIONRECORD crash_record;
#endif
    rex_proc *proc = (rex_proc *)argument;
    rex_bool eof_reported = REX_FALSE;
    rex_bool output_failed = REX_FALSE;
    rex_bool finish_selected = REX_FALSE;
    rex_bool finish_snapshot = REX_FALSE;
    rex_size finish_remaining = 0U;

#if defined(REX_PLATFORM_OS2)
    rex_crash_install(&crash_record);
#endif
    for (;;) {
        rex_block *block = NULL;
        ULONG got = 0U;
        APIRET rc;

        while (block == NULL && !proc_stopping(proc)) {
            block = rex_block_acquire(proc->port->blocks);
            if (block == NULL)
                DosSleep(1);
        }
        if (block == NULL)
            break;
        {
            ULONG actual = 0U;
            ULONG pipe_state = 0U;
            AVAILDATA avail;
            rex_size limit;

            if (!finish_selected && proc_output_finish(proc))
                finish_selected = REX_TRUE;
            if (finish_selected && finish_snapshot && finish_remaining == 0U) {
                rex_block_release(proc->port->blocks, block);
                if (post_reader_eof(proc))
                    eof_reported = REX_TRUE;
                else
                    output_failed = REX_TRUE;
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
                rex_block_release(proc->port->blocks, block);
                if (rc == ERROR_BROKEN_PIPE
                    || rc == ERROR_PIPE_NOT_CONNECTED) {
                    if (post_reader_eof(proc))
                        eof_reported = REX_TRUE;
                    else
                        output_failed = REX_TRUE;
                } else {
                    post_proc_event(
                        proc,
                        REX_EVENT_ERROR,
                        NULL,
                        0U,
                        0,
                        0,
                        REX_ERR_IO
                    );
                    output_failed = REX_TRUE;
                }
                break;
            }
            if (avail.cbpipe == 0U) {
                rex_block_release(proc->port->blocks, block);
                if (finish_selected) {
                    if (post_reader_eof(proc))
                        eof_reported = REX_TRUE;
                    else
                        output_failed = REX_TRUE;
                    break;
                }
                if (pipe_state == NP_STATE_DISCONNECTED
                    || pipe_state == NP_STATE_CLOSING) {
                    if (post_reader_eof(proc))
                        eof_reported = REX_TRUE;
                    else
                        output_failed = REX_TRUE;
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
            limit = proc_output_budget(proc, limit);
            if (limit == 0U) {
                rex_block_release(proc->port->blocks, block);
                DosSleep(1U);
                continue;
            }
            rc = DosRead(
                proc->output_read,
                block->data,
                (ULONG)limit,
                &got
            );
        }
        if (rc == NO_ERROR && got != 0U) {
            if (finish_selected && finish_remaining >= (rex_size)got)
                finish_remaining -= (rex_size)got;
            if (proc->encoding == NULL
                || (proc->output_carry.len == 0U
                    && (rex_encoding_is_identity(proc->encoding)
                        || output_all_ascii(block->data, (rex_size)got)))) {
                block->len = (rex_size)got;
                if (!post_proc_event(
                        proc,
                        REX_EVENT_OUTPUT,
                        block,
                        block->len,
                        0,
                        0,
                        REX_OK
                    )) {
                    output_failed = REX_TRUE;
                    break;
                }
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
                rex_block_release(proc->port->blocks, block);
                if (fallback)
                    log_encoding_fallback(proc);
                if (encode_result != REX_OK) {
                    post_proc_event(proc, REX_EVENT_ERROR, NULL, 0U, 0, 0, encode_result);
                    rex_buf_free(&output);
                    output_failed = REX_TRUE;
                    break;
                }
                if (!post_output_bytes(proc, output.data, output.len)) {
                    rex_buf_free(&output);
                    output_failed = REX_TRUE;
                    break;
                }
                rex_buf_free(&output);
                continue;
            }
        }
        rex_block_release(proc->port->blocks, block);
        if (rc == NO_ERROR && got == 0U) {
            continue;
        }
        if (rc == ERROR_NO_DATA) {
            continue;
        }
        if (rc == ERROR_BROKEN_PIPE || rc == ERROR_PIPE_NOT_CONNECTED) {
            if (post_reader_eof(proc))
                eof_reported = REX_TRUE;
            else
                output_failed = REX_TRUE;
            break;
        }
        post_proc_event(proc, REX_EVENT_ERROR, NULL, 0U, 0, 0, REX_ERR_IO);
        output_failed = REX_TRUE;
        break;
    }
    if (!eof_reported && !output_failed) {
        if (post_reader_eof(proc))
            eof_reported = REX_TRUE;
        else
            output_failed = REX_TRUE;
    }
    close_handle(&proc->output_read);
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
        rc = DosRequestMutexSem(proc->mutex, SEM_INDEFINITE_WAIT);
        if (rc != NO_ERROR)
            break;
        if (proc->stdin_queue.len != 0U) {
            batch = proc->stdin_queue;
            rex_buf_init(&proc->stdin_queue);
        }
        batch_len = batch.len;
        closed = proc->stdin_closed;
        release_mutex(proc->mutex);

        if (batch_len != 0U) {
            rex_bool ok = write_stdin_pipe(proc, batch.data, (ULONG)batch.len);
            rex_buf_free(&batch);
            post_proc_event(
                proc,
                REX_EVENT_STDIN_DONE,
                NULL,
                0U,
                0,
                0,
                ok ? REX_OK : REX_ERR_IO
            );
            if (!ok)
                closed = REX_TRUE;
        }
        if (proc_stopping(proc) || (closed && batch_len == 0U)) {
            close_handle(&proc->stdin_write);
            post_proc_event(proc, REX_EVENT_STDIN_DONE, NULL, 0U, 0, 0, REX_OK);
            break;
        }
    }
    worker_done(proc);
#if defined(REX_PLATFORM_OS2)
    DosUnsetExceptionHandler(&crash_record);
#endif
    _endthread();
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
    wait->port = proc->port;
    wait->token = proc->token;
    wait->pid = proc->pid;
    wait->proc = proc;
    wait->refs = 2U;
    return wait;
}

static void wait_destroy(rex_wait *wait)
{
    if (wait == NULL)
        return;
    close_mutex(wait->mutex);
    free(wait);
}

static void wait_detach(rex_wait *wait)
{
    rex_bool free_here = REX_FALSE;

    if (wait == NULL)
        return;
    if (DosRequestMutexSem(wait->mutex, SEM_INDEFINITE_WAIT) != NO_ERROR)
        return;
    wait->port = NULL;
    wait->proc = NULL;
    if (wait->refs > 1U)
        --wait->refs;
    else {
        wait->refs = 0U;
        free_here = REX_TRUE;
    }
    release_mutex(wait->mutex);
    if (free_here) {
        close_mutex(wait->mutex);
        free(wait);
    }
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
    int code = 0;
    int signal_number = 0;
    rex_bool free_here = REX_FALSE;
    rex_event event;

#if defined(REX_PLATFORM_OS2)
    rex_crash_install(&crash_record);
#endif

    if (DosRequestMutexSem(wait->mutex, SEM_INDEFINITE_WAIT) != NO_ERROR)
        _endthread();
    pid = wait->pid;
    release_mutex(wait->mutex);

    memset(&result_codes, 0, sizeof(result_codes));
    rc = DosWaitChild(DCWA_PROCESS, DCWW_WAIT, &result_codes, &waited, pid);
    if (rc != NO_ERROR) {
        code = 1;
    } else if (result_codes.codeTerminate == TC_EXIT) {
        code = (int)result_codes.codeResult;
    } else if (result_codes.codeTerminate == TC_KILLPROCESS) {
        signal_number = 9;
    } else {
        code = 1;
    }

    memset(&event, 0, sizeof(event));
    event.type = REX_EVENT_EXIT;
    event.code = code;
    event.signal = signal_number;
    event.result = REX_OK;

    if (DosRequestMutexSem(wait->mutex, SEM_INDEFINITE_WAIT) == NO_ERROR) {
        rex_proc *proc = wait->proc;

        if (proc != NULL
            && DosRequestMutexSem(proc->mutex, SEM_INDEFINITE_WAIT) == NO_ERROR) {
            proc->pid = 0U;
            release_mutex(proc->mutex);
        }
        event.token = wait->token;
        event.proc = proc;
        if (wait->port != NULL)
            (void)rex_port_post_event(wait->port, &event, NULL);
        if (wait->refs > 1U)
            --wait->refs;
        else {
            wait->refs = 0U;
            free_here = REX_TRUE;
        }
        release_mutex(wait->mutex);
    }

    if (free_here) {
        close_mutex(wait->mutex);
        free(wait);
    }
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
    if (DosRequestMutexSem(proc->mutex, SEM_INDEFINITE_WAIT) != NO_ERROR)
        return REX_FALSE;
    ++proc->workers_running;
    release_mutex(proc->mutex);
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
    rex_port *port,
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

    if (out != NULL)
        *out = NULL;
    if (port == NULL || req == NULL || req->command == NULL || out == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid spawn request");
        return REX_ERR_INVALID;
    }
    if (port->blocks == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "spawn requires the core block pool");
        return REX_ERR_INVALID;
    }
    proc = (rex_proc *)calloc(1U, sizeof(*proc));
    if (proc == NULL) {
        rex_error_set(err, REX_ERR_NOMEM, "process allocation failed");
        return REX_ERR_NOMEM;
    }
    proc->port = port;
    proc->token = token;
    proc->output_window_bytes = req->output_window_bytes;
    proc->output_limit = req->output_window_bytes;
    proc->stdin_write = REX_OS2_NO_HANDLE;
    proc->output_read = REX_OS2_NO_HANDLE;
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
        free(proc);
        return result;
    }
    result = spawn_helper(
        port,
        &converted,
        token,
        &pid,
        &stdin_write,
        &output_read,
        err
    );
    free(converted_command);
    free(converted_workdir);
    free(converted_shell);
    if (result != REX_OK) {
        free(proc);
        return result;
    }
    proc->pid = pid;
    port_log_pid(port, REX_LOG_DEBUG, "proc spawned", (unsigned long)pid);
    proc->stdin_write = stdin_write;
    proc->output_read = output_read;
    rex_buf_init(&proc->stdin_queue);
    rc = DosCreateMutexSem(NULL, &proc->mutex, 0UL, FALSE);
    if (rc != NO_ERROR) {
        kill_process_tree(pid);
        reap_pid(pid);
        close_handle(&proc->stdin_write);
        close_handle(&proc->output_read);
        free(proc);
        rex_error_set(err, REX_ERR_IO, "cannot create the process mutex");
        return REX_ERR_IO;
    }
    rc = DosCreateEventSem(NULL, &proc->stdin_event, 0UL, FALSE);
    if (rc != NO_ERROR) {
        close_mutex(proc->mutex);
        kill_process_tree(pid);
        reap_pid(pid);
        close_handle(&proc->stdin_write);
        close_handle(&proc->output_read);
        free(proc);
        rex_error_set(err, REX_ERR_IO, "cannot create the stdin event");
        return REX_ERR_IO;
    }
    rc = DosCreateEventSem(NULL, &proc->threads_done, 0UL, FALSE);
    if (rc != NO_ERROR) {
        close_event(proc->stdin_event);
        close_mutex(proc->mutex);
        kill_process_tree(pid);
        reap_pid(pid);
        close_handle(&proc->stdin_write);
        close_handle(&proc->output_read);
        free(proc);
        rex_error_set(err, REX_ERR_IO, "cannot create the worker completion event");
        return REX_ERR_IO;
    }
    proc->handles_valid = REX_TRUE;
    rex_buf_init(&proc->output_carry);
    result = rex_encoding_create(&proc->encoding, err);
    if (result != REX_OK) {
        rex_proc_release(proc);
        return result;
    }
    proc->wait = wait_create(proc);
    if (proc->wait == NULL) {
        rex_error_set(err, REX_ERR_NOMEM, "cannot create the wait record");
        close_event(proc->threads_done);
        close_event(proc->stdin_event);
        close_mutex(proc->mutex);
        close_handle(&proc->stdin_write);
        close_handle(&proc->output_read);
        rex_encoding_destroy(proc->encoding);
        kill_process_tree(pid);
        reap_pid(pid);
        free(proc);
        return REX_ERR_NOMEM;
    }
    {
        int waiter_tid = -1;
        if (!start_thread(&waiter_tid, waiter_main, proc->wait)) {
            rex_error_set(err, REX_ERR_IO, "cannot start the wait thread");
            wait_destroy(proc->wait);
            proc->wait = NULL;
            close_event(proc->threads_done);
            close_event(proc->stdin_event);
            close_mutex(proc->mutex);
            close_handle(&proc->stdin_write);
            close_handle(&proc->output_read);
            rex_encoding_destroy(proc->encoding);
            kill_process_tree(pid);
            reap_pid(pid);
            free(proc);
            return REX_ERR_IO;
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
    post_proc_event(proc, REX_EVENT_SPAWNED, NULL, 0U, 0, 0, REX_OK);
    return REX_OK;
}

rex_result rex_stdin_submit(rex_proc *proc, const void *data, rex_size len, rex_error *err)
{
    rex_result result;
    APIRET rc;

    if (proc == NULL || (data == NULL && len != 0U)) {
        rex_error_set(err, REX_ERR_INVALID, "invalid stdin submit");
        return REX_ERR_INVALID;
    }
    rc = DosRequestMutexSem(proc->mutex, SEM_INDEFINITE_WAIT);
    if (rc != NO_ERROR) {
        rex_error_set(err, REX_ERR_IO, "cannot lock the process mutex");
        return REX_ERR_IO;
    }
    if (proc->stdin_closed) {
        release_mutex(proc->mutex);
        rex_error_set(err, REX_ERR_CLOSED, "stdin is closed");
        return REX_ERR_CLOSED;
    }
    result = rex_buf_append(&proc->stdin_queue, data, len, err);
    release_mutex(proc->mutex);
    if (result == REX_OK)
        post_event(proc->stdin_event);
    return result;
}

void rex_stdin_close(rex_proc *proc)
{
    if (proc == NULL)
        return;
    if (DosRequestMutexSem(proc->mutex, SEM_INDEFINITE_WAIT) == NO_ERROR) {
        proc->stdin_closed = REX_TRUE;
        release_mutex(proc->mutex);
    }
    post_event(proc->stdin_event);
}

static PID proc_terminate(rex_proc *proc)
{
    PID pid = 0U;
    APIRET rc;

    if (proc == NULL)
        return 0U;
    rc = DosRequestMutexSem(proc->mutex, SEM_INDEFINITE_WAIT);
    if (rc == NO_ERROR) {
        proc->stdin_closed = REX_TRUE;
        proc->stdin_abort = REX_TRUE;
        pid = proc->pid;
        release_mutex(proc->mutex);
    } else {
        pid = proc->pid;
    }
    post_event(proc->stdin_event);
    if (pid != 0U)
        kill_process_tree(pid);
    return pid;
}

static void proc_cancel_io(rex_proc *proc)
{
    if (proc == NULL)
        return;
    if (DosRequestMutexSem(proc->mutex, SEM_INDEFINITE_WAIT) == NO_ERROR) {
        proc->stopping = REX_TRUE;
        proc->stdin_closed = REX_TRUE;
        proc->stdin_abort = REX_TRUE;
        release_mutex(proc->mutex);
    }
    post_event(proc->stdin_event);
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

static void port_log(rex_port *port, rex_log_level level, const char *message)
{
    rex_log_line line;

    rex_log_begin(&line, level, "port", message);
    rex_log_flush(port, &line);
}

static void port_log_pid(
    rex_port *port,
    rex_log_level level,
    const char *message,
    unsigned long pid
)
{
    rex_log_line line;

    rex_log_begin(&line, level, "port", message);
    rex_log_uint(&line, "pid", pid);
    rex_log_flush(port, &line);
}

static void proc_release_common(rex_proc *proc, rex_bool terminate)
{
    rex_port *port;

    if (proc == NULL)
        return;
    port = proc->port;
    port_log(port, REX_LOG_DEBUG, "proc release start");
    wait_detach(proc->wait);
    proc->wait = NULL;
    if (terminate)
        proc_cancel(proc);
    else
        proc_cancel_io(proc);
    if (!wait_workers(proc)) {
        /* A worker still references this process; leave it allocated rather
           than freeing memory the worker may still touch. */
        port_log(port, REX_LOG_ERROR, "proc release abandoned");
        return;
    }
    close_handle(&proc->stdin_write);
    close_handle(&proc->output_read);
    rex_buf_free(&proc->stdin_queue);
    rex_buf_free(&proc->output_carry);
    rex_encoding_destroy(proc->encoding);
    if (proc->handles_valid) {
        close_event(proc->threads_done);
        close_event(proc->stdin_event);
        close_mutex(proc->mutex);
    }
    free(proc);
    port_log(port, REX_LOG_DEBUG, "proc release done");
}

void rex_proc_release(rex_proc *proc)
{
    proc_release_common(proc, REX_TRUE);
}

void rex_proc_release_retired(rex_proc *proc)
{
    proc_release_common(proc, REX_FALSE);
}

int rex_port_poll_event(rex_port *port, rex_event *event)
{
    APIRET rc;
    int found;

    if (port == NULL || event == NULL)
        return 0;
    rc = DosRequestMutexSem(port->mutex, SEM_INDEFINITE_WAIT);
    if (rc != NO_ERROR)
        return 0;
    found = 0;
    if (port->head != port->count) {
        *event = port->events[port->head];
        port->events[port->head].block = NULL;
        ++port->head;
        if (port->head == port->count) {
            port->head = 0U;
            port->count = 0U;
        }
        found = 1;
    }
    release_mutex(port->mutex);
    return found;
}

int rex_port_wait_event(rex_port *port, rex_event *event, rex_u32 timeout_ms)
{
    APIRET rc;
    ULONG count;

    if (port == NULL || event == NULL)
        return 0;
    if (rex_port_poll_event(port, event))
        return 1;
    if (timeout_ms == 0U)
        return 0;
    rc = DosWaitEventSem(port->wake, (ULONG)timeout_ms);
    if (rc == ERROR_TIMEOUT)
        return 0;
    if (rc != NO_ERROR)
        return 0;
    DosResetEventSem(port->wake, &count);
    return rex_port_poll_event(port, event);
}


void rex_port_log_line(rex_port *port, rex_log_level level, const char *line)
{
    if (port == NULL || level == REX_LOG_OFF || level > port->level)
        return;
    fprintf(stderr, "%s\n", (line != NULL) ? line : "");
    fflush(stderr);
}
