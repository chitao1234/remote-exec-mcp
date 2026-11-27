#define _POSIX_C_SOURCE 200809L

#include "rex/rex_port.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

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

struct rex_proc {
    int unused;
};

static void set_nonblocking(int fd)
{
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0)
        (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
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
    if (pthread_mutex_init(&port->mutex, NULL) != 0) {
        close(port->wake_read);
        close(port->wake_write);
        free(port);
        rex_error_set(err, REX_ERR_IO, "port mutex init failed");
        return REX_ERR_IO;
    }
    port->wake_valid = REX_TRUE;
    port->level = REX_LOG_INFO;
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

rex_result rex_spawn(rex_port *port, const rex_spawn_req *req, rex_u64 token, rex_error *err)
{
    REX_UNUSED(port);
    REX_UNUSED(req);
    REX_UNUSED(token);
    rex_error_set(err, REX_ERR_UNSUPPORTED, "POSIX spawn lands in M4");
    return REX_ERR_UNSUPPORTED;
}

rex_result rex_stdin_submit(rex_proc *proc, const void *data, rex_size len, rex_error *err)
{
    REX_UNUSED(proc);
    REX_UNUSED(data);
    REX_UNUSED(len);
    rex_error_set(err, REX_ERR_UNSUPPORTED, "POSIX stdin lands in M5");
    return REX_ERR_UNSUPPORTED;
}

void rex_stdin_close(rex_proc *proc)
{
    REX_UNUSED(proc);
}

void rex_proc_kill(rex_proc *proc)
{
    REX_UNUSED(proc);
}

void rex_proc_release(rex_proc *proc)
{
    REX_UNUSED(proc);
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
