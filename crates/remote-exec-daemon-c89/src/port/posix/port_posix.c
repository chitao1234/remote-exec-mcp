#define _POSIX_C_SOURCE 200112L

#include "rex/rex_buf.h"
#include "rex/rex_log.h"
#include "rex/rex_runtime.h"
#include "rex/rex_time_raw.h"
#include "rex/rex_posix_test.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern char **environ;

#if defined(REX_PORT_TEST)
static unsigned spawn_test_delay_ms;
static int spawn_test_fail_api;
static unsigned spawn_test_fail_occurrence;
static unsigned spawn_test_api_calls;
static int spawn_test_pipe_fds[6];
static unsigned spawn_test_pipe_fd_count;

void rex_spawn_test_delay_ms(unsigned ms)
{
    spawn_test_delay_ms = ms;
}

void rex_posix_spawn_test_fail(int api, unsigned occurrence)
{
    spawn_test_fail_api = api;
    spawn_test_fail_occurrence = occurrence;
    spawn_test_api_calls = 0U;
    spawn_test_pipe_fd_count = 0U;
}

unsigned rex_posix_spawn_test_pipe_count(void)
{
    return spawn_test_pipe_fd_count;
}

int rex_posix_spawn_test_pipe_fds_closed(void)
{
    unsigned index;

    for (index = 0U; index < spawn_test_pipe_fd_count; ++index) {
        errno = 0;
        if (fcntl(spawn_test_pipe_fds[index], F_GETFD, 0) >= 0 || errno != EBADF)
            return 0;
    }
    return 1;
}

static int spawn_test_should_fail(int api)
{
    if (spawn_test_fail_api != api)
        return 0;
    ++spawn_test_api_calls;
    if (spawn_test_api_calls != spawn_test_fail_occurrence)
        return 0;
    spawn_test_fail_api = REX_POSIX_SPAWN_FAIL_NONE;
    errno = (api == REX_POSIX_SPAWN_FAIL_PTHREAD_CREATE) ? EAGAIN : EMFILE;
    return 1;
}
#endif

static int spawn_pipe(int descriptors[2])
{
#if defined(REX_PORT_TEST)
    if (spawn_test_should_fail(REX_POSIX_SPAWN_FAIL_PIPE))
        return -1;
#endif
    if (pipe(descriptors) != 0)
        return -1;
#if defined(REX_PORT_TEST)
    if (spawn_test_pipe_fd_count + 2U <= REX_ARRAY_SIZE(spawn_test_pipe_fds)) {
        spawn_test_pipe_fds[spawn_test_pipe_fd_count++] = descriptors[0];
        spawn_test_pipe_fds[spawn_test_pipe_fd_count++] = descriptors[1];
    }
#endif
    return 0;
}

static pid_t spawn_fork(void)
{
#if defined(REX_PORT_TEST)
    if (spawn_test_should_fail(REX_POSIX_SPAWN_FAIL_FORK))
        return (pid_t)-1;
#endif
    return fork();
}

static int spawn_pthread_create(
    pthread_t *thread,
    const pthread_attr_t *attributes,
    void *(*entry)(void *),
    void *argument
)
{
#if defined(REX_PORT_TEST)
    if (spawn_test_should_fail(REX_POSIX_SPAWN_FAIL_PTHREAD_CREATE))
        return EAGAIN;
#endif
    return pthread_create(thread, attributes, entry, argument);
}

static volatile sig_atomic_t rex_stop_flag;

static void stop_handler(int signal_number)
{
    REX_UNUSED(signal_number);
    rex_stop_flag = 1;
}

static char posix_error_text[160];

static void
log_posix_failure(const char *file, int line, const char *api, int error, unsigned long value)
{
    rex_log_line log;

    rex_log_begin(&log, REX_LOG_WARN, "posix", "operation failed");
    rex_log_str(&log, "api", api);
    rex_log_errno(&log, error);
    rex_log_uint(&log, "value", value);
    rex_log_str(&log, "file", file);
    rex_log_int(&log, "source_line", line);
    rex_log_flush(&log);
}

static void posix_fail(rex_error *err, const char *stage)
{
    int saved = errno;
    snprintf(posix_error_text, sizeof(posix_error_text), "%s (errno=%d)", stage, saved);
    rex_error_set(err, REX_ERR_IO, posix_error_text);
}

rex_result rex_stop_install(rex_error *err)
{
    struct sigaction action;

    memset(&action, 0, sizeof(action));
    action.sa_handler = stop_handler;
    sigemptyset(&action.sa_mask);
    action.sa_flags = 0;
    if (sigaction(SIGTERM, &action, NULL) != 0) {
        posix_fail(err, "signal(SIGTERM) installation failed");
        return REX_ERR_IO;
    }
    if (sigaction(SIGINT, &action, NULL) != 0) {
        posix_fail(err, "signal(SIGINT) installation failed");
        return REX_ERR_IO;
    }
    memset(&action, 0, sizeof(action));
    action.sa_handler = SIG_IGN;
    sigemptyset(&action.sa_mask);
    action.sa_flags = 0;
    if (sigaction(SIGPIPE, &action, NULL) != 0) {
        posix_fail(err, "signal(SIGPIPE) installation failed");
        return REX_ERR_IO;
    }
    memset(&action, 0, sizeof(action));
    action.sa_handler = SIG_DFL;
    sigemptyset(&action.sa_mask);
    action.sa_flags = 0;
    if (sigaction(SIGCHLD, &action, NULL) != 0) {
        posix_fail(err, "signal(SIGCHLD) installation failed");
        return REX_ERR_IO;
    }
    rex_stop_flag = 0;
    return REX_OK;
}

void rex_stop_reset(void)
{
    rex_stop_flag = 0;
}

void rex_stop_request(void)
{
    rex_stop_flag = 1;
}

int rex_stop_requested(void)
{
    return rex_stop_flag != 0;
}

struct rex_loop {
    rex_source_queue sources;
    int wake_read;
    int wake_write;
    rex_bool wake_valid;
    pthread_t owner_thread;
    rex_loop_reaper_fn reaper;
    void *reaper_ctx;
    rex_bool pending_children;
};

struct rex_spawner {
    rex_proc *processes;
    pthread_t owner_thread;
};

static void set_nonblocking(int fd)
{
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) {
        log_posix_failure(__FILE__, __LINE__, "fcntl(F_GETFL)", errno, (unsigned long)fd);
        return;
    }
    if (fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0)
        log_posix_failure(__FILE__, __LINE__, "fcntl(O_NONBLOCK)", errno, (unsigned long)fd);
}

