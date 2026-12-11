#include <process.h>
#include <string.h>

#include "rex/rex_error.h"
#include "rex/rex_spawn.h"
#include "rex/rex_text.h"
#include "native_os2_internal.h"
#include "pipe_os2_internal.h"

static char port_error_text[160];

static void format_os2_error_pair(
    char *out,
    rex_size capacity,
    const char *prefix,
    unsigned long first,
    unsigned long second
)
{
    rex_text text;
    rex_text_init(&text, out, capacity);
    if (!rex_text_append(&text, prefix) || !rex_text_append_ulong(&text, first)
        || !rex_text_append(&text, "/") || !rex_text_append_ulong(&text, second)
        || !rex_text_append(&text, ")"))
        out[0] = '\0';
}

static void disconnect_pipe(HPIPE pipe)
{
    APIRET rc = DosDisConnectNPipe(pipe);

    if (rc != NO_ERROR && rc != ERROR_PIPE_NOT_CONNECTED)
        rex_os2_log_failure(__FILE__, __LINE__, "DosDisConnectNPipe", rc, (unsigned long)pipe);
}

typedef struct {
    HPIPE server;
    APIRET rc;
    HEV done;
    HEV started;
    int cancelled;
} np_connect_state;

static void np_connect_thread(void *argument)
{
    np_connect_state *state = (np_connect_state *)argument;

    state->rc = DosWaitEventSem(state->started, SEM_INDEFINITE_WAIT);
    if (state->rc == NO_ERROR)
        state->rc = state->cancelled ? ERROR_INTERRUPT : DosConnectNPipe(state->server);
    rex_os2_post_event(state->done);
    _endthread();
}

typedef struct {
    char name[REX_OS2_PIPE_NAME_BYTES];
    HFILE client;
    APIRET rc;
    HEV done;
} np_client_state;

static void np_client_thread(void *argument)
{
    np_client_state *state = (np_client_state *)argument;
    ULONG action = 0U;
    int attempt;

    for (attempt = 0; attempt < 1000; ++attempt) {
        state->rc = DosOpen(
            state->name,
            &state->client,
            &action,
            0UL,
            FILE_NORMAL,
            OPEN_ACTION_OPEN_IF_EXISTS,
            OPEN_SHARE_DENYNONE | OPEN_ACCESS_READWRITE,
            0UL
        );
        if (state->rc == NO_ERROR)
            break;
        if (state->rc != ERROR_PIPE_BUSY && state->rc != ERROR_PIPE_NOT_CONNECTED)
            break;
        DosSleep(1U);
    }
    rex_os2_post_event(state->done);
    _endthread();
}

