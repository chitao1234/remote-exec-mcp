/*
 * Generic reverse-broker peer for the C89 daemon.
 *
 * The peer listens on loopback, starts the daemon through the same platform
 * port abstraction the daemon uses, accepts the reverse registration, and
 * then acts as the yamux client.  It exercises the exec flows that a broker
 * normally drives: output/exit, non-PTY stdin rejection and interrupt, stop,
 * release, and request timeouts.
 *
 * It contains no platform-specific socket or process code: build it with the
 * POSIX backend for host validation, or with the OS/2 backend for the
 * prebuilt OS/2 test bundle.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rex/rex_block.h"
#include "rex/rex_buf.h"
#include "rex/rex_envelope.h"
#include "rex/rex_error.h"
#include "rex/rex_net.h"
#include "rex/rex_port.h"
#include "rex/rex_wire.h"
#include "rex/rex_yamux.h"
#include "rex/generated/contract.h"
#include "rex/generated/messages.h"
#include "rex/generated/wire_types.h"

#define PEER_TARGET "c89-peer"
#define PEER_DAEMON_ID "00000000-0000-4000-8000-0000000000c3"
#define PEER_DAEMON_NAME "remote-exec-daemon-c89"
#define PEER_CONFIG_NAME "c89-peer.ini"

#define PEER_REQUEST_TIMEOUT_MS 2000U
#define PEER_HANDSHAKE_TIMEOUT_MS 15000U
#define PEER_EXEC_TIMEOUT_MS 20000U
#define PEER_SPAWN_TIMEOUT_MS 15000U
#define PEER_MAX_STREAMS 64U
#define PEER_READ_BYTES 16384U
#define PEER_MAX_ID 96U
#define PEER_PATH_BYTES 512U
#define PEER_DAEMON_LOG_BYTES 8192U

typedef struct {
    rex_u32 id;
    rex_buf input;
    int closed;
    int reset;
} peer_stream;

typedef struct {
    int os2;
    const char *shell;
    const char *long_command;
    char self_command[PEER_PATH_BYTES];
    char daemon_command[PEER_PATH_BYTES];
} peer_environment;

typedef struct {
    rex_port *port;
    rex_block_pool blocks;
    rex_proc *daemon;
    int daemon_exited;
    rex_net *listener;
    rex_net *net;
    rex_yamux *mux;
    peer_stream streams[PEER_MAX_STREAMS];
    rex_buf daemon_log;
    peer_environment environment;
    unsigned failures;
} peer;

static rex_view view_of(const void *data, rex_size len)
{
    rex_view view;
    view.data = (const rex_u8 *)data;
    view.len = len;
    return view;
}

static rex_str str_of(const char *value)
{
    rex_str text;
    text.data = (char *)value;
    text.len = strlen(value);
    return text;
}

static void note(const char *message)
{
    fprintf(stderr, "FAIL: %s\n", message);
}

static void fail(peer *self, const char *message)
{
    note(message);
    if (self != NULL)
        ++self->failures;
}

static rex_u64 now_ms(peer *self)
{
    return rex_port_now_ms(self->port);
}

static void append_log(peer *self, const rex_u8 *data, rex_size len)
{
    if (data == NULL || len == 0U)
        return;
    if (self->daemon_log.len + len > PEER_DAEMON_LOG_BYTES) {
        rex_size drop = self->daemon_log.len + len - PEER_DAEMON_LOG_BYTES;
        if (drop > self->daemon_log.len)
            drop = self->daemon_log.len;
        rex_buf_consume(&self->daemon_log, drop);
    }
    if (self->daemon_log.len + len > PEER_DAEMON_LOG_BYTES)
        len = PEER_DAEMON_LOG_BYTES - self->daemon_log.len;
    (void)rex_buf_append(&self->daemon_log, data, len, NULL);
}

static void drain_port(peer *self)
{
    rex_event event;

    if (self->port == NULL)
        return;
    while (rex_port_poll_event(self->port, &event)) {
        if (event.type == REX_EVENT_OUTPUT && event.block != NULL)
            append_log(self, event.block->data, event.block->len);
        if (event.type == REX_EVENT_EXIT && event.proc == self->daemon)
            self->daemon_exited = 1;
        if (event.block != NULL)
            rex_block_release(&self->blocks, event.block);
    }
}

/* 1 = received, 0 = timeout or closed. */
static int net_recv_exact(
    peer *self,
    void *data,
    rex_size len,
    rex_u32 timeout_ms
)
{
    rex_u8 *bytes = (rex_u8 *)data;
    rex_size offset = 0U;
    rex_u64 deadline = now_ms(self) + timeout_ms;

    while (offset < len) {
        rex_size got = 0U;
        rex_u64 now = now_ms(self);
        rex_u32 remaining;
        rex_result result;

        if (now >= deadline)
            return 0;
        remaining = (rex_u32)(deadline - now);
        drain_port(self);
        result = rex_net_recv(
            self->net,
            bytes + offset,
            len - offset,
            &got,
            remaining,
            NULL
        );
        if (result == REX_ERR_TIMEOUT)
            return 0;
        if (result != REX_OK || got == 0U)
            return 0;
        offset += got;
    }
    return 1;
}

static peer_stream *stream_slot(peer *self, rex_u32 id, int create)
{
    unsigned index;

    for (index = 0U; index < PEER_MAX_STREAMS; ++index) {
        if (self->streams[index].id == id)
            return &self->streams[index];
    }
    if (!create)
        return NULL;
    for (index = 0U; index < PEER_MAX_STREAMS; ++index) {
        if (self->streams[index].id == 0U) {
            rex_buf_init(&self->streams[index].input);
            self->streams[index].id = id;
            return &self->streams[index];
        }
    }
    return NULL;
}

static int peer_flush(peer *self)
{
    rex_yamux_frame frame;

    while (rex_yamux_next_frame(self->mux, &frame)) {
        rex_result result = rex_net_send_all(
            self->net,
            frame.header,
            REX_YAMUX_HEADER_LEN,
            NULL
        );
        if (result == REX_OK)
            result = rex_net_send_all(
                self->net,
                frame.body,
                frame.body_len,
                NULL
            );
        rex_yamux_frame_release(&frame);
        if (result != REX_OK)
            return 0;
    }
    return 1;
}