static void set_cloexec(int fd)
{
    int flags = fcntl(fd, F_GETFD, 0);
    if (flags < 0) {
        log_posix_failure(__FILE__, __LINE__, "fcntl(F_GETFD)", errno, (unsigned long)fd);
        return;
    }
    if (fcntl(fd, F_SETFD, flags | FD_CLOEXEC) < 0)
        log_posix_failure(__FILE__, __LINE__, "fcntl(FD_CLOEXEC)", errno, (unsigned long)fd);
}

static void wake_byte(rex_loop *loop)
{
    char byte = 1;
    ssize_t result;

    if (loop == NULL || !loop->wake_valid)
        return;
    do {
        result = write(loop->wake_write, &byte, 1U);
    } while (result < 0 && errno == EINTR);
    if (result < 0 && errno != EAGAIN && errno != EWOULDBLOCK)
        log_posix_failure(
            __FILE__,
            __LINE__,
            "write(loop wake)",
            errno,
            (unsigned long)loop->wake_write
        );
}

rex_result rex_loop_open(rex_loop **out, rex_error *err)
{
    rex_loop *loop;
    int pipe_fds[2];
    rex_result result;

    if (out == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid loop output");
        return REX_ERR_INVALID;
    }
    loop = (rex_loop *)calloc(1U, sizeof(*loop));
    if (loop == NULL) {
        rex_error_set(err, REX_ERR_NOMEM, "loop allocation failed");
        return REX_ERR_NOMEM;
    }
    if (pipe(pipe_fds) != 0) {
        posix_fail(err, "loop wake pipe failed");
        free(loop);
        return REX_ERR_IO;
    }
    loop->wake_read = pipe_fds[0];
    loop->wake_write = pipe_fds[1];
    set_nonblocking(loop->wake_read);
    set_nonblocking(loop->wake_write);
    set_cloexec(loop->wake_read);
    set_cloexec(loop->wake_write);
    result = rex_source_queue_init(&loop->sources, err);
    if (result != REX_OK) {
        if (close(loop->wake_read) != 0)
            log_posix_failure(__FILE__, __LINE__, "close(wake_read)", errno, 0UL);
        if (close(loop->wake_write) != 0)
            log_posix_failure(__FILE__, __LINE__, "close(wake_write)", errno, 0UL);
        free(loop);
        return result;
    }
    loop->wake_valid = REX_TRUE;
    loop->owner_thread = pthread_self();
    *out = loop;
    return REX_OK;
}

void rex_loop_close(rex_loop *loop)
{
    if (loop == NULL)
        return;
    rex_source_queue_free(&loop->sources);
    if (loop->wake_valid) {
        if (close(loop->wake_read) != 0)
            log_posix_failure(
                __FILE__,
                __LINE__,
                "close(wake_read)",
                errno,
                (unsigned long)loop->wake_read
            );
        if (close(loop->wake_write) != 0)
            log_posix_failure(
                __FILE__,
                __LINE__,
                "close(wake_write)",
                errno,
                (unsigned long)loop->wake_write
            );
    }
    free(loop);
}

void rex_loop_set_reaper(rex_loop *loop, rex_loop_reaper_fn reaper, void *ctx)
{
    if (loop == NULL)
        return;
    loop->reaper = reaper;
    loop->reaper_ctx = ctx;
}

const char *rex_platform_name(void)
{
    return "posix";
}

rex_result rex_platform_self_path(char *path, rex_size capacity, rex_error *err)
{
    if (path == NULL || capacity == 0U) {
        rex_error_set(err, REX_ERR_INVALID, "invalid self path buffer");
        return REX_ERR_INVALID;
    }
#if defined(REX_PLATFORM_LINUX)
    {
        ssize_t length = readlink("/proc/self/exe", path, capacity - 1U);
        if (length > 0 && (rex_size)length < capacity) {
            path[length] = '\0';
            return REX_OK;
        }
    }
#endif
    rex_error_set(err, REX_ERR_UNSUPPORTED, "cannot resolve the executable path");
    return REX_ERR_UNSUPPORTED;
}

rex_time rex_time_now(void)
{
    static pthread_mutex_t clock_mutex = PTHREAD_MUTEX_INITIALIZER;
    static rex_u64 last_ms;
    struct timeval tv;
    rex_u64 raw;

    if (gettimeofday(&tv, NULL) != 0)
        raw = last_ms;
    else
        raw = (rex_u64)tv.tv_sec * 1000U + (rex_u64)(tv.tv_usec / 1000);
    if (pthread_mutex_lock(&clock_mutex) != 0)
        return rex_time_from_ms(raw < last_ms ? last_ms : raw);
    /* A wall-clock rollback must not move deadlines backwards. */
    if (raw < last_ms)
        raw = last_ms;
    else
        last_ms = raw;
    pthread_mutex_unlock(&clock_mutex);
    return rex_time_from_ms(raw);
}

rex_source_queue *rex_loop_sources(rex_loop *loop)
{
    return loop != NULL ? &loop->sources : NULL;
}

void rex_loop_wake(rex_loop *loop)
{
    wake_byte(loop);
}

struct rex_proc {
    rex_proc *next;
    rex_spawner *spawner;
    rex_block_pool *blocks;
    rex_source *source;
    pid_t pid;
    int stdin_fd;
    int output_fd;
    pthread_t reader;
    pthread_t writer;
    rex_bool reader_started;
    rex_bool writer_started;
    pthread_mutex_t mutex;
    pthread_cond_t cond;
    rex_buf stdin_queue;
    rex_buf output_utf8;
    rex_u8 output_carry[4];
    rex_size output_carry_len;
    rex_bool stdin_closed;
    rex_bool stdin_abort;
    rex_bool stopping;
    rex_bool output_finish;
};

static void proc_lock(rex_proc *proc)
{
    int rc = pthread_mutex_lock(&proc->mutex);

    if (rc != 0)
        log_posix_failure(__FILE__, __LINE__, "pthread_mutex_lock", rc, 0UL);
}

static void proc_unlock(rex_proc *proc)
{
    int rc = pthread_mutex_unlock(&proc->mutex);

    if (rc != 0)
        log_posix_failure(__FILE__, __LINE__, "pthread_mutex_unlock", rc, 0UL);
}

static void proc_cond_wait(rex_proc *proc)
{
    int rc = pthread_cond_wait(&proc->cond, &proc->mutex);

    if (rc != 0)
        log_posix_failure(__FILE__, __LINE__, "pthread_cond_wait", rc, 0UL);
}

static void proc_cond_broadcast(rex_proc *proc)
{
    int rc = pthread_cond_broadcast(&proc->cond);

    if (rc != 0)
        log_posix_failure(__FILE__, __LINE__, "pthread_cond_broadcast", rc, 0UL);
}

