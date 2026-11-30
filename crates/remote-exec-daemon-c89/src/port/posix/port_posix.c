#define _POSIX_C_SOURCE 200112L

#include "rex/rex_buf.h"
#include "rex/rex_port.h"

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

static volatile sig_atomic_t rex_stop_flag;

static void stop_handler(int signal_number)
{
    REX_UNUSED(signal_number);
    rex_stop_flag = 1;
}

static char posix_error_text[160];

static void log_posix_failure(
    const char *file,
    int line,
    const char *api,
    int error,
    unsigned long value
)
{
    fprintf(
        stderr,
        "posix %s failed errno=%d value=%lu at %s:%d\n",
        api,
        error,
        value,
        file,
        line
    );
}

static void posix_fail(rex_error *err, const char *stage)
{
    int saved = errno;
    snprintf(
        posix_error_text,
        sizeof(posix_error_text),
        "%s (errno=%d)",
        stage,
        saved
    );
    rex_error_set(err, REX_ERR_IO, posix_error_text);
}

struct rex_port {
    rex_log_level level;
    rex_block_pool *blocks;
    pthread_mutex_t mutex;
    int wake_read;
    int wake_write;
    rex_bool wake_valid;
    rex_event *events;
    rex_size head;
    rex_size count;
    rex_size capacity;
#if defined(REX_PORT_TEST)
    unsigned fail_output_posts;
#endif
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

static void wake_byte(rex_port *port)
{
    char byte = 1;
    ssize_t result;

    if (port == NULL || !port->wake_valid)
        return;
    do {
        result = write(port->wake_write, &byte, 1U);
    } while (result < 0 && errno == EINTR);
    if (result < 0 && errno != EAGAIN && errno != EWOULDBLOCK)
        log_posix_failure(__FILE__, __LINE__, "write(port wake)", errno, (unsigned long)port->wake_write);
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
    int pipe_fds[2];

    if (out == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid port output");
        return REX_ERR_INVALID;
    }
    port = (rex_port *)calloc(1U, sizeof(*port));
    if (port == NULL) {
        rex_error_set(err, REX_ERR_NOMEM, "port allocation failed");
        return REX_ERR_NOMEM;
    }
    if (pipe(pipe_fds) != 0) {
        posix_fail(err, "port wake pipe failed");
        free(port);
        return REX_ERR_IO;
    }
    port->wake_read = pipe_fds[0];
    port->wake_write = pipe_fds[1];
    set_nonblocking(port->wake_read);
    set_nonblocking(port->wake_write);
    set_cloexec(port->wake_read);
    set_cloexec(port->wake_write);
    {
        int rc = pthread_mutex_init(&port->mutex, NULL);
        if (rc != 0) {
            close(port->wake_read);
            close(port->wake_write);
            free(port);
            snprintf(
                posix_error_text,
                sizeof(posix_error_text),
                "port mutex init failed (error %d)",
                rc
            );
            rex_error_set(err, REX_ERR_IO, posix_error_text);
            return REX_ERR_IO;
        }
    }
    port->wake_valid = REX_TRUE;
    port->level = REX_LOG_INFO;
    rex_stop_flag = 0;
    if (signal(SIGTERM, stop_handler) == SIG_ERR)
        log_posix_failure(__FILE__, __LINE__, "signal(SIGTERM)", errno, 0UL);
    if (signal(SIGINT, stop_handler) == SIG_ERR)
        log_posix_failure(__FILE__, __LINE__, "signal(SIGINT)", errno, 0UL);
    if (signal(SIGPIPE, SIG_IGN) == SIG_ERR)
        log_posix_failure(__FILE__, __LINE__, "signal(SIGPIPE)", errno, 0UL);
    *out = port;
    return REX_OK;
}

void rex_port_close(rex_port *port)
{
    if (port == NULL)
        return;
    if (port->wake_valid) {
        if (close(port->wake_read) != 0)
            log_posix_failure(__FILE__, __LINE__, "close(wake_read)", errno, (unsigned long)port->wake_read);
        if (close(port->wake_write) != 0)
            log_posix_failure(__FILE__, __LINE__, "close(wake_write)", errno, (unsigned long)port->wake_write);
        {
            int rc = pthread_mutex_destroy(&port->mutex);
            if (rc != 0)
                log_posix_failure(__FILE__, __LINE__, "pthread_mutex_destroy(port)", rc, 0UL);
        }
    }
    free(port->events);
    free(port);
}

const char *rex_port_name(const rex_port *port)
{
    REX_UNUSED(port);
    return "posix";
}

rex_result rex_port_self_path(char *path, rex_size capacity, rex_error *err)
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

rex_u64 rex_port_now_ms(rex_port *port)
{
    struct timeval tv;

    REX_UNUSED(port);
    if (gettimeofday(&tv, NULL) != 0)
        return 0U;
    return (rex_u64)tv.tv_sec * 1000U + (rex_u64)(tv.tv_usec / 1000);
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
    if (port == NULL || event == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid event post");
        return REX_ERR_INVALID;
    }
    pthread_mutex_lock(&port->mutex);
#if defined(REX_PORT_TEST)
    if (event->type == REX_EVENT_OUTPUT && port->fail_output_posts != 0U) {
        --port->fail_output_posts;
        pthread_mutex_unlock(&port->mutex);
        rex_error_set(err, REX_ERR_NOMEM, "injected output event failure");
        return REX_ERR_NOMEM;
    }
#endif
    if (!ensure_events(port, err)) {
        pthread_mutex_unlock(&port->mutex);
        return REX_ERR_NOMEM;
    }
    port->events[port->count] = *event;
    ++port->count;
    pthread_mutex_unlock(&port->mutex);
    wake_byte(port);
    return REX_OK;
}

#if defined(REX_PORT_TEST)
void rex_port_test_fail_output_posts(rex_port *port, unsigned count)
{
    pthread_mutex_lock(&port->mutex);
    port->fail_output_posts = count;
    pthread_mutex_unlock(&port->mutex);
}
#endif

void rex_port_wake(rex_port *port)
{
    wake_byte(port);
}

int rex_port_stop_requested(const rex_port *port)
{
    REX_UNUSED(port);
    return rex_stop_flag != 0;
}

typedef struct rex_wait rex_wait;

struct rex_wait {
    pthread_mutex_t mutex;
    rex_port *port;
    rex_u64 token;
    pid_t pid;
    rex_proc *proc;
    unsigned refs;
};

struct rex_proc {
    rex_port *port;
    rex_u64 token;
    pid_t pid;
    int stdin_fd;
    int output_fd;
    pthread_t reader;
    pthread_t writer;
    rex_bool reader_started;
    rex_bool writer_started;
    rex_wait *wait;
    pthread_mutex_t mutex;
    pthread_cond_t cond;
    rex_buf stdin_queue;
    rex_bool stdin_closed;
    rex_bool stdin_abort;
    rex_bool stopping;
    rex_bool output_finish;
    rex_u32 output_window_bytes;
    rex_u64 output_produced;
    rex_u64 output_limit;
    rex_u64 output_pending;
    rex_bool capture_failed;
};

/* Only the reader produces bytes; the loop can only increase the limit.
   Its read budget therefore remains valid until that reader posts output. */
static rex_size proc_output_budget(rex_proc *proc, rex_size capacity)
{
    rex_u64 available;

    pthread_mutex_lock(&proc->mutex);
    available = proc->output_limit > proc->output_produced
        ? proc->output_limit - proc->output_produced : 0U;
    if (proc->output_window_bytes != 0U && available < capacity)
        capacity = (rex_size)available;
    pthread_mutex_unlock(&proc->mutex);
    return capacity;
}

void rex_proc_output_advance(rex_proc *proc, rex_u64 submitted_offset)
{
    rex_u64 limit;

    if (proc == NULL)
        return;
    pthread_mutex_lock(&proc->mutex);
    if (proc->output_window_bytes != 0U) {
        limit = submitted_offset + (rex_u64)proc->output_window_bytes;
        if (limit < submitted_offset)
            limit = (rex_u64)-1;
        if (limit > proc->output_limit)
            proc->output_limit = limit;
    }
    pthread_mutex_unlock(&proc->mutex);
}

void rex_proc_output_consumed(rex_proc *proc, rex_size len)
{
    if (proc == NULL)
        return;
    pthread_mutex_lock(&proc->mutex);
    if (proc->output_pending >= (rex_u64)len)
        proc->output_pending -= (rex_u64)len;
    pthread_mutex_unlock(&proc->mutex);
}

rex_bool rex_proc_output_failed(rex_proc *proc)
{
    rex_bool failed;

    if (proc == NULL)
        return REX_FALSE;
    pthread_mutex_lock(&proc->mutex);
    failed = proc->capture_failed && proc->output_pending == 0U;
    pthread_mutex_unlock(&proc->mutex);
    return failed;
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

    memset(&event, 0, sizeof(event));
    event.type = type;
    event.token = proc->token;
    event.proc = proc;
    event.block = block;
    event.len = len;
    event.code = code;
    event.signal = signal_number;
    event.result = result;
    if (type == REX_EVENT_OUTPUT) {
        pthread_mutex_lock(&proc->mutex);
        proc->output_produced += (rex_u64)len;
        proc->output_pending += (rex_u64)len;
        pthread_mutex_unlock(&proc->mutex);
    }
    {
        rex_result post_result = rex_port_post_event(proc->port, &event, NULL);
        if (post_result == REX_OK)
            return REX_TRUE;
        log_posix_failure(__FILE__, __LINE__, "rex_port_post_event",
            (int)post_result, (unsigned long)event.token);
        if (type == REX_EVENT_OUTPUT || type == REX_EVENT_OUTPUT_EOF
            || type == REX_EVENT_ERROR) {
            pthread_mutex_lock(&proc->mutex);
            if (type == REX_EVENT_OUTPUT)
                proc->output_pending -= (rex_u64)len;
            proc->capture_failed = REX_TRUE;
            pthread_mutex_unlock(&proc->mutex);
            rex_port_wake(proc->port);
        }
        if (block != NULL)
            rex_block_release(proc->port->blocks, block);
    }
    return REX_FALSE;
}

static rex_bool proc_is_stopping(rex_proc *proc)
{
    rex_bool stopping;

    pthread_mutex_lock(&proc->mutex);
    stopping = proc->stopping;
    pthread_mutex_unlock(&proc->mutex);
    return stopping;
}

static rex_bool proc_output_finish(rex_proc *proc)
{
    rex_bool finish;

    pthread_mutex_lock(&proc->mutex);
    finish = proc->output_finish;
    pthread_mutex_unlock(&proc->mutex);
    return finish;
}

void rex_proc_finish_output(rex_proc *proc)
{
    if (proc == NULL)
        return;
    pthread_mutex_lock(&proc->mutex);
    proc->output_finish = REX_TRUE;
    pthread_mutex_unlock(&proc->mutex);
}

static rex_bool proc_stdin_abort(rex_proc *proc)
{
    rex_bool abort;

    pthread_mutex_lock(&proc->mutex);
    abort = proc->stdin_abort;
    pthread_mutex_unlock(&proc->mutex);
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
        if (ready <= 0)
            continue;
        written = write(proc->stdin_fd, data + offset, len - offset);
        if (written < 0) {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                continue;
            return 0;
        }
        if (written == 0)
            return 0;
        offset += (rex_size)written;
    }
    return 1;
}