static int peer_events(peer *self)
{
    rex_yamux_event event;

    while (rex_yamux_next_event(self->mux, &event)) {
        peer_stream *stream;
        int ok = 1;

        switch (event.type) {
        case REX_YAMUX_EV_STREAM_OPENED:
            if (stream_slot(self, event.stream_id, 1) == NULL) {
                fail(self, "stream table is full");
                ok = 0;
            }
            break;
        case REX_YAMUX_EV_STREAM_DATA:
            stream = stream_slot(self, event.stream_id, 1);
            if (stream == NULL) {
                fail(self, "data for an unknown stream");
                ok = 0;
            } else if (rex_buf_append(
                           &stream->input,
                           event.data,
                           event.len,
                           NULL
                       )
                       != REX_OK) {
                fail(self, "cannot buffer stream data");
                ok = 0;
            } else if (event.len != 0U
                       && rex_yamux_has_stream(self->mux, event.stream_id)
                       && rex_yamux_consume_stream(
                              self->mux,
                              event.stream_id,
                              event.len,
                              NULL
                          )
                              != REX_OK) {
                fail(self, "cannot update the receive window");
                ok = 0;
            }
            break;
        case REX_YAMUX_EV_STREAM_CLOSED:
            stream = stream_slot(self, event.stream_id, 1);
            if (stream != NULL)
                stream->closed = 1;
            break;
        case REX_YAMUX_EV_STREAM_RESET:
            stream = stream_slot(self, event.stream_id, 1);
            if (stream != NULL) {
                stream->reset = 1;
                stream->closed = 1;
            }
            break;
        case REX_YAMUX_EV_ERROR:
            note(rex_yamux_last_error(self->mux));
            ++self->failures;
            ok = 0;
            break;
        default:
            break;
        }
        rex_yamux_event_release(&event);
        if (!ok)
            return 0;
    }
    return 1;
}

/* 1 = input processed, 0 = timeout, -1 = connection closed or failed. */
static int peer_pump(peer *self, rex_u32 timeout_ms)
{
    rex_u8 buffer[PEER_READ_BYTES];
    rex_size got = 0U;
    rex_result result;

    drain_port(self);
    if (!peer_flush(self))
        return -1;
    result = rex_net_recv(
        self->net,
        buffer,
        sizeof(buffer),
        &got,
        timeout_ms,
        NULL
    );
    if (result == REX_ERR_TIMEOUT)
        return 0;
    if (result != REX_OK || got == 0U)
        return -1;
    if (rex_yamux_input(self->mux, buffer, got, NULL) != REX_OK) {
        note(rex_yamux_last_error(self->mux));
        ++self->failures;
        return -1;
    }
    if (!peer_events(self))
        return -1;
    if (!peer_flush(self))
        return -1;
    return 1;
}

static int peer_open_stream(peer *self, rex_u32 *stream_id)
{
    if (rex_yamux_open_stream(self->mux, stream_id, NULL) != REX_OK) {
        fail(self, "cannot open a yamux stream");
        return 0;
    }
    if (!peer_flush(self))
        return 0;
    return 1;
}

static int peer_send(
    peer *self,
    rex_u32 stream_id,
    rex_message_kind kind,
    rex_buf *body
)
{
    rex_buf envelope;
    rex_size accepted = 0U;
    rex_result result;

    rex_buf_init(&envelope);
    result = rex_envelope_encode(
        &envelope,
        kind,
        view_of(body->data, body->len),
        NULL
    );
    if (result == REX_OK)
        result = rex_yamux_write_stream(
            self->mux,
            stream_id,
            envelope.data,
            envelope.len,
            &accepted,
            NULL
        );
    rex_buf_free(&envelope);
    if (result != REX_OK || accepted == 0U) {
        fail(self, "cannot send a stream message");
        return 0;
    }
    if (!peer_flush(self))
        return 0;
    return 1;
}

static int peer_finish(peer *self, rex_u32 stream_id)
{
    if (rex_yamux_finish_stream(self->mux, stream_id, NULL) != REX_OK) {
        fail(self, "cannot finish a yamux stream");
        return 0;
    }
    if (!peer_flush(self))
        return 0;
    return 1;
}

/*
 * Reads the next envelope on a stream.  The body is copied into body.
 * Returns 1 on success, 0 on timeout, closed stream, or protocol failure.
 */
static int peer_read(
    peer *self,
    rex_u32 stream_id,
    rex_message_kind *kind,
    rex_buf *body,
    rex_u32 timeout_ms
)
{
    rex_u64 deadline = now_ms(self) + timeout_ms;

    for (;;) {
        peer_stream *stream = stream_slot(self, stream_id, 1);
        rex_u64 now;
        rex_u32 step;
        int result;

        if (stream == NULL) {
            fail(self, "stream table is full");
            return 0;
        }
        if (stream->input.len != 0U) {
            rex_view message;
            rex_size consumed = 0U;
            rex_envelope_status status = rex_envelope_decode_limited(
                view_of(stream->input.data, stream->input.len),
                0U,
                kind,
                &message,
                &consumed,
                NULL
            );

            if (status == REX_ENVELOPE_OK) {
                rex_buf_clear(body);
                if (rex_buf_append(
                        body,
                        message.data,
                        message.len,
                        NULL
                    )
                    != REX_OK) {
                    fail(self, "cannot copy a message body");
                    return 0;
                }
                rex_buf_consume(&stream->input, consumed);
                return 1;
            }
            if (status == REX_ENVELOPE_INVALID) {
                fail(self, "invalid envelope on the stream");
                return 0;
            }
        }
        if (stream->closed || stream->reset) {
            fail(self, "stream closed before the expected message");
            return 0;
        }
        now = now_ms(self);
        if (now >= deadline) {
            fail(self, "timed out waiting for a stream message");
            return 0;
        }
        step = (rex_u32)(deadline - now);
        if (step > 50U)
            step = 50U;
        result = peer_pump(self, step);
        if (result < 0)
            return 0;
    }
}

static int read_stream_close(
    peer *self,
    rex_u32 stream_id,
    rex_u32 timeout_ms
)
{
    rex_u64 deadline = now_ms(self) + timeout_ms;

    for (;;) {
        peer_stream *stream = stream_slot(self, stream_id, 1);
        rex_u64 now = now_ms(self);
        rex_u32 step;
        int result;

        if (stream != NULL && (stream->closed || stream->reset))
            return 1;
        if (now >= deadline) {
            fail(self, "timed out waiting for a stream to close");
            return 0;
        }
        step = (rex_u32)(deadline - now);
        if (step > 50U)
            step = 50U;
        result = peer_pump(self, step);
        if (result < 0)
            return 0;
    }
}

