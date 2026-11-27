#include "rex/rex_port.h"

#include <stdio.h>
#include <stdlib.h>

struct rex_port {
    rex_u64 now_ms;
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
    return "fake";
}

rex_u64 rex_port_now_ms(rex_port *port)
{
    if (port == NULL)
        return 0U;
    port->now_ms += 1U;
    return port->now_ms;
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
    rex_error_set(err, REX_ERR_UNSUPPORTED, "fake port cannot spawn");
    return REX_ERR_UNSUPPORTED;
}

rex_result rex_stdin_submit(rex_proc *proc, const void *data, rex_size len, rex_error *err)
{
    REX_UNUSED(proc);
    REX_UNUSED(data);
    REX_UNUSED(len);
    rex_error_set(err, REX_ERR_UNSUPPORTED, "fake port cannot write stdin");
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
    REX_UNUSED(port);
    REX_UNUSED(event);
    REX_UNUSED(timeout_ms);
    return 0;
}

void rex_port_log(rex_port *port, rex_log_level level, const char *message)
{
    if (port == NULL || level == REX_LOG_OFF || level > port->level)
        return;
    fprintf(
        stderr,
        "[fake][%s] %s\n",
        rex_log_level_name(level),
        (message != NULL) ? message : ""
    );
}