static void proc_cond_signal(rex_proc *proc)
{
    int rc = pthread_cond_signal(&proc->cond);

    if (rc != 0)
        log_posix_failure(__FILE__, __LINE__, "pthread_cond_signal", rc, 0UL);
}

static void proc_mutex_destroy(rex_proc *proc)
{
    int rc = pthread_mutex_destroy(&proc->mutex);

    if (rc != 0)
        log_posix_failure(__FILE__, __LINE__, "pthread_mutex_destroy", rc, 0UL);
}

/* LinuxThreads associates a child with the thread that forked it. Reap on
   the loop owner thread (the same thread that calls rex_spawn), not in a
   worker waiter thread. Returns true while a live child remains. */
static int reap_children(rex_spawner *spawner)
{
    rex_proc *proc;
    int remaining = 0;

    for (proc = spawner->processes; proc != NULL; proc = proc->next) {
        int status = 0;
        pid_t child_pid = proc->pid;
        pid_t waited;
        int saved;
        int code = 0;
        int signal_number = 0;

        if (proc->pid <= 0)
            continue;
        do {
            waited = waitpid(child_pid, &status, WNOHANG);
        } while (waited < 0 && errno == EINTR);
        if (waited == 0) {
            remaining = 1;
            continue;
        }
        saved = (waited < 0) ? errno : 0;
        if (waited == child_pid) {
            if (WIFEXITED(status))
                code = WEXITSTATUS(status);
            else if (WIFSIGNALED(status))
                signal_number = WTERMSIG(status);
        }
        proc->pid = 0;
        if (waited == child_pid)
            rex_source_exited(proc->source, code, signal_number, REX_OK, 0UL);
        else {
            log_posix_failure(__FILE__, __LINE__, "waitpid", saved, (unsigned long)child_pid);
            rex_source_exited(proc->source, 0, 0, REX_ERR_IO, (unsigned long)saved);
        }
    }
    return remaining;
}

int rex_spawner_reap(void *ctx)
{
    if (ctx == NULL)
        return 0;
    return reap_children((rex_spawner *)ctx);
}

static void unlink_proc(rex_proc *proc)
{
    rex_proc **entry = &proc->spawner->processes;

    while (*entry != NULL && *entry != proc)
        entry = &(*entry)->next;
    if (*entry == proc)
        *entry = proc->next;
}

rex_result rex_spawner_open(rex_spawner **out, rex_error *err)
{
    rex_spawner *spawner;

    if (out == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid spawner output");
        return REX_ERR_INVALID;
    }
    spawner = (rex_spawner *)calloc(1U, sizeof(*spawner));
    if (spawner == NULL) {
        rex_error_set(err, REX_ERR_NOMEM, "spawner allocation failed");
        return REX_ERR_NOMEM;
    }
    spawner->owner_thread = pthread_self();
    *out = spawner;
    return REX_OK;
}

void rex_spawner_close(rex_spawner *spawner)
{
    free(spawner);
}

static rex_bool proc_is_stopping(rex_proc *proc)
{
    rex_bool stopping;

    proc_lock(proc);
    stopping = proc->stopping;
    proc_unlock(proc);
    return stopping;
}

static rex_size output_utf8_sequence_length(rex_u8 lead)
{
    if (lead < 0x80U)
        return 1U;
    if (lead >= 0xC2U && lead <= 0xDFU)
        return 2U;
    if (lead >= 0xE0U && lead <= 0xEFU)
        return 3U;
    if (lead >= 0xF0U && lead <= 0xF4U)
        return 4U;
    return 0U;
}

static rex_bool output_utf8_sequence_byte(rex_u8 lead, rex_size offset, rex_u8 byte)
{
    if (offset > 1U)
        return (byte & 0xC0U) == 0x80U;
    if (lead == 0xE0U)
        return byte >= 0xA0U && byte <= 0xBFU;
    if (lead == 0xEDU)
        return byte >= 0x80U && byte <= 0x9FU;
    if (lead == 0xF0U)
        return byte >= 0x90U && byte <= 0xBFU;
    if (lead == 0xF4U)
        return byte >= 0x80U && byte <= 0x8FU;
    return (byte & 0xC0U) == 0x80U;
}

static rex_bool output_utf8_valid(const rex_u8 *data, rex_size len)
{
    rex_size offset = 0U;
    while (offset < len) {
        rex_u8 lead = data[offset];
        rex_size sequence = output_utf8_sequence_length(lead);
        rex_size index;
        if (sequence == 0U || sequence > len - offset)
            return REX_FALSE;
        for (index = 1U; index < sequence; ++index) {
            if (!output_utf8_sequence_byte(lead, index, data[offset + index]))
                return REX_FALSE;
        }
        offset += sequence;
    }
    return REX_TRUE;
}

static rex_u8
output_utf8_raw_byte(const rex_proc *proc, const rex_u8 *data, rex_size carry_len, rex_size offset)
{
    return offset < carry_len ? proc->output_carry[offset] : data[offset - carry_len];
}

/* POSIX children write bytes, while ExecOutputChunk carries UTF-8 text. Keep
   valid UTF-8 byte-for-byte and replace malformed input like peer daemons.
   Only incomplete code points at a read boundary are retained. */