static int copy_text(char *out, rex_size capacity, rex_str value)
{
    if (capacity == 0U || value.len >= capacity)
        return 0;
    if (value.len != 0U)
        memcpy(out, value.data, value.len);
    out[value.len] = '\0';
    return 1;
}

static int bytes_contain(const rex_buf *buffer, const char *text)
{
    rex_size length = strlen(text);
    rex_size index;

    if (length == 0U)
        return 1;
    if (buffer->len < length)
        return 0;
    for (index = 0U; index + length <= buffer->len; ++index) {
        if (memcmp(buffer->data + index, text, length) == 0)
            return 1;
    }
    return 0;
}

static int open_exec(
    peer *self,
    const char *command,
    rex_u32 *stream_id,
    char *session_id,
    rex_size session_capacity
)
{
    rex_wire_ExecOpen open;
    rex_wire_ExecControlResponse opened;
    rex_arena arena;
    rex_buf body;
    rex_message_kind kind = REX_MSG_ERROR;
    int ok = 0;

    *stream_id = 0U;
    session_id[0] = '\0';
    if (!peer_open_stream(self, stream_id))
        return 0;

    memset(&open, 0, sizeof(open));
    open.kind = REX_WIRE_EXEC_OPEN_KIND_START;
    open.value.as_start.cmd = str_of(command);
    open.value.as_start.has_workdir = REX_FALSE;
    open.value.as_start.has_shell = REX_FALSE;
    open.value.as_start.tty = REX_FALSE;
    open.value.as_start.has_login = REX_FALSE;

    rex_buf_init(&body);
    if (rex_wire_ExecOpen_write(&body, &open, 0U, NULL) != REX_OK) {
        fail(self, "cannot encode ExecOpen");
        rex_buf_free(&body);
        return 0;
    }
    if (!peer_send(self, *stream_id, REX_MSG_EXEC_OPEN, &body)) {
        rex_buf_free(&body);
        return 0;
    }
    rex_buf_free(&body);

    rex_buf_init(&body);
    if (!peer_read(
            self,
            *stream_id,
            &kind,
            &body,
            PEER_EXEC_TIMEOUT_MS
        ))
        goto done;
    if (kind != REX_MSG_EXEC_OPENED) {
        fail(self, "expected ExecOpened");
        goto done;
    }
    rex_arena_init(&arena);
    memset(&opened, 0, sizeof(opened));
    if (rex_wire_ExecControlResponse_decode(
            view_of(body.data, body.len),
            &opened,
            &arena,
            0U,
            NULL
        )
        != REX_OK) {
        fail(self, "cannot decode ExecOpened");
        rex_arena_reset(&arena);
        goto done;
    }
    if (!copy_text(session_id, session_capacity, opened.daemon_session_id)) {
        fail(self, "ExecOpened has an invalid session id");
        rex_arena_reset(&arena);
        goto done;
    }
    rex_arena_reset(&arena);
    ok = 1;

done:
    rex_buf_free(&body);
    return ok;
}

static int send_takeover(peer *self, rex_u32 stream_id)
{
    rex_wire_ExecTakeover takeover;
    rex_buf body;
    int ok;

    memset(&takeover, 0, sizeof(takeover));
    rex_buf_init(&body);
    ok = rex_wire_ExecTakeover_write(&body, &takeover, 0U, NULL) == REX_OK
         && peer_send(self, stream_id, REX_MSG_EXEC_TAKEOVER, &body);
    rex_buf_free(&body);
    if (!ok)
        fail(self, "cannot send ExecTakeover");
    return ok;
}

/*
 * Collects ExecOutputChunks until the terminal message.  Returns 1 when a
 * terminal arrived; error_code is set when the daemon reports an Error.
 */
static int read_exec_result(
    peer *self,
    rex_u32 stream_id,
    rex_buf *output,
    rex_wire_SourceTerminal *terminal,
    char *error_code,
    rex_size error_capacity
)
{
    rex_u64 deadline = now_ms(self) + PEER_EXEC_TIMEOUT_MS;

    error_code[0] = '\0';
    for (;;) {
        rex_message_kind kind = REX_MSG_ERROR;
        rex_buf body;
        rex_u64 now = now_ms(self);
        rex_u32 remaining;
        rex_arena arena;

        if (now >= deadline) {
            fail(self, "timed out waiting for the exec terminal");
            return 0;
        }
        remaining = (rex_u32)(deadline - now);
        rex_buf_init(&body);
        if (!peer_read(self, stream_id, &kind, &body, remaining)) {
            rex_buf_free(&body);
            return 0;
        }
        rex_arena_init(&arena);

        if (kind == REX_MSG_REPLAY_INFO) {
            rex_wire_ReplayInfo replay;
            memset(&replay, 0, sizeof(replay));
            if (rex_wire_ReplayInfo_decode(
                    view_of(body.data, body.len),
                    &replay,
                    &arena,
                    0U,
                    NULL
                )
                != REX_OK)
                fail(self, "cannot decode ReplayInfo");
        } else if (kind == REX_MSG_EXEC_OUTPUT_CHUNK) {
            rex_wire_ExecOutputChunk chunk;
            memset(&chunk, 0, sizeof(chunk));
            if (rex_wire_ExecOutputChunk_decode(
                    view_of(body.data, body.len),
                    &chunk,
                    &arena,
                    0U,
                    NULL
                )
                != REX_OK) {
                fail(self, "cannot decode ExecOutputChunk");
            } else if (rex_buf_append(
                           output,
                           chunk.text.data,
                           chunk.text.len,
                           NULL
                       )
                       != REX_OK) {
                fail(self, "cannot buffer exec output");
            }
        } else if (kind == REX_MSG_EXEC_PROGRESS) {
            /* Progress messages carry no data the peer needs. */
        } else if (kind == REX_MSG_EXEC_TERMINAL) {
            memset(terminal, 0, sizeof(*terminal));
            if (rex_wire_SourceTerminal_decode(
                    view_of(body.data, body.len),
                    terminal,
                    &arena,
                    0U,
                    NULL
                )
                != REX_OK) {
                fail(self, "cannot decode the exec terminal");
                rex_arena_reset(&arena);
                rex_buf_free(&body);
                return 0;
            }
            rex_arena_reset(&arena);
            rex_buf_free(&body);
            return 1;
        } else if (kind == REX_MSG_ERROR) {
            rex_wire_Error error;
            memset(&error, 0, sizeof(error));
            if (rex_wire_Error_decode(
                    view_of(body.data, body.len),
                    &error,
                    &arena,
                    0U,
                    NULL
                )
                != REX_OK) {
                fail(self, "cannot decode an exec error");
            } else if (!copy_text(error_code, error_capacity, error.code)) {
                fail(self, "exec error code is too long");
            }
            rex_arena_reset(&arena);
            rex_buf_free(&body);
            return 0;
        } else {
            fail(self, "unexpected exec output message");
        }
        rex_arena_reset(&arena);
        rex_buf_free(&body);
    }
}