static void *reader_main(void *argument)
{
    rex_proc *proc = (rex_proc *)argument;
    rex_bool eof_reported = REX_FALSE;
    rex_bool output_failed = REX_FALSE;
    rex_bool finish_selected = REX_FALSE;
    rex_size finish_remaining = 0U;

    for (;;) {
        rex_block *block = NULL;
        ssize_t count = 0;
        struct pollfd pfd;
        int ready;

        while (block == NULL && !proc_is_stopping(proc)) {
            block = rex_block_acquire(proc->port->blocks);
            if (block == NULL)
                poll(NULL, 0, 1);
        }
        if (block == NULL)
            break;
        if (!finish_selected && proc_output_finish(proc)) {
            int available = 0;
            if (ioctl(proc->output_fd, FIONREAD, &available) == 0
                && available > 0)
                finish_remaining = (rex_size)available;
            finish_selected = REX_TRUE;
        }
        if (finish_selected && finish_remaining == 0U) {
            rex_block_release(proc->port->blocks, block);
            post_proc_event(proc, REX_EVENT_OUTPUT_EOF, NULL, 0U, 0, 0, REX_OK);
            eof_reported = REX_TRUE;
            break;
        }
        pfd.fd = proc->output_fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        do {
            ready = poll(&pfd, 1, 100);
        } while (ready < 0 && errno == EINTR);
        if (ready == 0) {
            rex_block_release(proc->port->blocks, block);
            if (finish_selected)
                finish_remaining = 0U;
            continue;
        }
        if (ready < 0) {
            rex_block_release(proc->port->blocks, block);
            post_proc_event(proc, REX_EVENT_ERROR, NULL, 0U, 0, 0, REX_ERR_IO);
            output_failed = REX_TRUE;
            break;
        }
        {
            rex_size limit = proc_output_budget(proc, block->cap);
            if (limit == 0U) {
                rex_block_release(proc->port->blocks, block);
                poll(NULL, 0, 1);
                continue;
            }
            if (finish_selected && limit > finish_remaining)
                limit = finish_remaining;
            do {
                count = read(proc->output_fd, block->data, limit);
            } while (count < 0 && errno == EINTR);
        }
        if (count > 0) {
            block->len = (rex_size)count;
            if (finish_selected && finish_remaining >= (rex_size)count)
                finish_remaining -= (rex_size)count;
            if (!post_proc_event(proc, REX_EVENT_OUTPUT, block, block->len, 0, 0, REX_OK)) {
                output_failed = REX_TRUE;
                break;
            }
            continue;
        }
        rex_block_release(proc->port->blocks, block);
        if (count < 0) {
            post_proc_event(proc, REX_EVENT_ERROR, NULL, 0U, 0, 0, REX_ERR_IO);
            output_failed = REX_TRUE;
            break;
        }
        post_proc_event(proc, REX_EVENT_OUTPUT_EOF, NULL, 0U, 0, 0, REX_OK);
        eof_reported = REX_TRUE;
        break;
    }
    if (!eof_reported && !output_failed)
        post_proc_event(proc, REX_EVENT_OUTPUT_EOF, NULL, 0U, 0, 0, REX_OK);
    if (proc->output_fd >= 0) {
        close(proc->output_fd);
        proc->output_fd = -1;
    }
    return NULL;
}

