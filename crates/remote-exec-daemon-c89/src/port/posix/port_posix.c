#define _POSIX_C_SOURCE 200809L

#include "rex/rex_buf.h"
#include "rex/rex_port.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

static volatile sig_atomic_t rex_stop_flag;

static void stop_handler(int signal_number)
{
    (void)signal_number;
    rex_stop_flag = 1;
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
};

static void set_nonblocking(int fd)
{
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0)
        (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

static void set_cloexec(int fd)
{
    int flags = fcntl(fd, F_GETFD, 0);
    if (flags >= 0)
        (void)fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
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
        free(port);
        rex_error_set(err, REX_ERR_IO, "port wake pipe failed");
        return REX_ERR_IO;
    }
    port->wake_read = pipe_fds[0];
    port->wake_write = pipe_fds[1];
    set_nonblocking(port->wake_read);
    set_nonblocking(port->wake_write);
    set_cloexec(port->wake_read);
    set_cloexec(port->wake_write);
    if (pthread_mutex_init(&port->mutex, NULL) != 0) {
        close(port->wake_read);
        close(port->wake_write);
        free(port);
        rex_error_set(err, REX_ERR_IO, "port mutex init failed");
        return REX_ERR_IO;
    }
    port->wake_valid = REX_TRUE;
    port->level = REX_LOG_INFO;
    rex_stop_flag = 0;
    (void)signal(SIGTERM, stop_handler);
    (void)signal(SIGINT, stop_handler);
    *out = port;
    return REX_OK;
}