static int terminal_exit_code(
    const rex_wire_SourceTerminal *terminal,
    int *code
)
{
    if (terminal->outcome.kind != REX_WIRE_SOURCE_OUTCOME_KIND_EXITED)
        return 0;
    if (terminal->outcome.value.as_exited.kind
        != REX_WIRE_PROCESS_EXIT_KIND_CODE)
        return 0;
    *code = terminal->outcome.value.as_exited.value.as_code;
    return 1;
}

static int send_control_stream(
    peer *self,
    rex_message_kind kind,
    rex_buf *body,
    rex_message_kind expected
)
{
    rex_u32 stream_id = 0U;
    rex_message_kind reply = REX_MSG_ERROR;
    rex_buf reply_body;
    int ok = 0;

    if (!peer_open_stream(self, &stream_id))
        return 0;
    if (!peer_send(self, stream_id, kind, body))
        return 0;
    rex_buf_init(&reply_body);
    if (peer_read(self, stream_id, &reply, &reply_body, PEER_EXEC_TIMEOUT_MS)
        && reply == expected)
        ok = 1;
    else if (reply != expected)
        fail(self, "unexpected control reply");
    rex_buf_free(&reply_body);
    if (ok)
        (void)read_stream_close(self, stream_id, PEER_EXEC_TIMEOUT_MS);
    return ok;
}

static int exec_stop(peer *self, const char *session_id)
{
    rex_wire_ExecStop stop;
    rex_buf body;
    int ok;

    memset(&stop, 0, sizeof(stop));
    stop.daemon_session_id = str_of(session_id);
    stop.cause = REX_WIRE_EXEC_CLOSE_CAUSE_STOPPED;
    rex_buf_init(&body);
    ok = rex_wire_ExecStop_write(&body, &stop, 0U, NULL) == REX_OK
         && send_control_stream(
                self,
                REX_MSG_EXEC_STOP,
                &body,
                REX_MSG_EXEC_STOPPED
            );
    rex_buf_free(&body);
    return ok;
}

static int exec_release(peer *self, const char *session_id)
{
    rex_wire_ExecRelease release;
    rex_buf body;
    int ok;

    memset(&release, 0, sizeof(release));
    release.daemon_session_id = str_of(session_id);
    release.mode.kind = REX_WIRE_EXEC_RELEASE_MODE_KIND_ABANDON;
    release.mode.value.as_abandon = REX_WIRE_EXEC_CLOSE_CAUSE_ABANDONED;
    rex_buf_init(&body);
    ok = rex_wire_ExecRelease_write(&body, &release, 0U, NULL) == REX_OK
         && send_control_stream(
                self,
                REX_MSG_EXEC_RELEASE,
                &body,
                REX_MSG_EXEC_RELEASED
            );
    rex_buf_free(&body);
    return ok;
}

static int open_input(
    peer *self,
    const char *session_id,
    rex_u64 content_bytes,
    rex_u32 *stream_id
)
{
    rex_wire_ExecWriteStart start;
    rex_buf body;
    int ok;

    memset(&start, 0, sizeof(start));
    start.daemon_session_id = str_of(session_id);
    start.content_bytes = content_bytes;
    start.has_pty_size = REX_FALSE;
    rex_buf_init(&body);
    ok = rex_wire_ExecWriteStart_write(&body, &start, 0U, NULL) == REX_OK
         && peer_open_stream(self, stream_id)
         && peer_send(self, *stream_id, REX_MSG_EXEC_WRITE_START, &body);
    rex_buf_free(&body);
    if (!ok)
        fail(self, "cannot open an exec input stream");
    return ok;
}

static int send_raw_data(peer *self, rex_u32 stream_id, const void *data, rex_size len)
{
    rex_buf body;
    int ok;

    rex_buf_init(&body);
    ok = rex_buf_append(&body, data, len, NULL) == REX_OK
         && peer_send(self, stream_id, REX_MSG_RAW_DATA, &body);
    rex_buf_free(&body);
    if (!ok)
        fail(self, "cannot send raw exec input");
    return ok;
}

static int read_error_code(
    peer *self,
    rex_u32 stream_id,
    char *code,
    rex_size capacity
)
{
    rex_message_kind kind = REX_MSG_ERROR;
    rex_buf body;
    rex_wire_Error error;
    rex_arena arena;
    int ok = 0;

    code[0] = '\0';
    rex_buf_init(&body);
    if (!peer_read(self, stream_id, &kind, &body, PEER_EXEC_TIMEOUT_MS)) {
        rex_buf_free(&body);
        return 0;
    }
    if (kind != REX_MSG_ERROR) {
        fail(self, "expected an Error message");
        rex_buf_free(&body);
        return 0;
    }
    rex_arena_init(&arena);
    memset(&error, 0, sizeof(error));
    if (rex_wire_Error_decode(
            view_of(body.data, body.len),
            &error,
            &arena,
            0U,
            NULL
        )
        == REX_OK
        && copy_text(code, capacity, error.code))
        ok = 1;
    else
        fail(self, "cannot decode an Error message");
    rex_arena_reset(&arena);
    rex_buf_free(&body);
    return ok;
}

static void test_exec_output_and_exit(peer *self)
{
    rex_u32 stream_id = 0U;
    char session_id[PEER_MAX_ID];
    rex_buf output;
    rex_wire_SourceTerminal terminal;
    char error_code[PEER_MAX_ID];
    int code = -1;

    if (!open_exec(
            self,
            "echo c89-peer-ok",
            &stream_id,
            session_id,
            sizeof(session_id)
        ))
        return;
    if (!send_takeover(self, stream_id))
        return;
    rex_buf_init(&output);
    if (!read_exec_result(
            self,
            stream_id,
            &output,
            &terminal,
            error_code,
            sizeof(error_code)
        )) {
        rex_buf_free(&output);
        return;
    }
    if (!bytes_contain(&output, "c89-peer-ok"))
        fail(self, "echo output did not contain the marker");
    if (!terminal_exit_code(&terminal, &code))
        fail(self, "echo did not report a process exit code");
    else if (code != 0)
        fail(self, "echo did not exit with code 0");
    rex_buf_free(&output);
    (void)exec_release(self, session_id);
}