rex_result
rex_os2_make_pipe_names(char *stdin_name, char *output_name, rex_size capacity, rex_error *err)
{
    static rex_u64 next_sequence;
    static ULONG process_epoch;
    PTIB tib;
    PPIB pib;
    rex_u64 sequence;
    ULONG epoch;
    APIRET rc;
    APIRET leave_rc;
    rex_text text;

    rc = DosGetInfoBlocks(&tib, &pib);
    if (rc == NO_ERROR)
        rc = DosEnterCritSec();
    if (rc != NO_ERROR) {
        rex_error_set(err, REX_ERR_IO, "cannot reserve named pipe identity");
        return REX_ERR_IO;
    }
    /* Loops and their heap addresses can be reused while a detached child
       still holds an old pipe client. Allocate names for the whole process,
       independently of loop lifetime and caller tokens. */
    if (next_sequence == 0U) {
        rc = DosQuerySysInfo(
            QSV_MS_COUNT,
            QSV_MS_COUNT,
            &process_epoch,
            (ULONG)sizeof(process_epoch)
        );
    }
    if (next_sequence == (rex_u64)-1) {
        DosExitCritSec();
        rex_error_set(err, REX_ERR_INTERNAL, "named pipe identity space exhausted");
        return REX_ERR_INTERNAL;
    }
    sequence = rc == NO_ERROR ? ++next_sequence : 0U;
    epoch = process_epoch;
    leave_rc = DosExitCritSec();
    if (rc != NO_ERROR || leave_rc != NO_ERROR) {
        rex_error_set(err, REX_ERR_IO, "cannot reserve named pipe identity");
        return REX_ERR_IO;
    }
    rex_text_init(&text, stdin_name, capacity);
    if (!rex_text_append(&text, "\\pipe\\c89-")
        || !rex_text_append_hex_ulong(&text, (unsigned long)pib->pib_ulpid, 8U, REX_FALSE)
        || !rex_text_append_char(&text, '-')
        || !rex_text_append_hex_ulong(&text, (unsigned long)epoch, 8U, REX_FALSE)
        || !rex_text_append_char(&text, '-')
        || !rex_text_append_hex_ulong(&text, (unsigned long)(sequence >> 32U), 8U, REX_FALSE)
        || !rex_text_append_hex_ulong(&text, (unsigned long)sequence, 8U, REX_FALSE)
        || !rex_text_append(&text, "-in"))
        goto name_too_long;
    rex_text_init(&text, output_name, capacity);
    if (!rex_text_append(&text, "\\pipe\\c89-")
        || !rex_text_append_hex_ulong(&text, (unsigned long)pib->pib_ulpid, 8U, REX_FALSE)
        || !rex_text_append_char(&text, '-')
        || !rex_text_append_hex_ulong(&text, (unsigned long)epoch, 8U, REX_FALSE)
        || !rex_text_append_char(&text, '-')
        || !rex_text_append_hex_ulong(&text, (unsigned long)(sequence >> 32U), 8U, REX_FALSE)
        || !rex_text_append_hex_ulong(&text, (unsigned long)sequence, 8U, REX_FALSE)
        || !rex_text_append(&text, "-out"))
        goto name_too_long;
    return REX_OK;

name_too_long:
    rex_error_set(err, REX_ERR_INVALID, "named pipe identity is too long");
    return REX_ERR_INVALID;
}