static rex_result sanitize_output_utf8(
    rex_proc *proc,
    const rex_u8 *data,
    rex_size len,
    rex_bool flush,
    const rex_u8 **output,
    rex_size *output_len,
    rex_error *err
)
{
    static const rex_u8 replacement[] = {0xEFU, 0xBFU, 0xBDU};
    rex_size raw_len;
    rex_size capacity;
    rex_size input = 0U;
    rex_size written = 0U;
    rex_size carry_len = proc->output_carry_len;
    rex_bool pending = REX_FALSE;

    *output = data;
    *output_len = len;
    if (carry_len == 0U && output_utf8_valid(data, len))
        return REX_OK;
    if (len > REX_SIZE_MAX - carry_len) {
        rex_error_set(err, REX_ERR_NOMEM, "output decoding size overflow");
        return REX_ERR_NOMEM;
    }
    raw_len = carry_len + len;
    if (raw_len > REX_SIZE_MAX / sizeof(replacement)) {
        rex_error_set(err, REX_ERR_NOMEM, "output decoding size overflow");
        return REX_ERR_NOMEM;
    }
    capacity = raw_len * sizeof(replacement);
    rex_buf_clear(&proc->output_utf8);
    if (capacity != 0U) {
        rex_result result = rex_buf_reserve(&proc->output_utf8, capacity, err);
        if (result != REX_OK)
            return result;
    }
    while (input < raw_len) {
        rex_u8 lead = output_utf8_raw_byte(proc, data, carry_len, input);
        rex_size sequence = output_utf8_sequence_length(lead);
        rex_size offset;
        rex_bool valid = REX_TRUE;
        rex_bool incomplete = REX_FALSE;

        if (sequence == 1U) {
            proc->output_utf8.data[written++] = lead;
            ++input;
            continue;
        }
        if (sequence == 0U) {
            memcpy(proc->output_utf8.data + written, replacement, sizeof(replacement));
            written += sizeof(replacement);
            ++input;
            continue;
        }
        for (offset = 1U; offset < sequence; ++offset) {
            rex_u8 byte;
            if (input + offset >= raw_len) {
                incomplete = REX_TRUE;
                break;
            }
            byte = output_utf8_raw_byte(proc, data, carry_len, input + offset);
            if (!output_utf8_sequence_byte(lead, offset, byte)) {
                valid = REX_FALSE;
                break;
            }
        }
        if (incomplete && valid) {
            rex_size remaining = raw_len - input;
            if (!flush) {
                rex_u8 tail[4];
                for (offset = 0U; offset < remaining; ++offset)
                    tail[offset] = output_utf8_raw_byte(proc, data, carry_len, input + offset);
                memcpy(proc->output_carry, tail, remaining);
                proc->output_carry_len = remaining;
                pending = REX_TRUE;
                break;
            }
            memcpy(proc->output_utf8.data + written, replacement, sizeof(replacement));
            written += sizeof(replacement);
            break;
        }
        if (!valid) {
            memcpy(proc->output_utf8.data + written, replacement, sizeof(replacement));
            written += sizeof(replacement);
            ++input;
            continue;
        }
        for (offset = 0U; offset < sequence; ++offset)
            proc->output_utf8.data[written++] =
                output_utf8_raw_byte(proc, data, carry_len, input + offset);
        input += sequence;
    }
    if (!pending)
        proc->output_carry_len = 0U;
    proc->output_utf8.len = written;
    *output = proc->output_utf8.data;
    *output_len = written;
    return REX_OK;
}

static rex_bool
write_decoded_output(rex_proc *proc, const rex_u8 *data, rex_size len, rex_bool flush)
{
    const rex_u8 *output;
    rex_size output_len;
    rex_size offset = 0U;
    rex_result result = sanitize_output_utf8(proc, data, len, flush, &output, &output_len, NULL);

    if (result != REX_OK) {
        rex_source_finish(proc->source, result, REX_SOURCE_ERROR_ENCODING, 0UL);
        return REX_FALSE;
    }
    while (offset < output_len) {
        rex_size written = 0U;

        if (proc_is_stopping(proc))
            return REX_FALSE;
        result = rex_source_write_text(
            proc->source,
            output + offset,
            output_len - offset,
            &written,
            100U
        );
        offset += written;
        if (result == REX_ERR_CLOSED)
            return REX_FALSE;
        if (result == REX_ERR_AGAIN)
            continue;
        if (result != REX_OK || written == 0U) {
            rex_source_finish(
                proc->source,
                result != REX_OK ? result : REX_ERR_INTERNAL,
                REX_SOURCE_ERROR_READ,
                0UL
            );
            return REX_FALSE;
        }
    }
    return REX_TRUE;
}

static rex_bool proc_output_finish(rex_proc *proc)
{
    rex_bool finish;

    proc_lock(proc);
    finish = proc->output_finish;
    proc_unlock(proc);
    return finish;
}

void rex_proc_finish_output(rex_proc *proc)
{
    if (proc == NULL)
        return;
    proc_lock(proc);
    proc->output_finish = REX_TRUE;
    proc_unlock(proc);
}

static rex_bool proc_stdin_abort(rex_proc *proc)
{
    rex_bool abort;

    proc_lock(proc);
    abort = proc->stdin_abort;
    proc_unlock(proc);
    return abort;
}

static int write_batch(rex_proc *proc, const rex_u8 *data, rex_size len)
{
    rex_size offset = 0U;

    while (offset < len) {
        struct pollfd pfd;
        int ready;
        ssize_t written;

        if (proc_is_stopping(proc) || proc_stdin_abort(proc))
            return 0;
        pfd.fd = proc->stdin_fd;
        pfd.events = POLLOUT;
        pfd.revents = 0;
        do {
            ready = poll(&pfd, 1, 100);
        } while (ready < 0 && errno == EINTR);
        if (ready < 0) {
            log_posix_failure(
                __FILE__,
                __LINE__,
                "poll(stdin)",
                errno,
                (unsigned long)proc->stdin_fd
            );
            return 0;
        }
        if (ready == 0)
            continue;
        written = write(proc->stdin_fd, data + offset, len - offset);
        if (written < 0) {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                continue;
            log_posix_failure(
                __FILE__,
                __LINE__,
                "write(stdin)",
                errno,
                (unsigned long)proc->stdin_fd
            );
            return 0;
        }
        if (written == 0) {
            log_posix_failure(
                __FILE__,
                __LINE__,
                "write(stdin)",
                EIO,
                (unsigned long)proc->stdin_fd
            );
            return 0;
        }
        offset += (rex_size)written;
    }
    return 1;
}

static void block_stop_signals(void)
{
    sigset_t set;

    sigemptyset(&set);
    sigaddset(&set, SIGTERM);
    sigaddset(&set, SIGINT);
    (void)pthread_sigmask(SIG_BLOCK, &set, NULL);
}

