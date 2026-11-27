#define _POSIX_C_SOURCE 200809L

#include "rex/rex_port.h"

#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

struct rex_port {
    rex_log_level level;
};

struct rex_proc {
    int unused;
};

rex_result rex_port_open(rex_port **out, rex_error *err)
{
    rex_port *port;

    if (out == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid port output");
        return REX_ERR_INVALID;
    }
    port = (rex_port *)calloc(1U, sizeof(*port));
    if (port == NULL) {
        rex_error_set(err, REX_ERR_NOMEM, "port allocation failed");
        return REX_ERR_NOMEM;
    }
    port->level = REX_LOG_INFO;
    *out = port;
    return REX_OK;
}

void rex_port_close(rex_port *port)
{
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
    REX_UNUSED(port);
    REX_UNUSED(event);
    return 0;
}

int rex_port_wait_event(rex_port *port, rex_event *event, rex_u32 timeout_ms)
{
    struct pollfd pfd;
    int rc;

    REX_UNUSED(port);
    REX_UNUSED(event);
    if (timeout_ms == 0U)
        return 0;
    if (timeout_ms > 2147483647U)
        timeout_ms = 2147483647U;
    pfd.fd = -1;
    pfd.events = 0;
    pfd.revents = 0;
    rc = poll(&pfd, 0, (int)timeout_ms);
    if (rc < 0)
        return -1;
    return 0;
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