static void test_exec_nonzero_exit(peer *self)
{
    rex_u32 stream_id = 0U;
    char session_id[PEER_MAX_ID];
    rex_buf output;
    rex_wire_SourceTerminal terminal;
    char error_code[PEER_MAX_ID];
    int code = -1;

    {
        char command[PEER_PATH_BYTES * 2U];
        int length = snprintf(
            command,
            sizeof(command),
            "%s --exit 7",
            self->environment.self_command
        );
        if (length <= 0 || (rex_size)length >= sizeof(command)) {
            fail(self, "the exit helper command is too long");
            return;
        }
        if (!open_exec(
                self,
                command,
                &stream_id,
                session_id,
                sizeof(session_id)
            ))
            return;
    }
    if (!send_takeover(self, stream_id))
        return;
    rex_buf_init(&output);
    if (read_exec_result(
            self,
            stream_id,
            &output,
            &terminal,
            error_code,
            sizeof(error_code)
        )) {
        if (!terminal_exit_code(&terminal, &code))
            fail(self, "exit 7 did not report a process exit code");
        else if (code != 7)
            fail(self, "exit 7 did not report exit code 7");
    }
    rex_buf_free(&output);
    (void)exec_release(self, session_id);
}

static void test_non_pty_input_rejected(peer *self)
{
    rex_u32 exec_stream = 0U;
    rex_u32 input_stream = 0U;
    char session_id[PEER_MAX_ID];
    char code[PEER_MAX_ID];

    if (!open_exec(
            self,
            self->environment.long_command,
            &exec_stream,
            session_id,
            sizeof(session_id)
        ))
        return;
    if (!send_takeover(self, exec_stream))
        return;
    if (!open_input(self, session_id, 6U, &input_stream))
        goto cleanup;
    if (!send_raw_data(self, input_stream, "hello\n", 6U))
        goto cleanup;
    if (!peer_finish(self, input_stream))
        goto cleanup;
    if (read_error_code(self, input_stream, code, sizeof(code))
        && strcmp(code, "invalid_non_pty_input") != 0)
        fail(self, "non-PTY input did not return invalid_non_pty_input");

cleanup:
    (void)exec_release(self, session_id);
}

static void test_interrupt(peer *self)
{
    rex_u32 exec_stream = 0U;
    rex_u32 input_stream = 0U;
    char session_id[PEER_MAX_ID];
    char response_id[PEER_MAX_ID];
    rex_message_kind kind = REX_MSG_ERROR;
    rex_buf body;
    rex_wire_ExecControlResponse response;
    rex_arena arena;

    if (!open_exec(
            self,
            self->environment.long_command,
            &exec_stream,
            session_id,
            sizeof(session_id)
        ))
        return;
    if (!send_takeover(self, exec_stream))
        return;
    if (!open_input(self, session_id, 1U, &input_stream))
        goto cleanup;
    if (!send_raw_data(self, input_stream, "\x03", 1U))
        goto cleanup;
    if (!peer_finish(self, input_stream))
        goto cleanup;

    rex_buf_init(&body);
    if (!peer_read(self, input_stream, &kind, &body, PEER_EXEC_TIMEOUT_MS)) {
        rex_buf_free(&body);
        goto cleanup;
    }
    if (kind != REX_MSG_EXEC_WRITE_RESPONSE) {
        fail(self, "interrupt did not return ExecWriteResponse");
        rex_buf_free(&body);
        goto cleanup;
    }
    rex_arena_init(&arena);
    memset(&response, 0, sizeof(response));
    if (rex_wire_ExecControlResponse_decode(
            view_of(body.data, body.len),
            &response,
            &arena,
            0U,
            NULL
        )
            == REX_OK
        && copy_text(
            response_id,
            sizeof(response_id),
            response.daemon_session_id
        )
        && strcmp(response_id, session_id) == 0) {
        /* The daemon confirmed the interrupted session. */
    } else {
        fail(self, "interrupt response has the wrong session id");
    }
    rex_arena_reset(&arena);
    rex_buf_free(&body);

    {
        rex_buf output;
        rex_wire_SourceTerminal terminal;
        char error_code[PEER_MAX_ID];

        rex_buf_init(&output);
        (void)read_exec_result(
            self,
            exec_stream,
            &output,
            &terminal,
            error_code,
            sizeof(error_code)
        );
        rex_buf_free(&output);
    }

cleanup:
    (void)exec_release(self, session_id);
}

static void test_stop_and_release(peer *self)
{
    rex_u32 exec_stream = 0U;
    char session_id[PEER_MAX_ID];

    if (!open_exec(
            self,
            self->environment.long_command,
            &exec_stream,
            session_id,
            sizeof(session_id)
        ))
        return;
    if (!send_takeover(self, exec_stream))
        return;
    if (!exec_stop(self, session_id))
        return;
    (void)exec_release(self, session_id);
}

static void test_release(peer *self)
{
    rex_u32 exec_stream = 0U;
    char session_id[PEER_MAX_ID];

    if (!open_exec(
            self,
            self->environment.long_command,
            &exec_stream,
            session_id,
            sizeof(session_id)
        ))
        return;
    if (!send_takeover(self, exec_stream))
        return;
    (void)exec_release(self, session_id);
}

static void test_takeover_timeout(peer *self)
{
    rex_u32 exec_stream = 0U;
    char session_id[PEER_MAX_ID];
    char code[PEER_MAX_ID];

    if (!open_exec(
            self,
            self->environment.long_command,
            &exec_stream,
            session_id,
            sizeof(session_id)
        ))
        return;
    /* Deliberately skip ExecTakeover and wait for the stream deadline. */
    if (read_error_code(self, exec_stream, code, sizeof(code))
        && strcmp(code, "request_timeout") != 0)
        fail(self, "takeover timeout did not return request_timeout");
}

static void test_input_timeout(peer *self)
{
    rex_u32 exec_stream = 0U;
    rex_u32 input_stream = 0U;
    char session_id[PEER_MAX_ID];
    char code[PEER_MAX_ID];

    if (!open_exec(
            self,
            self->environment.long_command,
            &exec_stream,
            session_id,
            sizeof(session_id)
        ))
        return;
    if (!send_takeover(self, exec_stream))
        return;
    if (!open_input(self, session_id, 6U, &input_stream))
        goto cleanup;
    if (!send_raw_data(self, input_stream, "ab", 2U))
        goto cleanup;
    /* Deliberately omit FIN so the input stream deadline expires. */
    if (read_error_code(self, input_stream, code, sizeof(code))
        && strcmp(code, "request_timeout") != 0)
        fail(self, "input timeout did not return request_timeout");

cleanup:
    (void)exec_release(self, session_id);
}