static void *reader_main(void *argument)
{
    rex_proc *proc = (rex_proc *)argument;
    rex_bool finish_selected = REX_FALSE;
    rex_size finish_remaining = 0U;

    block_stop_signals();
    for (;;) {
        rex_block *block = NULL;
        ssize_t count = 0;
        struct pollfd pfd;
        int ready;
        rex_size limit = 0U;
        rex_result writable;

        while (block == NULL && !proc_is_stopping(proc)) {
            block = rex_block_acquire(proc->blocks);
            if (block == NULL)
                poll(NULL, 0, 1);
        }
        if (block == NULL)
            break;
        if (proc_is_stopping(proc)) {
            rex_block_release(proc->blocks, block);
            break;
        }
        if (!finish_selected && proc_output_finish(proc)) {
            int available = 0;

            if (ioctl(proc->output_fd, FIONREAD, &available) != 0) {
                int saved = errno;

                rex_block_release(proc->blocks, block);
                rex_source_finish(
                    proc->source,
                    REX_ERR_IO,
                    REX_SOURCE_ERROR_READ,
                    (unsigned long)saved
                );
                break;
            }
            if (available > 0)
                finish_remaining = (rex_size)available;
            finish_selected = REX_TRUE;
        }
        if (finish_selected && finish_remaining == 0U) {
            if (!write_decoded_output(proc, NULL, 0U, REX_TRUE)) {
                rex_block_release(proc->blocks, block);
                break;
            }
            rex_block_release(proc->blocks, block);
            rex_source_finish(proc->source, REX_OK, REX_SOURCE_ERROR_NONE, 0UL);
            break;
        }
        /* Check before polling so source closure also stops an idle pipe.
           Only this reader consumes capacity; submits can increase it. */
        writable = rex_source_writable(proc->source, block->cap, &limit, 100U);
        if (writable != REX_OK) {
            rex_block_release(proc->blocks, block);
            if (writable == REX_ERR_AGAIN)
                continue;
            if (writable != REX_ERR_CLOSED)
                rex_source_finish(proc->source, writable, REX_SOURCE_ERROR_READ, 0UL);
            break;
        }
        if (finish_selected && limit > finish_remaining)
            limit = finish_remaining;
        pfd.fd = proc->output_fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        do {
            ready = poll(&pfd, 1, 100);
        } while (ready < 0 && errno == EINTR);
        if (ready == 0) {
            rex_block_release(proc->blocks, block);
            if (finish_selected)
                finish_remaining = 0U;
            continue;
        }
        if (ready < 0) {
            int saved = errno;

            rex_block_release(proc->blocks, block);
            rex_source_finish(
                proc->source,
                REX_ERR_IO,
                REX_SOURCE_ERROR_READ,
                (unsigned long)saved
            );
            break;
        }
        do {
            count = read(proc->output_fd, block->data, limit);
        } while (count < 0 && errno == EINTR);
        if (count > 0) {
            if (finish_selected && finish_remaining >= (rex_size)count)
                finish_remaining -= (rex_size)count;
            if (proc_is_stopping(proc)
                || !write_decoded_output(proc, block->data, (rex_size)count, REX_FALSE)) {
                rex_block_release(proc->blocks, block);
                break;
            }
            /* The common source owns captured bytes; blocks are scratch. */
            rex_block_release(proc->blocks, block);
            continue;
        }
        if (count < 0) {
            int saved = errno;

            rex_block_release(proc->blocks, block);
            rex_source_finish(
                proc->source,
                REX_ERR_IO,
                REX_SOURCE_ERROR_READ,
                (unsigned long)saved
            );
            break;
        }
        rex_block_release(proc->blocks, block);
        if (write_decoded_output(proc, NULL, 0U, REX_TRUE))
            rex_source_finish(proc->source, REX_OK, REX_SOURCE_ERROR_NONE, 0UL);
        break;
    }
    if (proc->output_fd >= 0) {
        if (close(proc->output_fd) != 0)
            log_posix_failure(__FILE__, __LINE__, "close(output_fd)", errno, 0UL);
        proc->output_fd = -1;
    }
    return NULL;
}

static void *writer_main(void *argument)
{
    rex_proc *proc = (rex_proc *)argument;

    block_stop_signals();
    for (;;) {
        rex_buf batch;
        rex_bool closed;

        rex_buf_init(&batch);
        proc_lock(proc);
        while (!proc->stdin_closed && proc->stdin_queue.len == 0)
            proc_cond_wait(proc);
        if (proc->stdin_queue.len != 0U) {
            batch = proc->stdin_queue;
            rex_buf_init(&proc->stdin_queue);
        }
        closed = proc->stdin_closed;
        proc_unlock(proc);

        if (batch.len != 0U) {
            int ok = write_batch(proc, batch.data, batch.len);
            rex_buf_free(&batch);
            if (!ok) {
                proc_lock(proc);
                proc->stdin_closed = REX_TRUE;
                proc_unlock(proc);
                closed = REX_TRUE;
            }
        }
        if (closed && batch.len == 0U) {
            if (proc->stdin_fd >= 0) {
                if (close(proc->stdin_fd) != 0)
                    log_posix_failure(__FILE__, __LINE__, "close(stdin_fd)", errno, 0UL);
                proc->stdin_fd = -1;
            }
            break;
        }
    }
    return NULL;
}

static void kill_group(pid_t pid)
{
    if (pid <= 0)
        return;
    if (kill(-pid, SIGKILL) != 0) {
        int group_error = errno;
        if (kill(pid, SIGKILL) != 0)
            log_posix_failure(
                __FILE__,
                __LINE__,
                "kill(proc group and pid)",
                errno,
                (unsigned long)pid
            );
        else
            log_posix_failure(
                __FILE__,
                __LINE__,
                "kill(proc group)",
                group_error,
                (unsigned long)pid
            );
    }
}

static void proc_terminate(rex_proc *proc)
{
    pid_t pid;

    if (proc == NULL)
        return;
    proc_lock(proc);
    proc->stdin_closed = REX_TRUE;
    proc->stdin_abort = REX_TRUE;
    pid = proc->pid;
    proc_cond_broadcast(proc);
    proc_unlock(proc);
    kill_group(pid);
}

static void proc_cancel_io(rex_proc *proc)
{
    if (proc == NULL)
        return;
    proc_lock(proc);
    proc->stopping = REX_TRUE;
    proc->stdin_closed = REX_TRUE;
    proc->stdin_abort = REX_TRUE;
    proc_cond_broadcast(proc);
    proc_unlock(proc);
    rex_source_cancel(proc->source);
}

static void proc_cancel(rex_proc *proc)
{
    pid_t pid;

    if (proc == NULL)
        return;
    proc_lock(proc);
    proc->stopping = REX_TRUE;
    proc->stdin_closed = REX_TRUE;
    proc->stdin_abort = REX_TRUE;
    pid = proc->pid;
    proc_cond_broadcast(proc);
    proc_unlock(proc);
    kill_group(pid);
    rex_source_cancel(proc->source);
}

int rex_spawn_helper(int argc, char **argv)
{
    REX_UNUSED(argc);
    REX_UNUSED(argv);
    fprintf(stderr, "the spawn helper is only used on OS/2\n");
    return 1;
}

static int resolve_shell(const char *shell, char *out, rex_size capacity, rex_error *err)
{
    const char *path;
    const char *cursor;

    if (strchr(shell, '/') != NULL) {
        if (access(shell, X_OK) == 0) {
            snprintf(out, capacity, "%s", shell);
            return 1;
        }
        rex_error_set(err, REX_ERR_INVALID, "shell is not executable");
        return 0;
    }
    path = getenv("PATH");
    if (path == NULL)
        path = "/bin:/usr/bin";
    cursor = path;
    for (;;) {
        const char *end = strchr(cursor, ':');
        rex_size length = (end != NULL) ? (rex_size)(end - cursor) : strlen(cursor);
        char candidate[4096];

        if (length == 0U) {
            snprintf(candidate, sizeof(candidate), "./%s", shell);
        } else {
            snprintf(candidate, sizeof(candidate), "%.*s/%s", (int)length, cursor, shell);
        }
        if (access(candidate, X_OK) == 0) {
            snprintf(out, capacity, "%s", candidate);
            return 1;
        }
        if (end == NULL)
            break;
        cursor = end + 1;
    }
    rex_error_set(err, REX_ERR_INVALID, "shell was not found on PATH");
    return 0;
}