rex_result rex_os2_create_named_pipe(
    const char *name,
    ULONG access,
    ULONG buffer_size,
    HPIPE *server_out,
    HFILE *client_out,
    rex_error *err
)
{
    HPIPE server = 0U;
    HFILE client = REX_OS2_NO_HANDLE;
    HEV done = 0U;
    HEV started = 0U;
    HEV client_done = 0U;
    np_connect_state state;
    np_client_state client_state;
    TID thread;
    TID client_thread;
    APIRET rc;
    int tid;
    int client_tid;

#if defined(REX_OS2_TEST)
    if (rex_os2_test_fail_api_value() == REX_OS2_TEST_FAIL_CREATE_PIPE)
        rc = ERROR_NOT_ENOUGH_MEMORY;
    else
#endif
        rc = DosCreateNPipe(
            (char *)name,
            &server,
            access | NP_NOINHERIT,
            NP_WAIT | NP_TYPE_BYTE | NP_READMODE_BYTE | 1U,
            buffer_size,
            buffer_size,
            0UL
        );
    if (rc != NO_ERROR) {
        rex_text text;
        rex_text_init(&text, port_error_text, sizeof(port_error_text));
        (void)rex_text_append(&text, "cannot create named pipe ");
        (void)rex_text_append(&text, name);
        (void)rex_text_append(&text, " (error ");
        (void)rex_text_append_ulong(&text, (unsigned long)rc);
        (void)rex_text_append(&text, ")");
        rex_error_set(err, REX_ERR_IO, port_error_text);
        return REX_ERR_IO;
    }
    rc = DosCreateEventSem(NULL, &done, 0UL, FALSE);
    if (rc != NO_ERROR) {
        rex_os2_close_handle((HFILE *)&server);
        rex_os2_format_error(
            port_error_text,
            sizeof(port_error_text),
            "cannot create named pipe event (error ",
            (unsigned long)rc
        );
        rex_error_set(err, REX_ERR_IO, port_error_text);
        return REX_ERR_IO;
    }
    rc = DosCreateEventSem(NULL, &started, 0UL, FALSE);
    if (rc != NO_ERROR) {
        rex_os2_close_event(done);
        rex_os2_close_handle((HFILE *)&server);
        rex_error_set(err, REX_ERR_IO, "cannot create the named pipe start event");
        return REX_ERR_IO;
    }
    rc = DosCreateEventSem(NULL, &client_done, 0UL, FALSE);
    if (rc != NO_ERROR) {
        rex_os2_close_event(started);
        rex_os2_close_event(done);
        rex_os2_close_handle((HFILE *)&server);
        rex_error_set(err, REX_ERR_IO, "cannot create the named pipe client event");
        return REX_ERR_IO;
    }
    memset(&state, 0, sizeof(state));
    state.server = server;
    state.done = done;
    state.started = started;
    memset(&client_state, 0, sizeof(client_state));
    strncpy(client_state.name, name, sizeof(client_state.name) - 1U);
    client_state.client = REX_OS2_NO_HANDLE;
    client_state.done = client_done;
#if defined(REX_OS2_TEST)
    if (rex_os2_test_fail_api_value() == REX_OS2_TEST_FAIL_NP_CONNECT_THREAD)
        tid = -1;
    else
#endif
        tid = _beginthread(np_connect_thread, NULL, REX_OS2_THREAD_STACK, &state);
    if (tid == -1) {
        rex_os2_close_event(started);
        rex_os2_close_event(client_done);
        rex_os2_close_event(done);
        rex_os2_close_handle((HFILE *)&server);
        rex_error_set(err, REX_ERR_IO, "cannot start named pipe threads");
        return REX_ERR_IO;
    }
#if defined(REX_OS2_TEST)
    if (rex_os2_test_fail_api_value() == REX_OS2_TEST_FAIL_NP_CLIENT_THREAD)
        client_tid = -1;
    else
#endif
        client_tid = _beginthread(np_client_thread, NULL, REX_OS2_THREAD_STACK, &client_state);
    if (client_tid == -1) {
        state.cancelled = 1;
        rex_os2_post_event(started);
        thread = (TID)tid;
        rex_os2_wait_thread(&thread);
        rex_os2_close_event(started);
        rex_os2_close_event(client_done);
        rex_os2_close_event(done);
        rex_os2_close_handle((HFILE *)&server);
        rex_error_set(err, REX_ERR_IO, "cannot start named pipe threads");
        return REX_ERR_IO;
    }
    rex_os2_post_event(started);
    rex_os2_close_event(started);
    rc = DosWaitEventSem(client_done, 5000UL);
    if (rc != NO_ERROR || client_state.rc != NO_ERROR || client_state.client == REX_OS2_NO_HANDLE) {
        disconnect_pipe(server);
        rex_os2_close_handle((HFILE *)&server);
        client_thread = (TID)client_tid;
        rex_os2_wait_thread(&client_thread);
        thread = (TID)tid;
        rex_os2_wait_thread(&thread);
        rex_os2_close_event(client_done);
        rex_os2_close_event(done);
        format_os2_error_pair(
            port_error_text,
            sizeof(port_error_text),
            "cannot open named pipe client (error ",
            (unsigned long)rc,
            (unsigned long)client_state.rc
        );
        rex_error_set(err, REX_ERR_IO, port_error_text);
        return REX_ERR_IO;
    }
    client = client_state.client;
    rc = DosWaitEventSem(done, 5000UL);
    if (rc != NO_ERROR || state.rc != NO_ERROR) {
        rex_os2_close_handle(&client);
        disconnect_pipe(server);
        rex_os2_close_handle((HFILE *)&server);
        thread = (TID)tid;
        rex_os2_wait_thread(&thread);
        rex_os2_close_event(client_done);
        rex_os2_close_event(done);
        format_os2_error_pair(
            port_error_text,
            sizeof(port_error_text),
            "cannot connect named pipe (error ",
            (unsigned long)rc,
            (unsigned long)state.rc
        );
        rex_error_set(err, REX_ERR_IO, port_error_text);
        return REX_ERR_IO;
    }
    rex_os2_close_event(client_done);
    rex_os2_close_event(done);
    rc = DosSetNPHState(server, NP_NOWAIT);
    if (rc != NO_ERROR) {
        rex_os2_close_handle(&client);
        rex_os2_close_handle((HFILE *)&server);
        rex_os2_format_error(
            port_error_text,
            sizeof(port_error_text),
            "cannot set named pipe nonblocking (error ",
            (unsigned long)rc
        );
        rex_error_set(err, REX_ERR_IO, port_error_text);
        return REX_ERR_IO;
    }
    *server_out = server;
    *client_out = client;
    return REX_OK;
}