static int executable_directory(
    const char *argv0,
    char *directory,
    rex_size capacity
)
{
    const char *separator = NULL;
    const char *cursor;
    rex_size length;

    directory[0] = '\0';
    if (argv0 == NULL)
        return 1;
    for (cursor = argv0; *cursor != '\0'; ++cursor) {
        if (*cursor == '\\' || *cursor == '/' || *cursor == ':')
            separator = cursor;
    }
    if (separator == NULL)
        return 1;
    length = (rex_size)(separator - argv0) + 1U;
    if (length >= capacity)
        return 0;
    memcpy(directory, argv0, length);
    directory[length] = '\0';
    return 1;
}

static const char *executable_name(const char *argv0)
{
    const char *name = argv0;

    if (argv0 == NULL)
        return "";
    for (; *argv0 != '\0'; ++argv0) {
        if (*argv0 == '\\' || *argv0 == '/' || *argv0 == ':')
            name = argv0 + 1;
    }
    return name;
}

static int local_command_name(
    const char *name,
    int os2,
    char *out,
    rex_size capacity
)
{
    int length = snprintf(out, capacity, os2 ? "%s" : "./%s", name);

    return length > 0 && (rex_size)length < capacity;
}

static int build_path(
    const char *directory,
    const char *name,
    char separator,
    char *out,
    rex_size capacity
)
{
    rex_size length = strlen(directory);
    rex_size name_length = strlen(name);

    if (length + name_length + 2U > capacity)
        return 0;
    memcpy(out, directory, length);
    if (length != 0U
        && directory[length - 1U] != '/'
        && directory[length - 1U] != '\\') {
        out[length] = separator;
        ++length;
    }
    memcpy(out + length, name, name_length + 1U);
    return 1;
}

static int temp_directory(
    char *directory,
    rex_size capacity,
    char separator
)
{
    const char *value = getenv("TMP");
    rex_size length;

    if (value == NULL || value[0] == '\0')
        value = getenv("TEMP");
    if (value == NULL || value[0] == '\0')
        value = getenv("TMPDIR");
    if (value == NULL || value[0] == '\0')
        value = (separator == '\\') ? "." : "/tmp";
    length = strlen(value);
    if (length + 2U > capacity)
        return 0;
    while (length > 1U
           && (value[length - 1U] == '/' || value[length - 1U] == '\\'))
        --length;
    memcpy(directory, value, length);
    directory[length] = '\0';
    return 1;
}

static int write_config(
    peer *self,
    const char *path,
    rex_u16 port
)
{
    FILE *file = fopen(path, "w");

    if (file == NULL) {
        note("cannot create the peer daemon config");
        return 0;
    }
    fprintf(file, "target = %s\n", PEER_TARGET);
    fprintf(file, "daemon_id = %s\n", PEER_DAEMON_ID);
    fprintf(file, "connection_mode = reverse\n");
    fprintf(file, "reverse_broker_host = 127.0.0.1\n");
    fprintf(file, "reverse_broker_port = %u\n", (unsigned)port);
    fprintf(file, "reverse_transport = http\n");
    fprintf(file, "reverse_allow_insecure_http = true\n");
    fprintf(file, "default_shell = %s\n", self->environment.shell);
    fprintf(file, "max_open_sessions = 8\n");
    fprintf(file, "request_timeout_ms = %u\n", PEER_REQUEST_TIMEOUT_MS);
    fprintf(file, "max_envelope_bytes = 1048576\n");
    fprintf(file, "log_level = off\n");
    if (fclose(file) != 0) {
        note("cannot write the peer daemon config");
        return 0;
    }
    return 1;
}

static int start_daemon(peer *self, const char *workdir, const char *config)
{
    rex_spawn_req request;
    char command[PEER_PATH_BYTES * 2U];
    int length;

    length = snprintf(
        command,
        sizeof(command),
        "%s --run \"%s\"",
        self->environment.daemon_command,
        config
    );
    if (length <= 0 || (rex_size)length >= sizeof(command)) {
        note("the daemon command line is too long");
        return 0;
    }
    memset(&request, 0, sizeof(request));
    request.shell = self->environment.shell;
    request.command = command;
    request.workdir = (workdir != NULL && workdir[0] != '\0') ? workdir : NULL;
    request.stdin_timeout_ms = 1000U;
    request.spawn_timeout_ms = PEER_SPAWN_TIMEOUT_MS;
    {
        rex_error error;
        rex_error_clear(&error);
        if (rex_spawn(self->port, &request, 1U, &self->daemon, &error) != REX_OK) {
            fprintf(
                stderr,
                "FAIL: cannot start daemon: %s (code=%s)\n",
                error.message,
                rex_result_name(error.code)
            );
            fprintf(stderr, "      command: %s\n", command);
            fprintf(
                stderr,
                "      workdir: %s\n",
                request.workdir != NULL ? request.workdir : "(current)"
            );
            fprintf(stderr, "      shell: %s\n", request.shell);
            return 0;
        }
    }
    return 1;
}

static int accept_daemon(peer *self)
{
    rex_u64 deadline = now_ms(self) + PEER_HANDSHAKE_TIMEOUT_MS;

    for (;;) {
        rex_u64 now;
        rex_result result;

        drain_port(self);
        if (self->daemon_exited) {
            note("the daemon exited before connecting");
            return 0;
        }
        result = rex_net_accept(self->listener, 100U, &self->net, NULL);
        if (result == REX_OK)
            return 1;
        if (result != REX_ERR_TIMEOUT) {
            note("cannot accept the daemon connection");
            return 0;
        }
        now = now_ms(self);
        if (now >= deadline) {
            note("the daemon did not connect");
            return 0;
        }
    }
}

