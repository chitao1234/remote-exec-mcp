#include "rex/rex_port.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct rex_port {
    rex_u64 now_ms;
    rex_log_level level;
    rex_block_pool *blocks;
    rex_source_queue sources;
};

struct rex_proc {
    int unused;
};

rex_result rex_port_open(rex_port **out, rex_error *err)
{
    rex_port *port;
    rex_result result;

    if (out == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid port output");
        return REX_ERR_INVALID;
    }
    port = (rex_port *)calloc(1U, sizeof(*port));
    if (port == NULL) {
        rex_error_set(err, REX_ERR_NOMEM, "port allocation failed");
        return REX_ERR_NOMEM;
    }
    result = rex_source_queue_init(&port->sources, err);
    if (result != REX_OK) {
        free(port);
        return result;
    }
    port->level = REX_LOG_INFO;
    *out = port;
    return REX_OK;
}

void rex_port_close(rex_port *port)
{
    if (port == NULL)
        return;
    rex_source_queue_free(&port->sources);
    free(port);
}

const char *rex_port_name(const rex_port *port)
{
    REX_UNUSED(port);
    return "fake";
}

rex_result rex_port_self_path(char *path, rex_size capacity, rex_error *err)
{
    REX_UNUSED(path);
    REX_UNUSED(capacity);
    rex_error_set(err, REX_ERR_UNSUPPORTED, "self path is not available");
    return REX_ERR_UNSUPPORTED;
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

void rex_port_set_block_pool(rex_port *port, rex_block_pool *pool)
{
    if (port != NULL)
        port->blocks = pool;
}

rex_source_queue *rex_port_sources(rex_port *port)
{
    return &port->sources;
}

void rex_port_wake(rex_port *port)
{
    REX_UNUSED(port);
}

int rex_port_stop_requested(const rex_port *port)
{
    REX_UNUSED(port);
    return 0;
}

int rex_spawn_helper(int argc, char **argv)
{
    REX_UNUSED(argc);
    REX_UNUSED(argv);
    fprintf(stderr, "the spawn helper is only used on OS/2\n");
    return 1;
}

rex_result rex_spawn(
    rex_port *port,
    const rex_spawn_req *req,
    rex_u64 token,
    rex_proc **out,
    rex_error *err
)
{
    REX_UNUSED(port);
    REX_UNUSED(req);
    REX_UNUSED(token);
    if (out != NULL)
        *out = NULL;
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

void rex_proc_interrupt(rex_proc *proc)
{
    REX_UNUSED(proc);
}

void rex_proc_kill(rex_proc *proc)
{
    REX_UNUSED(proc);
}

void rex_proc_finish_output(rex_proc *proc)
{
    REX_UNUSED(proc);
}

void rex_proc_release_retired(rex_proc *proc)
{
    REX_UNUSED(proc);
}

void rex_proc_release(rex_proc *proc)
{
    REX_UNUSED(proc);
}

int rex_port_poll_event(rex_port *port, rex_event *event)
{
    return rex_source_queue_poll(&port->sources, &event->source, &event->token);
}

int rex_port_wait_event(rex_port *port, rex_event *event, rex_u32 timeout_ms)
{
    REX_UNUSED(timeout_ms);
    return rex_port_poll_event(port, event);
}


void rex_port_log_line(rex_port *port, rex_log_level level, const char *line)
{
    if (port == NULL || level == REX_LOG_OFF || level > port->level)
        return;
    fprintf(stderr, "%s\n", (line != NULL) ? line : "");
    fflush(stderr);
}
