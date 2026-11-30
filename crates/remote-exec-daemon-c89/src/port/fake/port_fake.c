#include "rex/rex_port.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct rex_port {
    rex_u64 now_ms;
    rex_log_level level;
    rex_block_pool *blocks;
    rex_event *events;
    rex_size head;
    rex_size count;
    rex_size capacity;
};

struct rex_proc {
    int unused;
};

#if defined(REX_PORT_TEST)
rex_size rex_port_test_event_capacity(const rex_port *port)
{
    return port != NULL ? port->capacity : 0U;
}
#endif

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
    if (port == NULL)
        return;
    free(port->events);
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
        rex_error_set(err, REX_ERR_NOMEM, "fake event allocation failed");
        return REX_FALSE;
    }
    port->events = events;
    port->capacity = capacity;
    return REX_TRUE;
}

rex_result rex_port_post_event(rex_port *port, const rex_event *event, rex_error *err)
{
    if (port == NULL || event == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid event post");
        return REX_ERR_INVALID;
    }
    if (!ensure_events(port, err))
        return REX_ERR_NOMEM;
    port->events[port->count] = *event;
    ++port->count;
    return REX_OK;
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

void rex_proc_output_advance(rex_proc *proc, rex_u64 submitted_offset)
{
    REX_UNUSED(proc);
    REX_UNUSED(submitted_offset);
}

void rex_proc_output_consumed(rex_proc *proc, rex_size len)
{
    REX_UNUSED(proc);
    REX_UNUSED(len);
}

rex_bool rex_proc_output_failed(rex_proc *proc)
{
    REX_UNUSED(proc);
    return REX_FALSE;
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
    if (port == NULL || event == NULL || port->head == port->count)
        return 0;
    *event = port->events[port->head];
    port->events[port->head].block = NULL;
    ++port->head;
    if (port->head == port->count) {
        port->head = 0U;
        port->count = 0U;
    }
    return 1;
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