static int send_registration_ack(peer *self)
{
    rex_wire_ReverseRegistrationAck ack;
    rex_buf tlv;
    rex_buf out;
    rex_u8 length[4];
    rex_u8 major[2];
    int ok;

    memset(&ack, 0, sizeof(ack));
    ack.accepted = REX_TRUE;
    ack.message = str_of("accepted");
    rex_buf_init(&tlv);
    rex_buf_init(&out);
    ok = rex_wire_ReverseRegistrationAck_write(&tlv, &ack, 0U, NULL) == REX_OK
         && rex_buf_append(&out, REX_PROTOCOL_MAGIC, 8U, NULL) == REX_OK;
    major[0] = (rex_u8)(REX_PROTOCOL_MAJOR & 0xFFU);
    major[1] = (rex_u8)(REX_PROTOCOL_MAJOR >> 8U);
    if (ok)
        ok = rex_buf_append(&out, major, 2U, NULL) == REX_OK;
    rex_write_be32(length, (rex_u32)tlv.len);
    if (ok)
        ok = rex_buf_append(&out, length, 4U, NULL) == REX_OK;
    if (ok)
        ok = rex_buf_append(&out, tlv.data, tlv.len, NULL) == REX_OK;
    if (ok)
        ok = rex_net_send_all(self->net, out.data, out.len, NULL) == REX_OK;
    rex_buf_free(&tlv);
    rex_buf_free(&out);
    return ok;
}

static int receive_registration(peer *self)
{
    rex_u8 preface[10];
    rex_u8 length_bytes[4];
    rex_u8 *payload;
    rex_u32 length;
    rex_u16 major;
    rex_wire_ReverseRegistration registration;
    rex_arena arena;
    int ok = 0;

    if (!net_recv_exact(
            self,
            preface,
            sizeof(preface),
            PEER_HANDSHAKE_TIMEOUT_MS
        ))
        goto done;
    if (memcmp(preface, REX_PROTOCOL_MAGIC, 8U) != 0) {
        note("invalid reverse registration preface");
        goto done;
    }
    major = (rex_u16)preface[8] | (rex_u16)((rex_u16)preface[9] << 8U);
    if (major != REX_PROTOCOL_MAJOR) {
        note("unsupported reverse registration major");
        goto done;
    }
    if (!net_recv_exact(
            self,
            length_bytes,
            sizeof(length_bytes),
            PEER_HANDSHAKE_TIMEOUT_MS
        ))
        goto done;
    length = rex_read_be32(length_bytes);
    if (length == 0U || length > 65536U) {
        note("invalid reverse registration length");
        goto done;
    }
    payload = (rex_u8 *)malloc((rex_size)length);
    if (payload == NULL) {
        note("cannot allocate the registration payload");
        goto done;
    }
    if (!net_recv_exact(
            self,
            payload,
            (rex_size)length,
            PEER_HANDSHAKE_TIMEOUT_MS
        )) {
        free(payload);
        goto done;
    }
    rex_arena_init(&arena);
    memset(&registration, 0, sizeof(registration));
    if (rex_wire_ReverseRegistration_decode(
            view_of(payload, (rex_size)length),
            &registration,
            &arena,
            0U,
            NULL
        )
            != REX_OK
        || registration.target.len != strlen(PEER_TARGET)
        || memcmp(
            registration.target.data,
            PEER_TARGET,
            strlen(PEER_TARGET)
        )
            != 0) {
        note("unexpected reverse registration target");
        rex_arena_reset(&arena);
        free(payload);
        goto done;
    }
    rex_arena_reset(&arena);
    free(payload);
    ok = 1;

done:
    return ok;
}

static int handshake_control(
    peer *self,
    rex_u32 *control_id,
    char *connection_id,
    rex_size connection_capacity
)
{
    rex_wire_Hello hello;
    rex_wire_Welcome welcome;
    rex_wire_Activate activate;
    rex_wire_Activated activated;
    rex_buf tlv;
    rex_buf body;
    rex_message_kind kind = REX_MSG_ERROR;
    rex_arena arena;
    rex_u8 major[2];
    int ok = 0;

    *control_id = 0U;
    connection_id[0] = '\0';
    if (!peer_open_stream(self, control_id))
        return 0;

    memset(&hello, 0, sizeof(hello));
    hello.min_minor = 0U;
    hello.max_minor = REX_PROTOCOL_MAX_MINOR;
    hello.broker_id = str_of("c89-peer");
    rex_buf_init(&tlv);
    rex_buf_init(&body);
    if (rex_wire_Hello_write(&tlv, &hello, 0U, NULL) != REX_OK
        || rex_buf_append(&body, REX_PROTOCOL_MAGIC, 8U, NULL) != REX_OK)
        goto done;
    major[0] = (rex_u8)(REX_PROTOCOL_MAJOR & 0xFFU);
    major[1] = (rex_u8)(REX_PROTOCOL_MAJOR >> 8U);
    if (rex_buf_append(&body, major, 2U, NULL) != REX_OK
        || rex_buf_append(&body, tlv.data, tlv.len, NULL) != REX_OK)
        goto done;
    if (!peer_send(self, *control_id, REX_MSG_HELLO, &body))
        goto done;

    rex_buf_clear(&body);
    if (!peer_read(
            self,
            *control_id,
            &kind,
            &body,
            PEER_HANDSHAKE_TIMEOUT_MS
        ))
        goto done;
    if (kind != REX_MSG_WELCOME) {
        fail(self, "expected Welcome");
        goto done;
    }
    if (body.len < 10U || memcmp(body.data, REX_PROTOCOL_MAGIC, 8U) != 0) {
        fail(self, "invalid Welcome preface");
        goto done;
    }
    rex_arena_init(&arena);
    memset(&welcome, 0, sizeof(welcome));
    if (rex_wire_Welcome_decode(
            view_of(body.data + 10U, body.len - 10U),
            &welcome,
            &arena,
            0U,
            NULL
        )
            != REX_OK) {
        fail(self, "cannot decode Welcome");
        rex_arena_reset(&arena);
        goto done;
    }
    if (!copy_text(
            connection_id,
            connection_capacity,
            welcome.connection_id
        )) {
        fail(self, "Welcome has an invalid connection id");
        rex_arena_reset(&arena);
        goto done;
    }
    rex_arena_reset(&arena);

    memset(&activate, 0, sizeof(activate));
    activate.connection_id = str_of(connection_id);
    rex_buf_clear(&body);
    if (rex_wire_Activate_write(&body, &activate, 0U, NULL) != REX_OK
        || !peer_send(self, *control_id, REX_MSG_ACTIVATE, &body))
        goto done;

    rex_buf_clear(&body);
    if (!peer_read(
            self,
            *control_id,
            &kind,
            &body,
            PEER_HANDSHAKE_TIMEOUT_MS
        ))
        goto done;
    if (kind != REX_MSG_ACTIVATED) {
        fail(self, "expected Activated");
        goto done;
    }
    rex_arena_init(&arena);
    memset(&activated, 0, sizeof(activated));
    if (rex_wire_Activated_decode(
            view_of(body.data, body.len),
            &activated,
            &arena,
            0U,
            NULL
        )
            != REX_OK
        || activated.connection_id.len != strlen(connection_id)
        || memcmp(
            activated.connection_id.data,
            connection_id,
            strlen(connection_id)
        )
            != 0) {
        fail(self, "Activated has the wrong connection id");
        rex_arena_reset(&arena);
        goto done;
    }
    rex_arena_reset(&arena);
    ok = 1;

done:
    rex_buf_free(&tlv);
    rex_buf_free(&body);
    return ok;
}