static void child_note(const char *text, size_t length)
{
    if (write(STDERR_FILENO, text, length) < 0)
        return;
}

#define CHILD_NOTE(text) child_note((text), sizeof(text) - 1U)

static void child_fail(int error_fd, int code)
{
    int error = errno;
    ssize_t written = write(error_fd, &error, sizeof(error));

    if (written != (ssize_t)sizeof(error))
        CHILD_NOTE("peer: cannot report child start error\n");
    _exit(code);
}

static void close_fd(int *fd)
{
    if (*fd >= 0) {
        if (close(*fd) != 0)
            log_posix_failure(__FILE__, __LINE__, "close", errno, (unsigned long)*fd);
        *fd = -1;
    }
}

static rex_result read_exec_error(
    int fd,
    int *child_error,
    rex_u32 timeout_ms,
    rex_bool *has_error,
    rex_bool *timed_out
)
{
    char *bytes = (char *)child_error;
    size_t offset = 0U;
    struct pollfd pfd;
    rex_time deadline =
        rex_time_add(rex_time_now(), rex_duration_ms(timeout_ms == 0U ? 5000U : timeout_ms));

    *has_error = REX_FALSE;
    *timed_out = REX_FALSE;
    pfd.fd = fd;
    pfd.events = POLLIN;
    for (;;) {
        int ready;
        rex_u32 remaining;

        if (rex_stop_requested())
            return REX_ERR_INTERRUPTED;
        remaining = rex_duration_timeout_ms(rex_time_remaining(rex_time_now(), deadline));
        pfd.revents = 0;
        ready = poll(&pfd, 1, (int)remaining);
        if (ready > 0)
            break;
        if (ready == 0) {
            *timed_out = REX_TRUE;
            return REX_OK;
        }
        if (errno != EINTR)
            return REX_ERR_IO;
    }
    while (offset < sizeof(*child_error)) {
        ssize_t count = read(fd, bytes + offset, sizeof(*child_error) - offset);
        if (count > 0) {
            offset += (size_t)count;
            continue;
        }
        if (count < 0 && errno == EINTR) {
            if (rex_stop_requested())
                return REX_ERR_INTERRUPTED;
            continue;
        }
        if (count < 0)
            return REX_ERR_IO;
        break;
    }
    *has_error = (offset == sizeof(*child_error));
    return REX_OK;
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
    int stdin_pipe[2] = {-1, -1};
    int output_pipe[2] = {-1, -1};
    int error_pipe[2] = {-1, -1};
    const char *shell;
    char shell_path[4096];
    char *argv[5];
    int argc = 0;
    pid_t pid;
    rex_proc *proc;
    int child_error = 0;

    REX_UNUSED(token);
    if (out != NULL)
        *out = NULL;
    if (spawner == NULL || blocks == NULL || req == NULL || req->command == NULL
        || req->source == NULL || out == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid spawn request");
        return REX_ERR_INVALID;
    }
    if (!pthread_equal(spawner->owner_thread, pthread_self())) {
        rex_log_fatal_error("spawn", "spawn from non-owner thread");
        rex_error_set(err, REX_ERR_INVALID, "spawn must run on the spawner owner thread");
        return REX_ERR_INVALID;
    }
    signal(SIGPIPE, SIG_IGN);
    shell = (req->shell != NULL && req->shell[0] != '\0') ? req->shell : "/bin/sh";
    if (!resolve_shell(shell, shell_path, sizeof(shell_path), err))
        return REX_ERR_INVALID;
    argv[argc++] = shell_path;
    if (req->login)
        argv[argc++] = (char *)"-l";
    argv[argc++] = (char *)"-c";
    argv[argc++] = (char *)req->command;
    argv[argc] = NULL;

    if (spawn_pipe(stdin_pipe) != 0) {
        posix_fail(err, "stdin pipe creation failed");
        return REX_ERR_IO;
    }
    if (spawn_pipe(output_pipe) != 0) {
        posix_fail(err, "output pipe creation failed");
        close_fd(&stdin_pipe[0]);
        close_fd(&stdin_pipe[1]);
        return REX_ERR_IO;
    }
    if (spawn_pipe(error_pipe) != 0) {
        posix_fail(err, "exec status pipe creation failed");
        close_fd(&stdin_pipe[0]);
        close_fd(&stdin_pipe[1]);
        close_fd(&output_pipe[0]);
        close_fd(&output_pipe[1]);
        return REX_ERR_IO;
    }
    set_cloexec(stdin_pipe[0]);
    set_cloexec(stdin_pipe[1]);
    set_cloexec(output_pipe[0]);
    set_cloexec(output_pipe[1]);
    set_cloexec(error_pipe[0]);
    set_cloexec(error_pipe[1]);

    pid = spawn_fork();
    if (pid < 0) {
        posix_fail(err, "process fork failed");
        close_fd(&stdin_pipe[0]);
        close_fd(&stdin_pipe[1]);
        close_fd(&output_pipe[0]);
        close_fd(&output_pipe[1]);
        close_fd(&error_pipe[0]);
        close_fd(&error_pipe[1]);
        return REX_ERR_IO;
    }
    if (pid == 0) {
        close(error_pipe[0]);
        if (signal(SIGPIPE, SIG_DFL) == SIG_ERR)
            CHILD_NOTE("peer: signal(SIGPIPE) failed\n");
        if (setpgid(0, 0) != 0)
            CHILD_NOTE("peer: setpgid(0, 0) failed\n");
#if defined(REX_PORT_TEST)
        if (spawn_test_delay_ms != 0U)
            usleep(spawn_test_delay_ms * 1000U);
#endif
        if (dup2(stdin_pipe[0], STDIN_FILENO) < 0 || dup2(output_pipe[1], STDOUT_FILENO) < 0
            || dup2(output_pipe[1], STDERR_FILENO) < 0) {
            child_fail(error_pipe[1], 126);
        }
        close(stdin_pipe[0]);
        close(stdin_pipe[1]);
        close(output_pipe[0]);
        close(output_pipe[1]);
        if (req->workdir != NULL && req->workdir[0] != '\0') {
            if (chdir(req->workdir) != 0)
                child_fail(error_pipe[1], 126);
        }
        execve(shell_path, argv, environ);
        child_fail(error_pipe[1], 127);
    }
    if (setpgid(pid, pid) != 0 && errno != EACCES)
        log_posix_failure(__FILE__, __LINE__, "setpgid(parent)", errno, (unsigned long)pid);
    close_fd(&stdin_pipe[0]);
    close_fd(&output_pipe[1]);
    close_fd(&error_pipe[1]);
    {
        rex_bool timed_out = REX_FALSE;
        rex_bool has_error = REX_FALSE;
        rex_result read_result = read_exec_error(
            error_pipe[0],
            &child_error,
            req->spawn_timeout_ms,
            &has_error,
            &timed_out
        );

        if (read_result != REX_OK || has_error || timed_out) {
            int status = 0;
            close_fd(&error_pipe[0]);
            close_fd(&stdin_pipe[1]);
            close_fd(&output_pipe[0]);
            if (kill(-pid, SIGKILL) != 0 && kill(pid, SIGKILL) != 0)
                log_posix_failure(
                    __FILE__,
                    __LINE__,
                    "kill(spawn cleanup)",
                    errno,
                    (unsigned long)pid
                );
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
            }
            if (read_result == REX_ERR_INTERRUPTED) {
                rex_error_set(err, REX_ERR_INTERRUPTED, "stop requested");
                return REX_ERR_INTERRUPTED;
            }
            if (read_result != REX_OK) {
                rex_error_set(err, REX_ERR_IO, "exec status read failed");
                return REX_ERR_IO;
            }
            if (timed_out) {
                rex_error_set(err, REX_ERR_TIMEOUT, "shell start timed out");
                return REX_ERR_TIMEOUT;
            }
            rex_error_set(err, REX_ERR_INVALID, strerror(child_error));
            return REX_ERR_INVALID;
        }
    }
    close_fd(&error_pipe[0]);
    proc = (rex_proc *)calloc(1U, sizeof(*proc));
    if (proc == NULL) {
        close_fd(&stdin_pipe[1]);
        close_fd(&output_pipe[0]);
        if (kill(-pid, SIGKILL) != 0 && kill(pid, SIGKILL) != 0)
            log_posix_failure(
                __FILE__,
                __LINE__,
                "kill(spawn alloc cleanup)",
                errno,
                (unsigned long)pid
            );
        rex_error_set(err, REX_ERR_NOMEM, "process allocation failed");
        return REX_ERR_NOMEM;
    }
    proc->spawner = spawner;
    proc->blocks = blocks;
    proc->source = req->source;
    proc->pid = pid;
    proc->stdin_fd = stdin_pipe[1];
    proc->output_fd = output_pipe[0];
    rex_buf_init(&proc->stdin_queue);
    rex_buf_init(&proc->output_utf8);
    {
        int rc = pthread_mutex_init(&proc->mutex, NULL);
        if (rc != 0) {
            if (kill(-pid, SIGKILL) != 0 && kill(pid, SIGKILL) != 0)
                log_posix_failure(
                    __FILE__,
                    __LINE__,
                    "kill(mutex init cleanup)",
                    errno,
                    (unsigned long)pid
                );
            close_fd(&proc->stdin_fd);
            close_fd(&proc->output_fd);
            snprintf(
                posix_error_text,
                sizeof(posix_error_text),
                "process mutex init failed (error %d)",
                rc
            );
            rex_error_set(err, REX_ERR_IO, posix_error_text);
            rex_buf_free(&proc->stdin_queue);
            rex_buf_free(&proc->output_utf8);
            free(proc);
            return REX_ERR_IO;
        }
        rc = pthread_cond_init(&proc->cond, NULL);
        if (rc != 0) {
            if (kill(-pid, SIGKILL) != 0 && kill(pid, SIGKILL) != 0)
                log_posix_failure(
                    __FILE__,
                    __LINE__,
                    "kill(cond init cleanup)",
                    errno,
                    (unsigned long)pid
                );
            close_fd(&proc->stdin_fd);
            close_fd(&proc->output_fd);
            proc_mutex_destroy(proc);
            snprintf(
                posix_error_text,
                sizeof(posix_error_text),
                "process condition init failed (error %d)",
                rc
            );
            rex_error_set(err, REX_ERR_IO, posix_error_text);
            rex_buf_free(&proc->stdin_queue);
            rex_buf_free(&proc->output_utf8);
            free(proc);
            return REX_ERR_IO;
        }
    }
    set_nonblocking(proc->stdin_fd);
    rex_source_retain(proc->source);
    proc->next = spawner->processes;
    spawner->processes = proc;
    {
        int rc = spawn_pthread_create(&proc->writer, NULL, writer_main, proc);
        if (rc != 0) {
            proc_cancel(proc);
            snprintf(
                posix_error_text,
                sizeof(posix_error_text),
                "stdin thread creation failed (error %d)",
                rc
            );
            rex_error_set(err, REX_ERR_IO, posix_error_text);
            rex_proc_release(proc);
            return REX_ERR_IO;
        }
    }
    proc->writer_started = REX_TRUE;
    {
        int rc = spawn_pthread_create(&proc->reader, NULL, reader_main, proc);
        if (rc != 0) {
            snprintf(
                posix_error_text,
                sizeof(posix_error_text),
                "output thread creation failed (error %d)",
                rc
            );
            rex_error_set(err, REX_ERR_IO, posix_error_text);
            rex_proc_release(proc);
            return REX_ERR_IO;
        }
    }
    proc->reader_started = REX_TRUE;
    *out = proc;
    return REX_OK;
}

