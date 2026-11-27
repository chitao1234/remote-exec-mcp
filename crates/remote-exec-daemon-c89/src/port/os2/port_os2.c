#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define INCL_DOS
#define INCL_DOSERRORS
#include <os2.h>

#include "rex/rex_port.h"

struct rex_port {
    rex_log_level level;
    HEV wake;
    rex_bool wake_valid;
};

struct rex_proc {
    int unused;
};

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
    rc = DosCreateEventSem(NULL, &port->wake, 0UL, FALSE);
    if (rc != NO_ERROR) {
        free(port);
        rex_error_set(err, REX_ERR_IO, "cannot create OS/2 wake event");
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
    if (port->wake_valid)
        DosCloseEventSem(port->wake);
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
    REX_UNUSED(port);
    REX_UNUSED(event);
    return 0;
}

int rex_port_wait_event(rex_port *port, rex_event *event, rex_u32 timeout_ms)
{
    APIRET rc;
    ULONG count;

    REX_UNUSED(event);
    if (port == NULL)
        return -1;
    if (timeout_ms == 0U)
        return 0;
    rc = DosWaitEventSem(port->wake, (ULONG)timeout_ms);
    if (rc == ERROR_TIMEOUT)
        return 0;
    if (rc != NO_ERROR)
        return -1;
    DosResetEventSem(port->wake, &count);
    return 0;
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