static void close_peer(peer *self, const char *config_path)
{
    unsigned index;

    if (self->mux != NULL)
        rex_yamux_destroy(self->mux);
    self->mux = NULL;
    if (self->net != NULL)
        rex_net_close(self->net);
    self->net = NULL;
    if (self->listener != NULL)
        rex_net_close(self->listener);
    self->listener = NULL;
    if (self->daemon != NULL) {
        rex_proc_kill(self->daemon);
        rex_proc_release(self->daemon);
        self->daemon = NULL;
    }
    drain_port(self);
    if (self->failures != 0U && self->daemon_log.len != 0U) {
        fprintf(stderr, "daemon output:\n");
        (void)fwrite(
            self->daemon_log.data,
            1U,
            self->daemon_log.len,
            stderr
        );
        fprintf(stderr, "\n");
    }
    if (self->port != NULL) {
        rex_port_close(self->port);
        self->port = NULL;
    }
    rex_block_pool_free(&self->blocks);
    if (config_path != NULL && config_path[0] != '\0')
        (void)remove(config_path);
    for (index = 0U; index < PEER_MAX_STREAMS; ++index)
        rex_buf_free(&self->streams[index].input);
    rex_buf_free(&self->daemon_log);
}

int main(int argc, char **argv)
{
    peer self;
    char directory[PEER_PATH_BYTES];
    char temp[PEER_PATH_BYTES];
    char daemon_name[64];
    char config_path[PEER_PATH_BYTES];
    char connection_id[PEER_MAX_ID];
    rex_u32 control_id = 0U;
    rex_u16 port = 0U;
    char separator;
    unsigned index;

    if (argc > 1 && strcmp(argv[1], "--spawn-helper") == 0)
        return rex_spawn_helper(argc, argv);
    if (argc == 3 && strcmp(argv[1], "--exit") == 0)
        return atoi(argv[2]);
    memset(&self, 0, sizeof(self));
    rex_buf_init(&self.daemon_log);
    for (index = 0U; index < PEER_MAX_STREAMS; ++index)
        rex_buf_init(&self.streams[index].input);

    if (rex_port_open(&self.port, NULL) != REX_OK) {
        note("cannot open the platform port");
        close_peer(&self, NULL);
        return 1;
    }
    self.environment.os2 = strcmp(rex_port_name(self.port), "os2") == 0;
    self.environment.shell = self.environment.os2 ? "cmd.exe" : "/bin/sh";
    self.environment.long_command = self.environment.os2 ? "pause" : "sleep 30";
    separator = self.environment.os2 ? '\\' : '/';
    if (rex_block_pool_init(&self.blocks, 16384U, 8U, NULL) != REX_OK) {
        note("cannot initialize the peer block pool");
        close_peer(&self, NULL);
        return 1;
    }
    rex_port_set_block_pool(self.port, &self.blocks);

    if (!executable_directory(argv[0], directory, sizeof(directory))
        || !local_command_name(
            executable_name(argv[0]),
            self.environment.os2,
            self.environment.self_command,
            sizeof(self.environment.self_command)
        )) {
        note("the peer executable path is too long");
        close_peer(&self, NULL);
        return 1;
    }
    snprintf(
        daemon_name,
        sizeof(daemon_name),
        self.environment.os2 ? "%s.exe" : "%s",
        PEER_DAEMON_NAME
    );
    if (!local_command_name(
            daemon_name,
            self.environment.os2,
            self.environment.daemon_command,
            sizeof(self.environment.daemon_command)
        )
        || !temp_directory(temp, sizeof(temp), separator)
        || !build_path(
            temp,
            PEER_CONFIG_NAME,
            separator,
            config_path,
            sizeof(config_path)
        )) {
        note("the peer paths are too long");
        close_peer(&self, NULL);
        return 1;
    }

    {
        rex_error error;
        rex_error_clear(&error);
        if (rex_net_listen(
                NULL,
                0U,
                &self.listener,
                &port,
                &error
            )
            != REX_OK) {
            fprintf(
                stderr,
                "FAIL: cannot listen on loopback: %s\n",
                error.message
            );
            close_peer(&self, NULL);
            return 1;
        }
    }
    if (!write_config(&self, config_path, port)
        || !start_daemon(&self, directory, config_path)
        || !accept_daemon(&self)
        || !receive_registration(&self)
        || !send_registration_ack(&self)) {
        if (self.failures == 0U)
            note("reverse registration setup failed");
        close_peer(&self, config_path);
        return 1;
    }

    self.mux = rex_yamux_create(REX_YAMUX_MODE_CLIENT, NULL, NULL);
    if (self.mux == NULL) {
        note("cannot create the yamux client");
        close_peer(&self, config_path);
        return 1;
    }
    if (!handshake_control(
            &self,
            &control_id,
            connection_id,
            sizeof(connection_id)
        )) {
        close_peer(&self, config_path);
        return 1;
    }

    test_exec_output_and_exit(&self);
    test_exec_nonzero_exit(&self);
    test_non_pty_input_rejected(&self);
    test_interrupt(&self);
    test_stop_and_release(&self);
    test_release(&self);
    test_takeover_timeout(&self);
    test_input_timeout(&self);

    if (self.failures != 0U && self.daemon_log.len != 0U) {
        fprintf(stderr, "daemon output:\n");
        (void)fwrite(
            self.daemon_log.data,
            1U,
            self.daemon_log.len,
            stderr
        );
        fprintf(stderr, "\n");
    }
    close_peer(&self, config_path);

    if (self.failures != 0U) {
        fprintf(stderr, "%u peer test failure(s)\n", self.failures);
        return 1;
    }
    printf("peer tests passed\n");
    return 0;
}