rex_result rex_stdin_submit(rex_proc *proc, const void *data, rex_size len, rex_error *err)
{
    rex_result result;

    if (proc == NULL || (data == NULL && len != 0U)) {
        rex_error_set(err, REX_ERR_INVALID, "invalid stdin submit");
        return REX_ERR_INVALID;
    }
    proc_lock(proc);
    if (proc->stdin_closed) {
        proc_unlock(proc);
        rex_error_set(err, REX_ERR_CLOSED, "stdin is closed");
        return REX_ERR_CLOSED;
    }
    /* The writer takes the whole queue as one batch. Refusing a second batch
       bounds pending stdin to one written and one queued slice. */
    if (proc->stdin_queue.len != 0U) {
        proc_unlock(proc);
        rex_error_set(err, REX_ERR_AGAIN, "stdin queue is full");
        return REX_ERR_AGAIN;
    }
    result = rex_buf_append(&proc->stdin_queue, data, len, err);
    if (result == REX_OK)
        proc_cond_signal(proc);
    proc_unlock(proc);
    return result;
}

void rex_stdin_close(rex_proc *proc)
{
    if (proc == NULL)
        return;
    proc_lock(proc);
    proc->stdin_closed = REX_TRUE;
    proc_cond_broadcast(proc);
    proc_unlock(proc);
}

