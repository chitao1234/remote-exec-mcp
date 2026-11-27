#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define INCL_DOS
#define INCL_DOSERRORS
#include <os2.h>

#include "rex/rex_port.h"

struct rex_port {
    rex_log_level level;
    rex_block_pool *blocks;
    HMTX mutex;
    HEV wake;
    rex_bool handles_valid;
    rex_event *events;
    rex_size head;
    rex_size count;
    rex_size capacity;
};

struct rex_proc {
    int unused;
};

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
        rex_error_set(err, REX_ERR_IO, "cannot create OS/2 port mutex");
        return REX_ERR_IO;
    }
    rc = DosCreateEventSem(NULL, &port->wake, 0UL, FALSE);
    if (rc != NO_ERROR) {
        DosCloseMutexSem(port->mutex);
        free(port);
        rex_error_set(err, REX_ERR_IO, "cannot create OS/2 port event");
        return REX_ERR_IO;
    }
    port->handles_valid = REX_TRUE;
    port->level = REX_LOG_INFO;
    *out = port;
    return REX_OK;
}

void rex_port_close(rex_port *port)
{
    if (port == NULL)
        return;
    if (port->handles_valid) {
        DosCloseEventSem(port->wake);
        DosCloseMutexSem(port->mutex);
    }
    free(port->events);
    free(port);
}

const char *rex_port_name(const rex_port *port)
{
    REX_UNUSED(port);
    return "os2";
}

rex_u64 rex_port_now_ms(rex_port *port)
{
    ULONG ms;

    REX_UNUSED(port);
    ms = 0U;
    DosQuerySysInfo(QSV_MS_COUNT, QSV_MS_COUNT, &ms, (ULONG)sizeof(ms));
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
        rex_error_set(err, REX_ERR_IO, "cannot lock OS/2 port mutex");
        return REX_ERR_IO;
    }
    if (!ensure_events(port, err)) {
        DosReleaseMutexSem(port->mutex);
        return REX_ERR_NOMEM;
    }
    port->events[port->count] = *event;
    ++port->count;
    DosReleaseMutexSem(port->mutex);
    DosPostEventSem(port->wake);
    return REX_OK;
}

void rex_port_wake(rex_port *port)
{
    if (port != NULL && port->handles_valid)
        DosPostEventSem(port->wake);
}

rex_result rex_spawn(rex_port *port, const rex_spawn_req *req, rex_u64 token, rex_error *err)
{
    REX_UNUSED(port);
    REX_UNUSED(req);
    REX_UNUSED(token);
    rex_error_set(err, REX_ERR_UNSUPPORTED, "OS/2 spawn lands in M5");
    return REX_ERR_UNSUPPORTED;
}

rex_result rex_stdin_submit(rex_proc *proc, const void *data, rex_size len, rex_error *err)
{
    REX_UNUSED(proc);
    REX_UNUSED(data);
    REX_UNUSED(len);
    rex_error_set(err, REX_ERR_UNSUPPORTED, "OS/2 stdin lands in M5");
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
    DosReleaseMutexSem(port->mutex);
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

void rex_port_log(rex_port *port, rex_log_level level, const char *message)
{
    if (port == NULL || level == REX_LOG_OFF || level > port->level)
        return;
    fprintf(
        stderr,
        "[os2][%s] %s\n",
        rex_log_level_name(level),
        (message != NULL) ? message : ""
    );
}