static void *writer_main(void *argument)
{
    rex_proc *proc = (rex_proc *)argument;

    for (;;) {
        rex_buf batch;
        rex_bool closed;

        rex_buf_init(&batch);
        pthread_mutex_lock(&proc->mutex);
        while (!proc->stdin_closed && proc->stdin_queue.len == 0)
            pthread_cond_wait(&proc->cond, &proc->mutex);
        if (proc->stdin_queue.len != 0U) {
            batch = proc->stdin_queue;
            rex_buf_init(&proc->stdin_queue);
        }
        closed = proc->stdin_closed;
        pthread_mutex_unlock(&proc->mutex);

        if (batch.len != 0U) {
            int ok = write_batch(proc, batch.data, batch.len);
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
            if (!ok) {
                pthread_mutex_lock(&proc->mutex);
                proc->stdin_closed = REX_TRUE;
                pthread_mutex_unlock(&proc->mutex);
            }
        }
        if (closed && batch.len == 0U) {
            if (proc->stdin_fd >= 0) {
                close(proc->stdin_fd);
                proc->stdin_fd = -1;
            }
            post_proc_event(proc, REX_EVENT_STDIN_DONE, NULL, 0U, 0, 0, REX_OK);
            break;
        }
    }
    return NULL;
}

static rex_wait *wait_create(rex_proc *proc)
{
    rex_wait *wait = (rex_wait *)calloc(1U, sizeof(*wait));

    if (wait == NULL)
        return NULL;
    if (pthread_mutex_init(&wait->mutex, NULL) != 0) {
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

static void wait_detach(rex_wait *wait)
{
    rex_bool free_here;

    if (wait == NULL)
        return;
    pthread_mutex_lock(&wait->mutex);
    wait->port = NULL;
    wait->proc = NULL;
    free_here = (--wait->refs == 0U);
    pthread_mutex_unlock(&wait->mutex);
    if (free_here) {
        pthread_mutex_destroy(&wait->mutex);
        free(wait);
    }
}

static void *waiter_main(void *argument)
{
    rex_wait *wait = (rex_wait *)argument;
    int status = 0;
    int code = 1;
    int signal_number = 0;
    pid_t result;
    rex_event event;
    rex_bool free_here;

    do {
        result = waitpid(wait->pid, &status, 0);
    } while (result < 0 && errno == EINTR);
    if (result >= 0) {
        if (WIFEXITED(status))
            code = WEXITSTATUS(status);
        else if (WIFSIGNALED(status)) {
            signal_number = WTERMSIG(status);
            code = 0;
        }
    }
    memset(&event, 0, sizeof(event));
    event.type = REX_EVENT_EXIT;
    event.token = wait->token;
    event.code = code;
    event.signal = signal_number;
    event.result = REX_OK;

    pthread_mutex_lock(&wait->mutex);
    if (wait->proc != NULL) {
        pthread_mutex_lock(&wait->proc->mutex);
        wait->proc->pid = 0;
        pthread_mutex_unlock(&wait->proc->mutex);
        event.proc = wait->proc;
    }
    if (wait->port != NULL)
        (void)rex_port_post_event(wait->port, &event, NULL);
    free_here = (--wait->refs == 0U);
    pthread_mutex_unlock(&wait->mutex);
    if (free_here) {
        pthread_mutex_destroy(&wait->mutex);
        free(wait);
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
            log_posix_failure(__FILE__, __LINE__, "kill(proc group and pid)", errno, (unsigned long)pid);
        else
            log_posix_failure(__FILE__, __LINE__, "kill(proc group)", group_error, (unsigned long)pid);
    }
}

static void proc_terminate(rex_proc *proc)
{
    pid_t pid;

    if (proc == NULL)
        return;
    pthread_mutex_lock(&proc->mutex);
    proc->stdin_closed = REX_TRUE;
    proc->stdin_abort = REX_TRUE;
    pid = proc->pid;
    pthread_cond_broadcast(&proc->cond);
    pthread_mutex_unlock(&proc->mutex);
    kill_group(pid);
}

static void proc_cancel_io(rex_proc *proc)
{
    if (proc == NULL)
        return;
    pthread_mutex_lock(&proc->mutex);
    proc->stopping = REX_TRUE;
    proc->stdin_closed = REX_TRUE;
    proc->stdin_abort = REX_TRUE;
    pthread_cond_broadcast(&proc->cond);
    pthread_mutex_unlock(&proc->mutex);
}

static void proc_cancel(rex_proc *proc)
{
    pid_t pid;

    if (proc == NULL)
        return;
    pthread_mutex_lock(&proc->mutex);
    proc->stopping = REX_TRUE;
    proc->stdin_closed = REX_TRUE;
    proc->stdin_abort = REX_TRUE;
    pid = proc->pid;
    pthread_cond_broadcast(&proc->cond);
    pthread_mutex_unlock(&proc->mutex);
    kill_group(pid);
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
            snprintf(
                candidate,
                sizeof(candidate),
                "%.*s/%s",
                (int)length,
                cursor,
                shell
            );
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

static int read_exec_error(
    int fd,
    int *child_error,
    rex_u32 timeout_ms,
    rex_bool *timed_out
)
{
    char *bytes = (char *)child_error;
    size_t offset = 0U;
    struct pollfd pfd;

    *timed_out = REX_FALSE;
    pfd.fd = fd;
    pfd.events = POLLIN;
    pfd.revents = 0;
    for (;;) {
        int ready = poll(&pfd, 1, (timeout_ms == 0U) ? 5000 : (int)timeout_ms);
        if (ready > 0)
            break;
        if (ready == 0) {
            *timed_out = REX_TRUE;
            return 0;
        }
        if (errno != EINTR)
            return -1;
    }
    while (offset < sizeof(*child_error)) {
        ssize_t count = read(fd, bytes + offset, sizeof(*child_error) - offset);
        if (count > 0) {
            offset += (size_t)count;
            continue;
        }
        if (count < 0 && errno == EINTR)
            continue;
        if (count < 0)
            return -1;
        break;
    }
    return (offset == sizeof(*child_error)) ? 1 : 0;
}

rex_result rex_spawn(
    rex_port *port,
    const rex_spawn_req *req,
    rex_u64 token,
    rex_proc **out,
    rex_error *err
)
{
    int stdin_pipe[2] = { -1, -1 };
    int output_pipe[2] = { -1, -1 };
    int error_pipe[2] = { -1, -1 };
    const char *shell;
    char shell_path[4096];
    char *argv[5];
    int argc = 0;
    pid_t pid;
    rex_proc *proc;
    int child_error = 0;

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

    if (pipe(stdin_pipe) != 0) {
        posix_fail(err, "stdin pipe creation failed");
        return REX_ERR_IO;
    }
    if (pipe(output_pipe) != 0) {
        posix_fail(err, "output pipe creation failed");
        close_fd(&stdin_pipe[0]);
        close_fd(&stdin_pipe[1]);
        return REX_ERR_IO;
    }
    if (pipe(error_pipe) != 0) {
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

    pid = fork();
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
        if (dup2(stdin_pipe[0], STDIN_FILENO) < 0
            || dup2(output_pipe[1], STDOUT_FILENO) < 0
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
        int has_error = read_exec_error(
            error_pipe[0],
            &child_error,
            req->spawn_timeout_ms,
            &timed_out
        );
        if (has_error != 0 || timed_out) {
            int status = 0;
            close_fd(&error_pipe[0]);
            close_fd(&stdin_pipe[1]);
            close_fd(&output_pipe[0]);
            if (kill(-pid, SIGKILL) != 0 && kill(pid, SIGKILL) != 0)
                log_posix_failure(__FILE__, __LINE__, "kill(spawn cleanup)", errno, (unsigned long)pid);
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
            }
            if (has_error < 0) {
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
            log_posix_failure(__FILE__, __LINE__, "kill(spawn alloc cleanup)", errno, (unsigned long)pid);
        rex_error_set(err, REX_ERR_NOMEM, "process allocation failed");
        return REX_ERR_NOMEM;
    }
    proc->port = port;
    proc->token = token;
    proc->output_window_bytes = req->output_window_bytes;
    proc->output_limit = (rex_u64)req->output_window_bytes;
    proc->pid = pid;
    proc->stdin_fd = stdin_pipe[1];
    proc->output_fd = output_pipe[0];
    {
        int rc = pthread_mutex_init(&proc->mutex, NULL);
        if (rc != 0) {
            if (kill(-pid, SIGKILL) != 0 && kill(pid, SIGKILL) != 0)
                log_posix_failure(__FILE__, __LINE__, "kill(mutex init cleanup)", errno, (unsigned long)pid);
            close_fd(&proc->stdin_fd);
            close_fd(&proc->output_fd);
            snprintf(
                posix_error_text,
                sizeof(posix_error_text),
                "process mutex init failed (error %d)",
                rc
            );
            rex_error_set(err, REX_ERR_IO, posix_error_text);
            free(proc);
            return REX_ERR_IO;
        }
        rc = pthread_cond_init(&proc->cond, NULL);
        if (rc != 0) {
            if (kill(-pid, SIGKILL) != 0 && kill(pid, SIGKILL) != 0)
                log_posix_failure(__FILE__, __LINE__, "kill(cond init cleanup)", errno, (unsigned long)pid);
            close_fd(&proc->stdin_fd);
            close_fd(&proc->output_fd);
            pthread_mutex_destroy(&proc->mutex);
            snprintf(
                posix_error_text,
                sizeof(posix_error_text),
                "process condition init failed (error %d)",
                rc
            );
            rex_error_set(err, REX_ERR_IO, posix_error_text);
            free(proc);
            return REX_ERR_IO;
        }
    }
    rex_buf_init(&proc->stdin_queue);
    set_nonblocking(proc->stdin_fd);
    proc->wait = wait_create(proc);
    if (proc->wait == NULL) {
        int status = 0;
        pid_t waited;
        proc_cancel(proc);
        do {
            waited = waitpid(proc->pid, &status, 0);
        } while (waited < 0 && errno == EINTR);
        if (waited < 0)
            log_posix_failure(__FILE__, __LINE__, "waitpid(waiter init)", errno, (unsigned long)proc->pid);
        if (proc->stdin_fd >= 0)
            close(proc->stdin_fd);
        if (proc->output_fd >= 0)
            close(proc->output_fd);
        pthread_cond_destroy(&proc->cond);
        pthread_mutex_destroy(&proc->mutex);
        rex_error_set(err, REX_ERR_NOMEM, "waiter allocation failed");
        free(proc);
        return REX_ERR_NOMEM;
    }
    {
        pthread_t waiter;
        int rc = pthread_create(&waiter, NULL, waiter_main, proc->wait);
        if (rc != 0) {
            int status = 0;
            pid_t waited;
            wait_detach(proc->wait);
            proc->wait = NULL;
            proc_cancel(proc);
            do {
                waited = waitpid(proc->pid, &status, 0);
            } while (waited < 0 && errno == EINTR);
            if (waited < 0)
                log_posix_failure(__FILE__, __LINE__, "waitpid(waiter init)", errno, (unsigned long)proc->pid);
            if (proc->stdin_fd >= 0)
                close(proc->stdin_fd);
            if (proc->output_fd >= 0)
                close(proc->output_fd);
            pthread_cond_destroy(&proc->cond);
            pthread_mutex_destroy(&proc->mutex);
            snprintf(
                posix_error_text,
                sizeof(posix_error_text),
                "waiter thread creation failed (error %d)",
                rc
            );
            rex_error_set(err, REX_ERR_IO, posix_error_text);
            free(proc);
            return REX_ERR_IO;
        }
        {
            int detach_rc = pthread_detach(waiter);
            if (detach_rc != 0)
                log_posix_failure(__FILE__, __LINE__, "pthread_detach(waiter)", detach_rc, 0UL);
        }
    }
    {
        int rc = pthread_create(&proc->writer, NULL, writer_main, proc);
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
        int rc = pthread_create(&proc->reader, NULL, reader_main, proc);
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
    post_proc_event(proc, REX_EVENT_SPAWNED, NULL, 0U, 0, 0, REX_OK);
    return REX_OK;
}

rex_result rex_stdin_submit(rex_proc *proc, const void *data, rex_size len, rex_error *err)
{
    rex_result result;

    if (proc == NULL || (data == NULL && len != 0U)) {
        rex_error_set(err, REX_ERR_INVALID, "invalid stdin submit");
        return REX_ERR_INVALID;
    }
    pthread_mutex_lock(&proc->mutex);
    if (proc->stdin_closed) {
        pthread_mutex_unlock(&proc->mutex);
        rex_error_set(err, REX_ERR_CLOSED, "stdin is closed");
        return REX_ERR_CLOSED;
    }
    result = rex_buf_append(&proc->stdin_queue, data, len, err);
    if (result == REX_OK)
        pthread_cond_signal(&proc->cond);
    pthread_mutex_unlock(&proc->mutex);
    return result;
}

void rex_stdin_close(rex_proc *proc)
{
    if (proc == NULL)
        return;
    pthread_mutex_lock(&proc->mutex);
    proc->stdin_closed = REX_TRUE;
    pthread_cond_broadcast(&proc->cond);
    pthread_mutex_unlock(&proc->mutex);
}

void rex_proc_interrupt(rex_proc *proc)
{
    pid_t pid;

    if (proc == NULL)
        return;
    pthread_mutex_lock(&proc->mutex);
    pid = proc->pid;
    pthread_mutex_unlock(&proc->mutex);
    if (pid <= 0)
        return;
    if (kill(-pid, SIGINT) != 0) {
        int group_error = errno;
        if (kill(pid, SIGINT) != 0)
            log_posix_failure(__FILE__, __LINE__, "kill(interrupt group and pid)", errno, (unsigned long)pid);
        else
            log_posix_failure(__FILE__, __LINE__, "kill(interrupt group)", group_error, (unsigned long)pid);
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
    wait_detach(proc->wait);
    proc->wait = NULL;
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
        log_posix_failure(__FILE__, __LINE__, "proc release abandoned", 0, (unsigned long)proc->pid);
        return;
    }
    if (proc->stdin_fd >= 0 && close(proc->stdin_fd) != 0)
        log_posix_failure(__FILE__, __LINE__, "close(stdin_fd)", errno, (unsigned long)proc->stdin_fd);
    if (proc->output_fd >= 0 && close(proc->output_fd) != 0)
        log_posix_failure(__FILE__, __LINE__, "close(output_fd)", errno, (unsigned long)proc->output_fd);
    proc->stdin_fd = -1;
    proc->output_fd = -1;
    rex_buf_free(&proc->stdin_queue);
    rc = pthread_cond_destroy(&proc->cond);
    if (rc != 0)
        log_posix_failure(__FILE__, __LINE__, "pthread_cond_destroy", rc, 0UL);
    rc = pthread_mutex_destroy(&proc->mutex);
    if (rc != 0)
        log_posix_failure(__FILE__, __LINE__, "pthread_mutex_destroy", rc, 0UL);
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

int rex_port_poll_event(rex_port *port, rex_event *event)
{
    int found;

    if (port == NULL || event == NULL)
        return 0;
    pthread_mutex_lock(&port->mutex);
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
    pthread_mutex_unlock(&port->mutex);
    return found;
}

int rex_port_wait_event(rex_port *port, rex_event *event, rex_u32 timeout_ms)
{
    struct pollfd pfd;
    char drain[64];
    int result;

    if (port == NULL || event == NULL)
        return 0;
    if (rex_port_poll_event(port, event))
        return 1;
    if (timeout_ms == 0U)
        return 0;
    if (timeout_ms > 2147483647U)
        timeout_ms = 2147483647U;
    pfd.fd = port->wake_read;
    pfd.events = POLLIN;
    pfd.revents = 0;
    do {
        result = poll(&pfd, 1, (int)timeout_ms);
    } while (result < 0 && errno == EINTR);
    if (result <= 0)
        return 0;
    while (read(port->wake_read, drain, sizeof(drain)) > 0) {
    }
    return rex_port_poll_event(port, event);
}


void rex_port_log_line(rex_port *port, rex_log_level level, const char *line)
{
    if (port == NULL || level == REX_LOG_OFF || level > port->level)
        return;
    fprintf(stderr, "%s\n", (line != NULL) ? line : "");
    fflush(stderr);
}