void rex_proc_interrupt(rex_proc *proc)
{
    pid_t pid;

    if (proc == NULL)
        return;
    proc_lock(proc);
    pid = proc->pid;
    proc_unlock(proc);
    if (pid <= 0)
        return;
    if (kill(-pid, SIGINT) != 0) {
        int group_error = errno;
        if (kill(pid, SIGINT) != 0)
            log_posix_failure(
                __FILE__,
                __LINE__,
                "kill(interrupt group and pid)",
                errno,
                (unsigned long)pid
            );
        else
            log_posix_failure(
                __FILE__,
                __LINE__,
                "kill(interrupt group)",
                group_error,
                (unsigned long)pid
            );
    }
}

void rex_proc_kill(rex_proc *proc)
{
    proc_terminate(proc);
}

static void proc_release_common(rex_proc *proc, rex_bool terminate)
{
    rex_bool joined = REX_TRUE;
    int rc;

    if (proc == NULL)
        return;
    if (terminate)
        proc_cancel(proc);
    else
        proc_cancel_io(proc);
    if (proc->writer_started) {
        rc = pthread_join(proc->writer, NULL);
        if (rc != 0) {
            log_posix_failure(__FILE__, __LINE__, "pthread_join(writer)", rc, 0UL);
            joined = REX_FALSE;
        }
    }
    if (proc->reader_started) {
        rc = pthread_join(proc->reader, NULL);
        if (rc != 0) {
            log_posix_failure(__FILE__, __LINE__, "pthread_join(reader)", rc, 0UL);
            joined = REX_FALSE;
        }
    }
    if (!joined) {
        /* A worker still references this process; leave it allocated rather
           than freeing memory the worker may still touch. */
        log_posix_failure(
            __FILE__,
            __LINE__,
            "proc release abandoned",
            0,
            (unsigned long)proc->pid
        );
        return;
    }
    if (proc->pid > 0) {
        int status = 0;
        pid_t waited;
        pid_t child_pid = proc->pid;

        do {
            waited = waitpid(child_pid, &status, 0);
        } while (waited < 0 && errno == EINTR);
        if (waited < 0 && errno != ECHILD)
            log_posix_failure(
                __FILE__,
                __LINE__,
                "waitpid(proc release)",
                errno,
                (unsigned long)child_pid
            );
        proc->pid = 0;
    }
    unlink_proc(proc);
    if (proc->stdin_fd >= 0 && close(proc->stdin_fd) != 0)
        log_posix_failure(
            __FILE__,
            __LINE__,
            "close(stdin_fd)",
            errno,
            (unsigned long)proc->stdin_fd
        );
    if (proc->output_fd >= 0 && close(proc->output_fd) != 0)
        log_posix_failure(
            __FILE__,
            __LINE__,
            "close(output_fd)",
            errno,
            (unsigned long)proc->output_fd
        );
    proc->stdin_fd = -1;
    proc->output_fd = -1;
    rex_buf_free(&proc->stdin_queue);
    rex_buf_free(&proc->output_utf8);
    rc = pthread_cond_destroy(&proc->cond);
    if (rc != 0)
        log_posix_failure(__FILE__, __LINE__, "pthread_cond_destroy", rc, 0UL);
    rc = pthread_mutex_destroy(&proc->mutex);
    if (rc != 0)
        log_posix_failure(__FILE__, __LINE__, "pthread_mutex_destroy", rc, 0UL);
    rex_source_release(proc->source);
    free(proc);
}

void rex_proc_release(rex_proc *proc)
{
    proc_release_common(proc, REX_TRUE);
}

void rex_proc_release_retired(rex_proc *proc)
{
    proc_release_common(proc, REX_FALSE);
}

rex_result rex_loop_poll_event(rex_loop *loop, rex_event *event, rex_bool *has_event)
{
    if (has_event != NULL)
        *has_event = REX_FALSE;
    if (loop == NULL || event == NULL || has_event == NULL) {
        rex_log_fatal_error("loop", "invalid poll arguments");
        return REX_ERR_INVALID;
    }
    if (!pthread_equal(loop->owner_thread, pthread_self())) {
        rex_log_fatal_error("loop", "poll from non-owner thread");
        return REX_ERR_INVALID;
    }
    if (loop->reaper != NULL)
        loop->pending_children = loop->reaper(loop->reaper_ctx) != 0;
    if (rex_source_queue_poll(&loop->sources, &event->source, &event->token)) {
        *has_event = REX_TRUE;
    }
    return REX_OK;
}

rex_result
rex_loop_wait_event(rex_loop *loop, rex_event *event, rex_u32 timeout_ms, rex_bool *has_event)
{
    struct pollfd pfd;
    char drain[64];
    int result;
    rex_result polled;

    if (has_event != NULL)
        *has_event = REX_FALSE;
    if (loop == NULL || event == NULL || has_event == NULL) {
        rex_log_fatal_error("loop", "invalid wait arguments");
        return REX_ERR_INVALID;
    }
    polled = rex_loop_poll_event(loop, event, has_event);
    if (polled != REX_OK || *has_event)
        return polled;
    if (timeout_ms == 0U)
        return REX_OK;
    if (timeout_ms > 2147483647U)
        timeout_ms = 2147483647U;
    /* Legacy LinuxThreads cannot wait for a child from a different thread.
       Poll promptly on the fork owner while it owns live children. */
    if (loop->pending_children && timeout_ms > 10U)
        timeout_ms = 10U;
    pfd.fd = loop->wake_read;
    pfd.events = POLLIN;
    pfd.revents = 0;
    {
        rex_time deadline = rex_time_add(rex_time_now(), rex_duration_ms(timeout_ms));

        for (;;) {
            rex_u32 remaining;

            if (rex_stop_requested())
                return REX_ERR_INTERRUPTED;
            remaining = rex_duration_timeout_ms(rex_time_remaining(rex_time_now(), deadline));
            pfd.revents = 0;
            result = poll(&pfd, 1, (int)remaining);
            if (result >= 0)
                break;
            if (errno != EINTR) {
                log_posix_failure(__FILE__, __LINE__, "poll(loop wake)", errno, 0UL);
                return REX_ERR_IO;
            }
        }
    }
    if (result == 0)
        return rex_loop_poll_event(loop, event, has_event);
    for (;;) {
        ssize_t count = read(loop->wake_read, drain, sizeof(drain));

        if (count > 0)
            continue;
        if (count < 0 && errno == EINTR)
            continue;
        break;
    }
    return rex_loop_poll_event(loop, event, has_event);
}