void rex_port_close(rex_port *port)
{
    if (port == NULL)
        return;
    if (port->wake_valid) {
        close(port->wake_read);
        close(port->wake_write);
        pthread_mutex_destroy(&port->mutex);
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
#if defined(__linux__)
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
    struct timespec ts;

    REX_UNUSED(port);
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return 0U;
    return (rex_u64)ts.tv_sec * 1000U + (rex_u64)(ts.tv_nsec / 1000000L);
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

void rex_port_wake(rex_port *port)
{
    wake_byte(port);
}

int rex_port_stop_requested(const rex_port *port)
{
    REX_UNUSED(port);
    return rex_stop_flag != 0;
}

struct rex_proc {
    rex_port *port;
    rex_u64 token;
    pid_t pid;
    int stdin_fd;
    int output_fd;
    pthread_t reader;
    pthread_t writer;
    pthread_t waiter;
    rex_bool reader_started;
    rex_bool writer_started;
    rex_bool waiter_started;
    pthread_mutex_t mutex;
    pthread_cond_t cond;
    rex_buf stdin_queue;
    rex_bool stdin_closed;
    rex_bool stopping;
    rex_bool output_paused;
    rex_bool exit_reported;
    int exit_code;
    int exit_signal;
};

static rex_bool proc_output_paused(rex_proc *proc)
{
    rex_bool paused;

    pthread_mutex_lock(&proc->mutex);
    paused = proc->output_paused;
    pthread_mutex_unlock(&proc->mutex);
    return paused;
}

void rex_proc_set_output_paused(rex_proc *proc, rex_bool paused)
{
    if (proc == NULL)
        return;
    pthread_mutex_lock(&proc->mutex);
    proc->output_paused = paused;
    pthread_mutex_unlock(&proc->mutex);
}


static void post_proc_event(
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
    if (rex_port_post_event(proc->port, &event, NULL) != REX_OK && block != NULL)
        rex_block_release(proc->port->blocks, block);
}

static rex_bool proc_is_stopping(rex_proc *proc)
{
    rex_bool stopping;

    pthread_mutex_lock(&proc->mutex);
    stopping = proc->stopping;
    pthread_mutex_unlock(&proc->mutex);
    return stopping;
}

static int write_batch(rex_proc *proc, const rex_u8 *data, rex_size len)
{
    rex_size offset = 0U;

    while (offset < len) {
        struct pollfd pfd;
        int ready;
        ssize_t written;

        if (proc_is_stopping(proc))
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

    for (;;) {
        rex_block *block = NULL;
        ssize_t count = 0;
        struct pollfd pfd;
        int ready;

        while (block == NULL && !proc_is_stopping(proc)) {
            struct timespec delay;
            if (proc_output_paused(proc)) {
                delay.tv_sec = 0;
                delay.tv_nsec = 1000000L;
                nanosleep(&delay, NULL);
                continue;
            }
            block = rex_block_acquire(proc->port->blocks);
            if (block == NULL) {
                pfd.fd = proc->output_fd;
                pfd.events = POLLIN;
                pfd.revents = 0;
                (void)poll(&pfd, 1, 10);
            }
        }
        if (block == NULL)
            break;
        if (proc_output_paused(proc)) {
            rex_block_release(proc->port->blocks, block);
            {
                struct timespec delay;
                delay.tv_sec = 0;
                delay.tv_nsec = 1000000L;
                nanosleep(&delay, NULL);
            }
            continue;
        }
        pfd.fd = proc->output_fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        do {
            ready = poll(&pfd, 1, 100);
        } while (ready < 0 && errno == EINTR);
        if (ready == 0) {
            rex_block_release(proc->port->blocks, block);
            continue;
        }
        if (ready < 0) {
            rex_block_release(proc->port->blocks, block);
            post_proc_event(proc, REX_EVENT_ERROR, NULL, 0U, 0, 0, REX_ERR_IO);
            break;
        }
        do {
            count = read(proc->output_fd, block->data, block->cap);
        } while (count < 0 && errno == EINTR);
        if (count > 0) {
            block->len = (rex_size)count;
            post_proc_event(proc, REX_EVENT_OUTPUT, block, block->len, 0, 0, REX_OK);
            continue;
        }
        rex_block_release(proc->port->blocks, block);
        if (count < 0) {
            post_proc_event(proc, REX_EVENT_ERROR, NULL, 0U, 0, 0, REX_ERR_IO);
            break;
        }
        post_proc_event(proc, REX_EVENT_OUTPUT_EOF, NULL, 0U, 0, 0, REX_OK);
        break;
    }
    if (!eof_reported)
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

static void *waiter_main(void *argument)
{
    rex_proc *proc = (rex_proc *)argument;
    int status = 0;
    int code = 1;
    int signal_number = 0;
    pid_t result;

    do {
        result = waitpid(proc->pid, &status, 0);
    } while (result < 0 && errno == EINTR);
    if (result >= 0) {
        if (WIFEXITED(status))
            code = WEXITSTATUS(status);
        else if (WIFSIGNALED(status)) {
            signal_number = WTERMSIG(status);
            code = 0;
        }
    }
    pthread_mutex_lock(&proc->mutex);
    proc->exit_reported = REX_TRUE;
    proc->pid = 0;
    proc->exit_code = code;
    proc->exit_signal = signal_number;
    pthread_mutex_unlock(&proc->mutex);
    post_proc_event(
        proc,
        REX_EVENT_EXIT,
        NULL,
        0U,
        code,
        signal_number,
        REX_OK
    );
    return NULL;
}

static void proc_stop(rex_proc *proc)
{
    pid_t pid;

    if (proc == NULL)
        return;
    pthread_mutex_lock(&proc->mutex);
    proc->stopping = REX_TRUE;
    proc->stdin_closed = REX_TRUE;
    pid = proc->pid;
    pthread_cond_broadcast(&proc->cond);
    pthread_mutex_unlock(&proc->mutex);
    if (pid > 0 && kill(-pid, SIGKILL) != 0)
        (void)kill(pid, SIGKILL);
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

static void child_fail(int error_fd, int code)
{
    int error = errno;
    ssize_t ignored = write(error_fd, &error, sizeof(error));
    (void)ignored;
    _exit(code);
}

static void close_fd(int *fd)
{
    if (*fd >= 0) {
        close(*fd);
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
        rex_error_set(err, REX_ERR_IO, "stdin pipe creation failed");
        return REX_ERR_IO;
    }
    if (pipe(output_pipe) != 0) {
        close_fd(&stdin_pipe[0]);
        close_fd(&stdin_pipe[1]);
        rex_error_set(err, REX_ERR_IO, "output pipe creation failed");
        return REX_ERR_IO;
    }
    if (pipe(error_pipe) != 0) {
        close_fd(&stdin_pipe[0]);
        close_fd(&stdin_pipe[1]);
        close_fd(&output_pipe[0]);
        close_fd(&output_pipe[1]);
        rex_error_set(err, REX_ERR_IO, "exec status pipe creation failed");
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
        close_fd(&stdin_pipe[0]);
        close_fd(&stdin_pipe[1]);
        close_fd(&output_pipe[0]);
        close_fd(&output_pipe[1]);
        close_fd(&error_pipe[0]);
        close_fd(&error_pipe[1]);
        rex_error_set(err, REX_ERR_IO, "process fork failed");
        return REX_ERR_IO;
    }
    if (pid == 0) {
        close(error_pipe[0]);
        (void)signal(SIGPIPE, SIG_DFL);
        (void)setpgid(0, 0);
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
    (void)setpgid(pid, pid);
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
            (void)kill(-pid, SIGKILL);
            (void)kill(pid, SIGKILL);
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
        (void)kill(-pid, SIGKILL);
        (void)kill(pid, SIGKILL);
        rex_error_set(err, REX_ERR_NOMEM, "process allocation failed");
        return REX_ERR_NOMEM;
    }
    proc->port = port;
    proc->token = token;
    proc->pid = pid;
    proc->stdin_fd = stdin_pipe[1];
    proc->output_fd = output_pipe[0];
    pthread_mutex_init(&proc->mutex, NULL);
    pthread_cond_init(&proc->cond, NULL);
    rex_buf_init(&proc->stdin_queue);
    if (pthread_create(&proc->writer, NULL, writer_main, proc) != 0) {
        proc_stop(proc);
        rex_error_set(err, REX_ERR_IO, "stdin thread creation failed");
        rex_proc_release(proc);
        return REX_ERR_IO;
    }
    proc->writer_started = REX_TRUE;
    if (pthread_create(&proc->reader, NULL, reader_main, proc) != 0) {
        rex_error_set(err, REX_ERR_IO, "output thread creation failed");
        rex_proc_release(proc);
        return REX_ERR_IO;
    }
    proc->reader_started = REX_TRUE;
    if (pthread_create(&proc->waiter, NULL, waiter_main, proc) != 0) {
        rex_error_set(err, REX_ERR_IO, "waiter thread creation failed");
        rex_proc_release(proc);
        return REX_ERR_IO;
    }
    proc->waiter_started = REX_TRUE;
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
    if (kill(-pid, SIGINT) != 0)
        (void)kill(pid, SIGINT);
}

void rex_proc_kill(rex_proc *proc)
{
    if (proc == NULL)
        return;
    proc_stop(proc);
}

void rex_proc_release(rex_proc *proc)
{
    if (proc == NULL)
        return;
    proc_stop(proc);
    if (proc->writer_started)
        pthread_join(proc->writer, NULL);
    if (proc->reader_started)
        pthread_join(proc->reader, NULL);
    if (proc->waiter_started) {
        pthread_join(proc->waiter, NULL);
    } else if (proc->pid > 0) {
        int status = 0;
        while (waitpid(proc->pid, &status, 0) < 0 && errno == EINTR) {
        }
    }
    if (proc->stdin_fd >= 0)
        close(proc->stdin_fd);
    if (proc->output_fd >= 0)
        close(proc->output_fd);
    rex_buf_free(&proc->stdin_queue);
    pthread_cond_destroy(&proc->cond);
    pthread_mutex_destroy(&proc->mutex);
    free(proc);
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

void rex_port_log(rex_port *port, rex_log_level level, const char *message)
{
    if (port == NULL || level == REX_LOG_OFF || level > port->level)
        return;
    fprintf(
        stderr,
        "[posix][%s] %s\n",
        rex_log_level_name(level),
        (message != NULL) ? message : ""
    );
}
