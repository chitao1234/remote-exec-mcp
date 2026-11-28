#include "rex/rex_reverse.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if !defined(__WATCOMC__)
#include <unistd.h>
#endif

#include "rex/rex_block.h"
#include "rex/rex_envelope.h"
#include "rex/rex_net.h"
#include "rex/rex_port.h"
#include "rex/rex_yamux.h"
#include "rex/generated/contract.h"
#include "rex/generated/messages.h"
#include "rex/generated/wire_types.h"

enum {
    REVERSE_WAIT_HELLO = 0,
    REVERSE_WAIT_ACTIVATE,
    REVERSE_DONE
};

enum {
    REVERSE_STREAM_FREE = 0,
    REVERSE_STREAM_UNKNOWN,
    REVERSE_STREAM_EXEC,
    REVERSE_STREAM_REQUEST,
    REVERSE_STREAM_INPUT
};

#define REVERSE_MAX_STREAMS 32
#define REVERSE_OUTPUT_WINDOW_MARGIN 64U
#define REVERSE_TX_LIMIT (4U * 1024U * 1024U)
#define REVERSE_TX_MAX_FRAME (REX_YAMUX_HEADER_LEN + REX_YAMUX_MAX_FRAME_DATA)
#define REVERSE_INPUT_BUDGET 65536U
#define REVERSE_INPUT_SLACK (2U * REX_YAMUX_MAX_FRAME_DATA)
#define REVERSE_EVENT_BUDGET 256U
#define REVERSE_WAIT_ACTIVE 5U
#define REVERSE_WAIT_BUSY 1U
#define REVERSE_WAIT_IDLE 10U
#define REVERSE_PORT_BUDGET 64U
#define REVERSE_OUTPUT_HIGH (512U * 1024U)
#define REVERSE_OUTPUT_LOW (128U * 1024U)
#define REVERSE_OUTPUT_QUANTUM (64U * 1024U)
#define REVERSE_HANDSHAKE_TIMEOUT_MS 10000U
/* Root exit can leave descendants writing to the pipe; drain them for a
   bounded window before selecting the finite tail. */
#define REVERSE_OUTPUT_DRAIN_MS 3000U

typedef struct exec_session exec_session;

typedef enum {
    EXEC_PHASE_RUNNING = 0,
    EXEC_PHASE_STOPPING,
    EXEC_PHASE_EXITED,
    EXEC_PHASE_TERMINAL,
    EXEC_PHASE_RETIRING,
    EXEC_PHASE_ORPHANED
} exec_phase;

typedef enum {
    EXEC_OUTPUT_OPEN = 0,
    EXEC_OUTPUT_EOF,
    EXEC_OUTPUT_FAILED
} exec_output_end;

typedef struct {
    int published;
    rex_u64 offset;
} exec_terminal;

typedef struct {
    int code;
    int signal;
} exec_process_exit;

typedef struct {
    rex_block *head;
    rex_block *tail;
    rex_u64 queued_bytes;
    rex_u64 drain_deadline_ms;
    int paused;
} exec_output;

typedef struct {
    rex_u32 streams[REVERSE_MAX_STREAMS];
    unsigned count;
    rex_u64 deadline_ms;
} exec_retire;

typedef struct {
    rex_u32 id;
    int role;
    rex_buf input;
    rex_u64 content_bytes;
    rex_u64 received;
    char interrupt_data[8];
    rex_size interrupt_len;
    int input_rejected;
    rex_u64 deadline_ms;
    exec_session *session;
} exec_stream;

struct exec_session {
    struct exec_session *next;
    rex_u32 stream_id;
    rex_u64 token;
    rex_proc *proc;
    rex_u64 offset;
    rex_u64 started_ms;
    char id[32];
    int opened;
    int takeover;
    int replay_sent;
    exec_output output;
    exec_output_end output_end;
    exec_phase phase;
    exec_terminal terminal;
    exec_retire retire;
    exec_process_exit exit;
};

static int session_output_closed(const exec_session *session)
{
    return session->phase == EXEC_PHASE_TERMINAL
        || session->phase == EXEC_PHASE_RETIRING
        || session->phase == EXEC_PHASE_ORPHANED;
}

static int session_retiring(const exec_session *session)
{
    return session->phase == EXEC_PHASE_RETIRING;
}

typedef struct {
    rex_core *core;
    rex_net *net;
    rex_yamux *mux;
    rex_u32 control_id;
    int state;
    rex_buf control_input;
    rex_arena arena;
    char instance[17];
    char connection[17];
    char hostname[64];
    rex_wire_InstanceId instance_id;
    rex_buf tx;
    rex_size tx_offset;
    rex_u64 handshake_deadline_ms;
    exec_stream streams[REVERSE_MAX_STREAMS];
    exec_session *sessions;
    exec_session *flush_cursor;
} reverse_state;

static void log_session_event(
    reverse_state *state,
    rex_log_level level,
    const char *event,
    const exec_session *session
)
{
    rex_log_line line;

    if (session == NULL)
        return;
    rex_log_begin(&line, level, "exec", event);
    rex_log_str(&line, "session", session->id);
    rex_log_uint(&line, "stream", session->stream_id);
    rex_log_flush(state->core->port, &line);
}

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

static rex_bool str_equal(rex_str value, const char *expected)
{
    rex_size length = strlen(expected);
    return value.len == length
        && (length == 0U || memcmp(value.data, expected, length) == 0);
}

static const char *host_arch(void)
{
#if defined(__WATCOMC__)
    return "i386";
#else
    return (sizeof(void *) == 8U) ? "x86_64" : "i386";
#endif
}

static const char *host_platform(void)
{
#if defined(__WATCOMC__)
    return "os2";
#elif defined(__linux__)
    return "linux";
#elif defined(__APPLE__)
    return "macos";
#elif defined(__FreeBSD__)
    return "freebsd";
#else
    return "posix";
#endif
}

static void fill_hostname(reverse_state *state)
{
#if defined(__WATCOMC__)
    const char *name = getenv("HOSTNAME");
    if (name != NULL && name[0] != '\0')
        snprintf(state->hostname, sizeof(state->hostname), "%s", name);
    else
        snprintf(state->hostname, sizeof(state->hostname), "os2");
#else
    if (gethostname(state->hostname, sizeof(state->hostname) - 1U) != 0)
        state->hostname[0] = '\0';
    state->hostname[sizeof(state->hostname) - 1U] = '\0';
    if (state->hostname[0] == '\0')
        snprintf(state->hostname, sizeof(state->hostname), "%s", host_platform());
#endif
}

static void make_identity(rex_core *core, reverse_state *state)
{
    static unsigned long counter;
    unsigned long seed;
    unsigned index;

    ++counter;
    seed = (unsigned long)rex_port_now_ms(core->port) + counter;
    snprintf(state->instance, sizeof(state->instance), "c89-inst-%07lu", seed % 10000000UL);
    snprintf(
        state->connection,
        sizeof(state->connection),
        "c89-conn-%07lu",
        (seed ^ 0x5A5AUL) % 10000000UL
    );
    for (index = 0U; index < 16U; ++index)
        state->instance_id.value[index] = (rex_u8)state->instance[index];
}

static exec_stream *find_stream(reverse_state *state, rex_u32 id)
{
    unsigned index;

    for (index = 0U; index < REVERSE_MAX_STREAMS; ++index) {
        if (state->streams[index].id == id && id != 0U)
            return &state->streams[index];
    }
    return NULL;
}

static exec_stream *open_stream(reverse_state *state, rex_u32 id)
{
    unsigned index;

    for (index = 0U; index < REVERSE_MAX_STREAMS; ++index) {
        exec_stream *stream = &state->streams[index];
        if (stream->id == 0U) {
            stream->id = id;
            stream->role = REVERSE_STREAM_UNKNOWN;
            rex_buf_init(&stream->input);
            return stream;
        }
    }
    return NULL;
}

static void clear_stream(exec_stream *stream)
{
    if (stream == NULL)
        return;
    rex_buf_free(&stream->input);
    rex_buf_init(&stream->input);
    stream->id = 0U;
    stream->role = REVERSE_STREAM_FREE;
    stream->content_bytes = 0U;
    stream->received = 0U;
    stream->interrupt_len = 0U;
    stream->input_rejected = 0;
    stream->deadline_ms = 0U;
    stream->session = NULL;
}

static exec_session *find_session_by_token(reverse_state *state, rex_u64 token)
{
    exec_session *session;

    for (session = state->sessions; session != NULL; session = session->next) {
        if (session->token == token && token != 0U)
            return session;
    }
    return NULL;
}

static exec_session *find_session_by_id(reverse_state *state, rex_str id)
{
    exec_session *session;

    for (session = state->sessions; session != NULL; session = session->next) {
        if (str_equal(id, session->id))
            return session;
    }
    return NULL;
}

static unsigned session_count(reverse_state *state)
{
    unsigned count = 0U;
    exec_session *session;

    for (session = state->sessions; session != NULL; session = session->next)
        ++count;
    return count;
}

static void release_pending_blocks(reverse_state *state, exec_session *session)
{
    rex_block *block = session->output.head;

    while (block != NULL) {
        rex_block *next = block->next;
        rex_block_release(&state->core->blocks, block);
        block = next;
    }
    session->output.head = NULL;
    session->output.tail = NULL;
    session->output.queued_bytes = 0U;
}

static void remove_session_ex(
    reverse_state *state,
    exec_session *session,
    rex_bool terminate
)
{
    exec_session **link = &state->sessions;
    unsigned index;

    while (*link != NULL) {
        if (*link == session) {
            *link = session->next;
            break;
        }
        link = &(*link)->next;
    }
    for (index = 0U; index < REVERSE_MAX_STREAMS; ++index) {
        exec_stream *stream = &state->streams[index];
        if (stream->id != 0U && stream->session == session) {
            rex_yamux_reset_stream(state->mux, stream->id, NULL);
            clear_stream(stream);
        }
    }
    if (state->flush_cursor == session)
        state->flush_cursor = session->next;
    log_session_event(state, REX_LOG_DEBUG, "session removed", session);
    release_pending_blocks(state, session);
    if (session->proc != NULL) {
        if (terminate)
            rex_proc_release(session->proc);
        else
            rex_proc_release_retired(session->proc);
    }
    free(session);
}

static void remove_session(reverse_state *state, exec_session *session)
{
    remove_session_ex(state, session, REX_TRUE);
}

static void abandon_session(reverse_state *state, exec_session *session)
{
    if (session == NULL)
        return;
    if (session->proc != NULL) {
        rex_proc_kill(session->proc);
        rex_proc_release(session->proc);
        session->proc = NULL;
    }
    log_session_event(state, REX_LOG_DEBUG, "session abandoned", session);
    session->phase = EXEC_PHASE_ORPHANED;
    session->output.drain_deadline_ms = 0U;
    session->output.paused = 0;
    release_pending_blocks(state, session);
}

static rex_size output_high_water(const rex_core *core)
{
    rex_size stride = core->blocks.stride;
    rex_size pool = (rex_size)core->blocks.count * stride;
    rex_size high = REVERSE_OUTPUT_HIGH;

    if (pool != 0U && high > pool / 2U)
        high = pool / 2U;
    if (high < stride * 2U)
        high = stride * 2U;
    return high;
}

static rex_size output_low_water(const rex_core *core)
{
    rex_size high = output_high_water(core);
    rex_size low = high / 4U;

    if (low < core->blocks.stride)
        low = core->blocks.stride;
    if (low >= high)
        low = (high > 0U) ? high - 1U : 0U;
    return low;
}

static void update_backpressure(reverse_state *state, exec_session *session)
{
    rex_size high;
    rex_size low;

    if (session->proc == NULL || session->phase == EXEC_PHASE_ORPHANED
        || session->phase == EXEC_PHASE_RETIRING)
        return;
    high = output_high_water(state->core);
    low = output_low_water(state->core);
    if (!session->output.paused && session->output.queued_bytes >= high) {
        session->output.paused = 1;
        rex_proc_set_output_paused(session->proc, REX_TRUE);
    } else if (session->output.paused && session->output.queued_bytes <= low) {
        session->output.paused = 0;
        rex_proc_set_output_paused(session->proc, REX_FALSE);
    }
}

static void output_enqueue(
    reverse_state *state,
    exec_session *session,
    rex_block *block
)
{
    block->next = NULL;
    if (session->output.tail != NULL)
        session->output.tail->next = block;
    else
        session->output.head = block;
    session->output.tail = block;
    session->output.queued_bytes += (rex_u64)block->len;
    update_backpressure(state, session);
}

static void output_consume(reverse_state *state, exec_session *session, rex_size chunk)
{
    rex_block *block = session->output.head;

    if (block == NULL || chunk == 0U)
        return;
    session->offset += chunk;
    if (block->len >= chunk)
        block->len -= chunk;
    else
        block->len = 0U;
    if (session->output.queued_bytes >= (rex_u64)chunk)
        session->output.queued_bytes -= (rex_u64)chunk;
    else
        session->output.queued_bytes = 0U;
    if (block->len == 0U) {
        session->output.head = block->next;
        if (session->output.head == NULL)
            session->output.tail = NULL;
        rex_block_release(&state->core->blocks, block);
    } else {
        memmove(block->data, block->data + chunk, block->len);
    }
    update_backpressure(state, session);
}

static rex_bool evict_abandoned(reverse_state *state)
{
    exec_session *session;

    for (session = state->sessions; session != NULL; session = session->next) {
        if (session->phase == EXEC_PHASE_ORPHANED) {
            remove_session(state, session);
            return REX_TRUE;
        }
    }
    return REX_FALSE;
}

static exec_session *create_session(
    rex_core *core,
    reverse_state *state,
    rex_u32 stream_id,
    rex_error *err
)
{
    static unsigned long counter;
    exec_session *session;
    rex_u64 now;

    while (session_count(state) >= core->config.max_open_sessions) {
        if (!evict_abandoned(state)) {
            rex_error_set(err, REX_ERR_CLOSED, "exec session limit reached");
            return NULL;
        }
    }
    session = (exec_session *)calloc(1U, sizeof(*session));
    if (session == NULL) {
        rex_error_set(err, REX_ERR_NOMEM, "exec session allocation failed");
        return NULL;
    }
    ++counter;
    now = rex_port_now_ms(core->port);
    session->stream_id = stream_id;
    session->token = now * 1000U + (counter % 1000U);
    if (session->token == 0U)
        session->token = 1U;
    session->started_ms = now;
    snprintf(
        session->id,
        sizeof(session->id),
        "c89s%07lu%08lu",
        (unsigned long)(now % 10000000U),
        counter
    );
    session->next = state->sessions;
    state->sessions = session;
    log_session_event(state, REX_LOG_DEBUG, "session created", session);
    return session;
}

static rex_result write_envelope_stream(
    reverse_state *state,
    rex_u32 stream_id,
    rex_message_kind kind,
    rex_buf *body,
    rex_error *err
)
{
    rex_buf envelope;
    rex_size accepted = 0U;
    rex_result result;

    rex_buf_init(&envelope);
    result = rex_envelope_encode(&envelope, kind, view_of(body->data, body->len), err);
    if (result == REX_OK) {
        result = rex_yamux_write_stream(
            state->mux,
            stream_id,
            envelope.data,
            envelope.len,
            &accepted,
            err
        );
        if (result == REX_OK && accepted != envelope.len) {
            rex_error_set(err, REX_ERR_IO, "yamux accepted a partial message");
            result = REX_ERR_IO;
        }
    }
    rex_buf_free(&envelope);
    return result;
}

static rex_result send_message(
    reverse_state *state,
    rex_u32 stream_id,
    rex_message_kind kind,
    rex_buf *body,
    rex_error *err
)
{
    return write_envelope_stream(state, stream_id, kind, body, err);
}

static rex_result send_wire_error(
    reverse_state *state,
    rex_u32 stream_id,
    const char *kind,
    const char *code,
    const char *message,
    rex_error *err
)
{
    rex_wire_Error error;
    rex_buf body;
    rex_result result;

    memset(&error, 0, sizeof(error));
    error.kind = str_of(kind);
    error.code = str_of(code);
    error.message = str_of(message);
    error.retryable = REX_FALSE;
    rex_buf_init(&body);
    result = rex_wire_Error_write(&body, &error, 0U, err);
    if (result == REX_OK)
        result = send_message(state, stream_id, REX_MSG_ERROR, &body, err);
    rex_buf_free(&body);
    return result;
}

static rex_result finish_stream_error(
    reverse_state *state,
    exec_stream *stream,
    const char *kind,
    const char *code,
    const char *message,
    rex_error *err
)
{
    rex_result result;

    result = send_wire_error(state, stream->id, kind, code, message, err);
    if (result == REX_ERR_AGAIN) {
        rex_yamux_reset_stream(state->mux, stream->id, NULL);
        result = REX_OK;
    } else if (result == REX_OK) {
        result = rex_yamux_finish_stream(state->mux, stream->id, err);
        if (result == REX_ERR_INVALID || result == REX_ERR_AGAIN)
            result = REX_OK;
    }
    clear_stream(stream);
    return result;
}

static rex_result build_welcome(
    rex_core *core,
    reverse_state *state,
    rex_buf *body,
    rex_error *err
)
{
    rex_wire_Welcome welcome;
    rex_buf tlv;
    rex_result result;
    rex_u8 major[2];

    memset(&welcome, 0, sizeof(welcome));
    welcome.protocol_minor = 0U;
    welcome.daemon_id = str_of(core->config.daemon_id);
    welcome.instance_id = state->instance_id;
    welcome.connection_id = str_of(state->connection);

    welcome.metadata.exec_yield_policy.exec_command.default_ms = 10000U;
    welcome.metadata.exec_yield_policy.exec_command.min_ms = 250U;
    welcome.metadata.exec_yield_policy.exec_command.max_ms = 30000U;
    welcome.metadata.exec_yield_policy.write_stdin_poll.default_ms = 5000U;
    welcome.metadata.exec_yield_policy.write_stdin_poll.min_ms = 5000U;
    welcome.metadata.exec_yield_policy.write_stdin_poll.max_ms = 300000U;
    welcome.metadata.exec_yield_policy.write_stdin_input.default_ms = 250U;
    welcome.metadata.exec_yield_policy.write_stdin_input.min_ms = 250U;
    welcome.metadata.exec_yield_policy.write_stdin_input.max_ms = 30000U;
    welcome.metadata.target = str_of(core->config.target);
    welcome.metadata.daemon_id = str_of(core->config.daemon_id);
    welcome.metadata.daemon_instance_id.data = state->instance;
    welcome.metadata.daemon_instance_id.len = 16U;
    welcome.metadata.identity.daemon_version = str_of("c89-mini");
    welcome.metadata.identity.hostname = str_of(state->hostname);
    welcome.metadata.identity.platform = str_of(host_platform());
    welcome.metadata.identity.arch = str_of(host_arch());
    welcome.metadata.capabilities.supports_exec = REX_TRUE;
    welcome.metadata.capabilities.supports_apply_patch = REX_FALSE;
    welcome.metadata.capabilities.supports_pty = REX_FALSE;
    welcome.metadata.capabilities.supports_port_forward = REX_FALSE;
    welcome.metadata.capabilities.supports_file_tools = REX_FALSE;
    welcome.metadata.capabilities.has_supports_transfer = REX_TRUE;
    welcome.metadata.capabilities.supports_transfer = REX_FALSE;
    welcome.metadata.supports_image_read = REX_FALSE;
    welcome.metadata.supports_transcript_sink = REX_FALSE;
    welcome.metadata.supports_transfer_compression = REX_FALSE;

    rex_buf_init(&tlv);
    result = rex_wire_Welcome_write(&tlv, &welcome, 0U, err);
    if (result != REX_OK) {
        rex_buf_free(&tlv);
        return result;
    }
    rex_buf_init(body);
    result = rex_buf_append(body, REX_PROTOCOL_MAGIC, 8U, err);
    major[0] = (rex_u8)(REX_PROTOCOL_MAJOR & 0xFFU);
    major[1] = (rex_u8)(REX_PROTOCOL_MAJOR >> 8U);
    if (result == REX_OK)
        result = rex_buf_append(body, major, 2U, err);
    if (result == REX_OK)
        result = rex_buf_append(body, tlv.data, tlv.len, err);
    rex_buf_free(&tlv);
    if (result != REX_OK)
        rex_buf_free(body);
    return result;
}

static rex_result recv_exact(rex_net *net, void *data, rex_size len, rex_error *err)
{
    rex_u8 *bytes = (rex_u8 *)data;
    rex_size offset = 0U;

    while (offset < len) {
        rex_size got = 0U;
        rex_result result = rex_net_recv(
            net,
            bytes + offset,
            len - offset,
            &got,
            5000U,
            err
        );
        if (result == REX_ERR_TIMEOUT) {
            rex_error_set(err, REX_ERR_TIMEOUT, "reverse registration timed out");
            return REX_ERR_TIMEOUT;
        }
        if (result != REX_OK)
            return result;
        if (got == 0U) {
            rex_error_set(err, REX_ERR_CLOSED, "reverse connection closed during registration");
            return REX_ERR_CLOSED;
        }
        offset += got;
    }
    return REX_OK;
}

static rex_result send_registration(rex_core *core, reverse_state *state, rex_error *err)
{
    rex_wire_ReverseRegistration registration;
    rex_buf tlv;
    rex_buf out;
    rex_u8 length[4];
    rex_u8 major[2];
    rex_result result;

    memset(&registration, 0, sizeof(registration));
    registration.target = str_of(core->config.target);
    registration.daemon_instance_id.data = state->instance;
    registration.daemon_instance_id.len = 16U;
    rex_buf_init(&tlv);
    result = rex_wire_ReverseRegistration_write(&tlv, &registration, 0U, err);
    if (result != REX_OK) {
        rex_buf_free(&tlv);
        return result;
    }
    rex_buf_init(&out);
    result = rex_buf_append(&out, REX_PROTOCOL_MAGIC, 8U, err);
    major[0] = (rex_u8)(REX_PROTOCOL_MAJOR & 0xFFU);
    major[1] = (rex_u8)(REX_PROTOCOL_MAJOR >> 8U);
    if (result == REX_OK)
        result = rex_buf_append(&out, major, 2U, err);
    rex_write_be32(length, (rex_u32)tlv.len);
    if (result == REX_OK)
        result = rex_buf_append(&out, length, 4U, err);
    if (result == REX_OK)
        result = rex_buf_append(&out, tlv.data, tlv.len, err);
    rex_buf_free(&tlv);
    if (result == REX_OK)
        result = rex_net_send_all(state->net, out.data, out.len, err);
    rex_buf_free(&out);
    return result;
}

static rex_result recv_registration_ack(reverse_state *state, rex_error *err)
{
    rex_u8 preface[10];
    rex_u8 length_bytes[4];
    rex_u8 *payload;
    rex_u32 length;
    rex_u16 major;
    rex_wire_ReverseRegistrationAck ack;
    rex_result result;

    result = recv_exact(state->net, preface, sizeof(preface), err);
    if (result != REX_OK)
        return result;
    if (memcmp(preface, REX_PROTOCOL_MAGIC, 8U) != 0) {
        rex_error_set(err, REX_ERR_INVALID, "invalid reverse ack preface");
        return REX_ERR_INVALID;
    }
    major = (rex_u16)preface[8] | (rex_u16)((rex_u16)preface[9] << 8U);
    if (major != REX_PROTOCOL_MAJOR) {
        rex_error_set(err, REX_ERR_INVALID, "unsupported reverse ack major");
        return REX_ERR_INVALID;
    }
    result = recv_exact(state->net, length_bytes, sizeof(length_bytes), err);
    if (result != REX_OK)
        return result;
    length = rex_read_be32(length_bytes);
    if ((rex_u64)length > REX_LIMIT_MAX_REVERSE_REGISTRATION_BYTES) {
        rex_error_set(err, REX_ERR_INVALID, "reverse ack exceeds the size limit");
        return REX_ERR_INVALID;
    }
    payload = (rex_u8 *)malloc((rex_size)length);
    if (payload == NULL && length != 0U) {
        rex_error_set(err, REX_ERR_NOMEM, "reverse ack allocation failed");
        return REX_ERR_NOMEM;
    }
    result = recv_exact(state->net, payload, (rex_size)length, err);
    if (result == REX_OK) {
        rex_arena_reset(&state->arena);
        memset(&ack, 0, sizeof(ack));
        result = rex_wire_ReverseRegistrationAck_decode(
            view_of(payload, (rex_size)length),
            &ack,
            &state->arena,
            0U,
            err
        );
        if (result == REX_OK && !ack.accepted) {
            rex_error_set(err, REX_ERR_INVALID, "reverse registration was rejected");
            result = REX_ERR_INVALID;
        }
        rex_arena_reset(&state->arena);
    }
    free(payload);
    return result;
}

static rex_result handle_hello(
    rex_core *core,
    reverse_state *state,
    rex_view body,
    rex_error *err
)
{
    rex_wire_Hello hello;
    rex_buf welcome;
    rex_result result;
    rex_u16 major;

    if (body.len < 10U || memcmp(body.data, REX_PROTOCOL_MAGIC, 8U) != 0) {
        rex_error_set(err, REX_ERR_INVALID, "invalid hello preface");
        return REX_ERR_INVALID;
    }
    major = (rex_u16)body.data[8] | (rex_u16)((rex_u16)body.data[9] << 8U);
    if (major != REX_PROTOCOL_MAJOR) {
        rex_error_set(err, REX_ERR_INVALID, "unsupported protocol major");
        return REX_ERR_INVALID;
    }
    rex_arena_reset(&state->arena);
    memset(&hello, 0, sizeof(hello));
    result = rex_wire_Hello_decode(
        view_of(body.data + 10U, body.len - 10U),
        &hello,
        &state->arena,
        0U,
        err
    );
    if (result != REX_OK)
        return result;
    if (hello.min_minor > REX_PROTOCOL_MAX_MINOR) {
        rex_error_set(err, REX_ERR_INVALID, "no compatible protocol minor");
        return REX_ERR_INVALID;
    }
    result = build_welcome(core, state, &welcome, err);
    if (result == REX_OK) {
        result = send_message(state, state->control_id, REX_MSG_WELCOME, &welcome, err);
        rex_buf_free(&welcome);
    }
    rex_arena_reset(&state->arena);
    if (result == REX_OK) {
        rex_log_line line;
        rex_log_begin(&line, REX_LOG_DEBUG, "reverse", "hello accepted");
        rex_log_str(&line, "connection", state->connection);
        rex_log_flush(core->port, &line);
        state->state = REVERSE_WAIT_ACTIVATE;
    }
    return result;
}

static rex_result handle_activate(
    reverse_state *state,
    rex_view body,
    rex_error *err
)
{
    rex_wire_Activate activate;
    rex_wire_Activated activated;
    rex_buf reply;
    rex_result result;

    rex_arena_reset(&state->arena);
    memset(&activate, 0, sizeof(activate));
    result = rex_wire_Activate_decode(body, &activate, &state->arena, 0U, err);
    if (result != REX_OK)
        return result;
    if (!str_equal(activate.connection_id, state->connection)) {
        rex_error_set(err, REX_ERR_INVALID, "activation connection id mismatch");
        return REX_ERR_INVALID;
    }
    memset(&activated, 0, sizeof(activated));
    activated.connection_id = str_of(state->connection);
    rex_buf_init(&reply);
    result = rex_wire_Activated_write(&reply, &activated, 0U, err);
    if (result == REX_OK)
        result = send_message(state, state->control_id, REX_MSG_ACTIVATED, &reply, err);
    rex_buf_free(&reply);
    rex_arena_reset(&state->arena);
    if (result == REX_OK) {
        rex_log_line line;
        rex_log_begin(&line, REX_LOG_INFO, "reverse", "ready");
        rex_log_str(&line, "connection", state->connection);
        rex_log_flush(state->core->port, &line);
        state->state = REVERSE_DONE;
    }
    return result;
}

static rex_result process_control(
    rex_core *core,
    reverse_state *state,
    rex_error *err
)
{
    for (;;) {
        rex_message_kind kind;
        rex_view body;
        rex_size consumed;
        rex_envelope_status status;
        rex_result result;

        status = rex_envelope_decode_limited(
            view_of(state->control_input.data, state->control_input.len),
            core->config.max_envelope_bytes,
            &kind,
            &body,
            &consumed,
            err
        );
        if (status == REX_ENVELOPE_TRUNCATED)
            return REX_OK;
        if (status != REX_ENVELOPE_OK)
            return REX_ERR_INVALID;
        if (kind == REX_MSG_HELLO && state->state == REVERSE_WAIT_HELLO) {
            result = handle_hello(core, state, body, err);
        } else if (kind == REX_MSG_ACTIVATE && state->state == REVERSE_WAIT_ACTIVATE) {
            result = handle_activate(state, body, err);
        } else if (kind == REX_MSG_ERROR) {
            rex_error_set(err, REX_ERR_INVALID, "peer rejected the handshake");
            result = REX_ERR_INVALID;
        } else {
            rex_error_set(err, REX_ERR_INVALID, "unexpected control message");
            result = REX_ERR_INVALID;
        }
        if (result != REX_OK)
            return result;
        rex_buf_consume(&state->control_input, consumed);
    }
}

static rex_result send_exec_opened(reverse_state *state, exec_session *session, rex_error *err)
{
    rex_wire_ExecControlResponse response;
    rex_buf body;
    rex_result result;

    memset(&response, 0, sizeof(response));
    response.daemon_session_id = str_of(session->id);
    response.daemon_instance_id.data = state->instance;
    response.daemon_instance_id.len = 16U;
    rex_buf_init(&body);
    result = rex_wire_ExecControlResponse_write(&body, &response, 0U, err);
    if (result == REX_OK)
        result = send_message(state, session->stream_id, REX_MSG_EXEC_OPENED, &body, err);
    rex_buf_free(&body);
    return result;
}

static rex_result send_exec_response(
    reverse_state *state,
    rex_u32 stream_id,
    const char *session_id,
    rex_error *err
)
{
    rex_wire_ExecControlResponse response;
    rex_buf body;
    rex_result result;

    memset(&response, 0, sizeof(response));
    if (session_id != NULL)
        response.daemon_session_id = str_of(session_id);
    response.daemon_instance_id.data = state->instance;
    response.daemon_instance_id.len = 16U;
    rex_buf_init(&body);
    result = rex_wire_ExecControlResponse_write(&body, &response, 0U, err);
    if (result == REX_OK)
        result = send_message(state, stream_id, REX_MSG_EXEC_WRITE_RESPONSE, &body, err);
    rex_buf_free(&body);
    return result;
}

static void fail_stream(reverse_state *state, exec_stream *stream)
{
    if (stream->id != 0U)
        rex_yamux_reset_stream(state->mux, stream->id, NULL);
    clear_stream(stream);
}

static rex_result handle_exec_open(
    rex_core *core,
    reverse_state *state,
    exec_stream *stream,
    rex_view body,
    rex_error *err
)
{
    rex_wire_ExecOpen open;
    rex_wire_ExecStartRequest *request;
    rex_spawn_req spawn;
    exec_session *session;
    rex_proc *proc = NULL;
    rex_result result;

    rex_arena_reset(&state->arena);
    memset(&open, 0, sizeof(open));
    result = rex_wire_ExecOpen_decode(body, &open, &state->arena, 0U, err);
    if (result != REX_OK) {
        rex_arena_reset(&state->arena);
        return finish_stream_error(
            state,
            stream,
            "invalid_input",
            "bad_request",
            "invalid ExecOpen body",
            err
        );
    }
    if (open.kind != REX_WIRE_EXEC_OPEN_KIND_START) {
        rex_arena_reset(&state->arena);
        return finish_stream_error(
            state,
            stream,
            "not_found",
            "unknown_session",
            "exec resume is not supported",
            err
        );
    }
    request = &open.value.as_start;
    if (request->tty) {
        rex_arena_reset(&state->arena);
        return finish_stream_error(
            state,
            stream,
            "unsupported",
            "tty_unsupported",
            "PTY sessions are not supported",
            err
        );
    }
    session = create_session(core, state, stream->id, err);
    if (session == NULL) {
        rex_arena_reset(&state->arena);
        return finish_stream_error(
            state,
            stream,
            "resource_exhausted",
            "exec_session_limit_exceeded",
            "exec session limit reached",
            err
        );
    }
    memset(&spawn, 0, sizeof(spawn));
    spawn.command = request->cmd.data;
    spawn.shell = request->has_shell
        ? request->shell.data
        : (core->config.default_shell[0] != '\0'
            ? core->config.default_shell
            : NULL);
    spawn.login = request->has_login && request->login;
    spawn.workdir = request->has_workdir
        ? request->workdir.data
        : (core->config.workdir[0] != '\0' ? core->config.workdir : NULL);
    spawn.spawn_timeout_ms = core->config.spawn_timeout_ms;
    result = rex_spawn(core->port, &spawn, session->token, &proc, err);
    rex_arena_reset(&state->arena);
    if (result != REX_OK) {
        int invalid = (result == REX_ERR_INVALID);
        int timed_out = (result == REX_ERR_TIMEOUT);
        remove_session(state, session);
        return finish_stream_error(
            state,
            stream,
            invalid ? "invalid_input" : (timed_out ? "timeout" : "internal"),
            invalid ? "bad_request" : (timed_out ? "request_timeout" : "internal_error"),
            err->message,
            err
        );
    }
    session->proc = proc;
    stream->deadline_ms = rex_port_now_ms(core->port) + core->config.request_timeout_ms;
    stream->role = REVERSE_STREAM_EXEC;
    stream->session = session;
    result = send_exec_opened(state, session, err);
    if (result == REX_ERR_AGAIN)
        return REX_OK;
    if (result != REX_OK) {
        remove_session(state, session);
        fail_stream(state, stream);
        return result;
    }
    session->opened = 1;
    return REX_OK;
}

static rex_result send_exec_control_reply(
    reverse_state *state,
    exec_stream *stream,
    rex_message_kind kind,
    rex_error *err
)
{
    rex_buf reply;
    rex_result result;

    rex_buf_init(&reply);
    result = send_message(state, stream->id, kind, &reply, err);
    rex_buf_free(&reply);
    if (result == REX_ERR_AGAIN) {
        rex_yamux_reset_stream(state->mux, stream->id, NULL);
        clear_stream(stream);
        return REX_OK;
    }
    if (result != REX_OK) {
        clear_stream(stream);
        return result;
    }
    result = rex_yamux_finish_stream(state->mux, stream->id, err);
    clear_stream(stream);
    return (result == REX_ERR_INVALID || result == REX_ERR_AGAIN)
        ? REX_OK
        : result;
}

static rex_result finish_session_retire(
    reverse_state *state,
    exec_session *session,
    const char *reason,
    rex_error *err
)
{
    rex_u32 ids[REVERSE_MAX_STREAMS];
    unsigned count = session->retire.count;
    unsigned index;
    rex_result result = REX_OK;

    if (count > REVERSE_MAX_STREAMS)
        count = REVERSE_MAX_STREAMS;
    for (index = 0U; index < count; ++index)
        ids[index] = session->retire.streams[index];
    log_session_event(state, REX_LOG_DEBUG, reason, session);
    remove_session_ex(state, session, REX_FALSE);
    for (index = 0U; index < count; ++index) {
        exec_stream *stream = find_stream(state, ids[index]);
        if (stream == NULL)
            continue;
        result = send_exec_control_reply(
            state,
            stream,
            REX_MSG_EXEC_RELEASED,
            err
        );
        if (result != REX_OK)
            return result;
    }
    return REX_OK;
}

static rex_result handle_exec_control(
    rex_core *core,
    reverse_state *state,
    exec_stream *stream,
    rex_message_kind kind,
    rex_view body,
    rex_error *err
)
{
    exec_session *session = NULL;
    rex_str session_id;
    rex_wire_ExecReleaseMode release_mode;
    rex_result result;
    int releasing = (kind == REX_MSG_EXEC_RELEASE);
    int committed = 0;
    int finish_now = 0;

    REX_UNUSED(core);
    session_id.data = NULL;
    session_id.len = 0U;
    memset(&release_mode, 0, sizeof(release_mode));
    rex_arena_reset(&state->arena);
    if (releasing) {
        rex_wire_ExecRelease release;
        memset(&release, 0, sizeof(release));
        result = rex_wire_ExecRelease_decode(body, &release, &state->arena, 0U, err);
        if (result == REX_OK) {
            session_id = release.daemon_session_id;
            release_mode = release.mode;
            committed = (release_mode.kind
                == REX_WIRE_EXEC_RELEASE_MODE_KIND_COMMITTED);
        }
    } else {
        rex_wire_ExecStop stop;
        memset(&stop, 0, sizeof(stop));
        result = rex_wire_ExecStop_decode(body, &stop, &state->arena, 0U, err);
        if (result == REX_OK)
            session_id = stop.daemon_session_id;
    }
    if (result != REX_OK) {
        rex_arena_reset(&state->arena);
        return finish_stream_error(
            state,
            stream,
            "invalid_input",
            "bad_request",
            "invalid exec control body",
            err
        );
    }
    if (releasing
        && release_mode.kind != REX_WIRE_EXEC_RELEASE_MODE_KIND_COMMITTED
        && release_mode.kind != REX_WIRE_EXEC_RELEASE_MODE_KIND_ABANDON) {
        rex_arena_reset(&state->arena);
        return finish_stream_error(
            state,
            stream,
            "invalid_input",
            "bad_request",
            "unknown exec release mode",
            err
        );
    }
    session = find_session_by_id(state, session_id);
    if (session == NULL) {
        if (releasing) {
            stream->role = REVERSE_STREAM_REQUEST;
            rex_arena_reset(&state->arena);
            return send_exec_control_reply(
                state,
                stream,
                REX_MSG_EXEC_RELEASED,
                err
            );
        }
        rex_arena_reset(&state->arena);
        return finish_stream_error(
            state,
            stream,
            "not_found",
            "unknown_session",
            "Unknown daemon session",
            err
        );
    }
    stream->role = REVERSE_STREAM_REQUEST;
    if (releasing && committed) {
        if (session_retiring(session)) {
            rex_arena_reset(&state->arena);
            return finish_stream_error(
                state,
                stream,
                "not_found",
                "unknown_session",
                "Unknown daemon session",
                err
            );
        }
        if (!session->terminal.published
            || session->terminal.offset != release_mode.value.as_committed) {
            rex_arena_reset(&state->arena);
            return finish_stream_error(
                state,
                stream,
                "invalid_input",
                "bad_request",
                "release does not match committed source terminal",
                err
            );
        }
        log_session_event(state, REX_LOG_DEBUG, "session release", session);
        remove_session_ex(state, session, REX_FALSE);
        rex_arena_reset(&state->arena);
        return send_exec_control_reply(
            state,
            stream,
            REX_MSG_EXEC_RELEASED,
            err
        );
    }
    if (releasing) {
        if (session_retiring(session)) {
            if (session->retire.count >= REVERSE_MAX_STREAMS) {
                rex_arena_reset(&state->arena);
                return finish_stream_error(
                    state,
                    stream,
                    "resource_exhausted",
                    "too_many_pending_releases",
                    "too many pending releases",
                    err
                );
            }
            session->retire.streams[session->retire.count++] = stream->id;
            rex_arena_reset(&state->arena);
            return REX_OK;
        }
        if (session->retire.count >= REVERSE_MAX_STREAMS) {
            rex_arena_reset(&state->arena);
            return finish_stream_error(
                state,
                stream,
                "resource_exhausted",
                "too_many_pending_releases",
                "too many pending releases",
                err
            );
        }
        session->retire.streams[session->retire.count++] = stream->id;
        finish_now = (session->phase == EXEC_PHASE_TERMINAL
            || session->phase == EXEC_PHASE_EXITED
            || session->phase == EXEC_PHASE_ORPHANED);
        session->phase = EXEC_PHASE_RETIRING;
        session->retire.deadline_ms = 0U;
        session->output.drain_deadline_ms = 0U;
        release_pending_blocks(state, session);
        if (session->output.paused) {
            session->output.paused = 0;
            if (session->proc != NULL)
                rex_proc_set_output_paused(session->proc, REX_FALSE);
        }
        log_session_event(state, REX_LOG_DEBUG, "session abandon", session);
        if (finish_now) {
            rex_arena_reset(&state->arena);
            return finish_session_retire(state, session, "session abandoned", err);
        }
        if (session->proc != NULL)
            rex_proc_kill(session->proc);
        session->retire.deadline_ms = rex_port_now_ms(state->core->port)
            + state->core->config.abandon_timeout_ms;
        rex_arena_reset(&state->arena);
        return REX_OK;
    }
    if (session_retiring(session) || session->phase == EXEC_PHASE_ORPHANED) {
        rex_arena_reset(&state->arena);
        return finish_stream_error(
            state,
            stream,
            "not_found",
            "unknown_session",
            "Unknown daemon session",
            err
        );
    }
    log_session_event(state, REX_LOG_DEBUG, "session stop", session);
    if (session->phase == EXEC_PHASE_RUNNING)
        session->phase = EXEC_PHASE_STOPPING;
    if (session->proc != NULL && session->phase == EXEC_PHASE_STOPPING)
        rex_proc_kill(session->proc);
    rex_arena_reset(&state->arena);
    return send_exec_control_reply(
        state,
        stream,
        REX_MSG_EXEC_STOPPED,
        err
    );
}

static rex_result handle_exec_write_start(
    reverse_state *state,
    exec_stream *stream,
    rex_view body,
    rex_error *err
)
{
    rex_wire_ExecWriteStart start;
    exec_session *session;
    rex_result result;

    rex_arena_reset(&state->arena);
    memset(&start, 0, sizeof(start));
    result = rex_wire_ExecWriteStart_decode(body, &start, &state->arena, 0U, err);
    if (result != REX_OK) {
        rex_arena_reset(&state->arena);
        return finish_stream_error(
            state,
            stream,
            "invalid_input",
            "bad_request",
            "invalid ExecWriteStart body",
            err
        );
    }
    session = find_session_by_id(state, start.daemon_session_id);
    if (session == NULL || session->proc == NULL || session_retiring(session)
        || session->phase == EXEC_PHASE_ORPHANED) {
        rex_arena_reset(&state->arena);
        return finish_stream_error(
            state,
            stream,
            "not_found",
            "unknown_session",
            "Unknown daemon session",
            err
        );
    }
    if (start.content_bytes != 0U || start.has_pty_size) {
        if (session->phase == EXEC_PHASE_STOPPING) {
            rex_arena_reset(&state->arena);
            return finish_stream_error(
                state,
                stream,
                "conflict",
                "exec_session_closing",
                "exec session is closing",
                err
            );
        }
        if (session->phase == EXEC_PHASE_EXITED
            || session->phase == EXEC_PHASE_TERMINAL) {
            rex_arena_reset(&state->arena);
            return finish_stream_error(
                state,
                stream,
                "conflict",
                "exec_session_exited",
                "exec session has exited",
                err
            );
        }
    }
    if (start.has_pty_size) {
        rex_arena_reset(&state->arena);
        return finish_stream_error(
            state,
            stream,
            "unsupported",
            "tty_unsupported",
            "PTY resize requires a tty session",
            err
        );
    }
    stream->role = REVERSE_STREAM_INPUT;
    stream->session = session;
    stream->deadline_ms = rex_port_now_ms(state->core->port)
        + state->core->config.request_timeout_ms;
    stream->content_bytes = start.content_bytes;
    stream->received = 0U;
    stream->interrupt_len = 0U;
    stream->input_rejected = 0;
    if (start.content_bytes != 0U && start.content_bytes != 1U
        && start.content_bytes != 2U && start.content_bytes != 6U) {
        stream->input_rejected = 1;
    }
    rex_arena_reset(&state->arena);
    return REX_OK;
}

static rex_bool interrupt_matches(const char *data, rex_size len)
{
    char lower[8];
    rex_size index;

    if (len == 1U && data[0] == '\x03')
        return REX_TRUE;
    if (len == 0U || len >= sizeof(lower))
        return REX_FALSE;
    for (index = 0U; index < len; ++index) {
        char value = data[index];
        if (value >= 'A' && value <= 'Z')
            value = (char)(value - 'A' + 'a');
        lower[index] = value;
    }
    lower[len] = '\0';
    return strcmp(lower, "^c") == 0 || strcmp(lower, "ctrl+c") == 0
        || strcmp(lower, "ctrl-c") == 0;
}

static rex_result process_stream_input(
    rex_core *core,
    reverse_state *state,
    exec_stream *stream,
    rex_error *err
)
{
    rex_result result = REX_OK;

    for (;;) {
        if (stream->id == 0U)
            return REX_OK;
        if (stream->role == REVERSE_STREAM_INPUT) {
            rex_message_kind kind;
            rex_view body;
            rex_size consumed;
            rex_envelope_status status;

            status = rex_envelope_decode_limited(
                view_of(stream->input.data, stream->input.len),
                core->config.max_envelope_bytes,
                &kind,
                &body,
                &consumed,
                err
            );
            if (status == REX_ENVELOPE_TRUNCATED)
                return REX_OK;
            if (status != REX_ENVELOPE_OK || kind != REX_MSG_RAW_DATA) {
                return finish_stream_error(
                    state,
                    stream,
                    "invalid_input",
                    "bad_request",
                    "unexpected exec input frame",
                    err
                );
            }
            if (!stream->input_rejected) {
                if (stream->interrupt_len + body.len > sizeof(stream->interrupt_data)) {
                    stream->input_rejected = 1;
                } else {
                    memcpy(
                        stream->interrupt_data + stream->interrupt_len,
                        body.data,
                        body.len
                    );
                    stream->interrupt_len += body.len;
                }
            }
            stream->received += (rex_u64)body.len;
            rex_buf_consume(&stream->input, consumed);
            continue;
        }
        if (stream->role == REVERSE_STREAM_REQUEST)
            return REX_OK;

        {
            rex_message_kind kind;
            rex_view body;
            rex_size consumed;
            rex_envelope_status status;

            status = rex_envelope_decode_limited(
                view_of(stream->input.data, stream->input.len),
                core->config.max_envelope_bytes,
                &kind,
                &body,
                &consumed,
                err
            );
            if (status == REX_ENVELOPE_TRUNCATED)
                return REX_OK;
            if (status != REX_ENVELOPE_OK) {
                return finish_stream_error(
                    state,
                    stream,
                    "invalid_input",
                    "bad_request",
                    "invalid exec stream envelope",
                    err
                );
            }
            if (stream->role == REVERSE_STREAM_UNKNOWN) {
                if (kind == REX_MSG_EXEC_OPEN) {
                    result = handle_exec_open(core, state, stream, body, err);
                    if (result != REX_OK)
                        return result;
                } else if (kind == REX_MSG_EXEC_STOP || kind == REX_MSG_EXEC_RELEASE) {
                    result = handle_exec_control(core, state, stream, kind, body, err);
                    if (result != REX_OK)
                        return result;
                } else if (kind == REX_MSG_EXEC_WRITE_START) {
                    result = handle_exec_write_start(state, stream, body, err);
                    if (result != REX_OK)
                        return result;
                } else {
                    return finish_stream_error(
                        state,
                        stream,
                        "invalid_input",
                        "bad_request",
                        "unexpected exec stream message",
                        err
                    );
                }
            } else if (stream->role == REVERSE_STREAM_EXEC) {
                if (kind == REX_MSG_EXEC_TAKEOVER) {
                    stream->deadline_ms = 0U;
                    if (stream->session != NULL)
                        stream->session->takeover = 1;
                } else if (kind != REX_MSG_EXEC_PROGRESS) {
                    return finish_stream_error(
                        state,
                        stream,
                        "invalid_input",
                        "bad_request",
                        "unexpected exec output message",
                        err
                    );
                }
            }
            if (stream->id == 0U)
                return REX_OK;
            rex_buf_consume(&stream->input, consumed);
            if (stream->role == REVERSE_STREAM_REQUEST)
                return REX_OK;
        }
    }
}

static rex_result finish_input_stream(
    reverse_state *state,
    exec_stream *stream,
    rex_error *err
)
{
    rex_result result;
    exec_session *session = stream->session;

    if (session == NULL || session->proc == NULL || session_retiring(session)
        || session->phase == EXEC_PHASE_ORPHANED) {
        return finish_stream_error(
            state,
            stream,
            "not_found",
            "unknown_session",
            "Unknown daemon session",
            err
        );
    }
    if (session->phase == EXEC_PHASE_STOPPING && stream->content_bytes != 0U) {
        return finish_stream_error(
            state,
            stream,
            "conflict",
            "exec_session_closing",
            "exec session is closing",
            err
        );
    }
    if (stream->received != stream->content_bytes) {
        return finish_stream_error(
            state,
            stream,
            "invalid_input",
            "bad_request",
            "exec input length does not match content_bytes",
            err
        );
    }
    if (stream->input_rejected) {
        return finish_stream_error(
            state,
            stream,
            "invalid_input",
            "invalid_non_pty_input",
            "non-PTY stdin only accepts an interrupt command",
            err
        );
    }
    if (stream->content_bytes != 0U) {
        if (!interrupt_matches(stream->interrupt_data, stream->interrupt_len)) {
            return finish_stream_error(
                state,
                stream,
                "invalid_input",
                "invalid_non_pty_input",
                "non-PTY stdin only accepts an interrupt command",
                err
            );
        }
        rex_proc_interrupt(session->proc);
    }
    result = send_exec_response(state, stream->id, session->id, err);
    if (result == REX_ERR_AGAIN) {
        rex_yamux_reset_stream(state->mux, stream->id, NULL);
        clear_stream(stream);
        return REX_OK;
    }
    if (result != REX_OK) {
        clear_stream(stream);
        return result;
    }
    result = rex_yamux_finish_stream(state->mux, stream->id, err);
    clear_stream(stream);
    return (result == REX_ERR_INVALID || result == REX_ERR_AGAIN) ? REX_OK : result;
}

static rex_result process_stream_closed(
    reverse_state *state,
    exec_stream *stream,
    rex_error *err
)
{
    if (stream->role == REVERSE_STREAM_INPUT)
        return finish_input_stream(state, stream, err);
    clear_stream(stream);
    return REX_OK;
}

static rex_result send_terminal(reverse_state *state, exec_session *session, rex_error *err)
{
    rex_wire_SourceTerminal terminal;
    rex_buf body;
    rex_result result;

    if (session_output_closed(session)
        || session->output_end == EXEC_OUTPUT_OPEN
        || session->phase != EXEC_PHASE_EXITED)
        return REX_OK;
    if (!rex_yamux_has_stream(state->mux, session->stream_id)) {
        session->output.drain_deadline_ms = 0U;
        session->phase = EXEC_PHASE_TERMINAL;
        return REX_OK;
    }
    memset(&terminal, 0, sizeof(terminal));
    terminal.final_offset = session->offset;
    terminal.wall_time_ms = rex_port_now_ms(state->core->port) - session->started_ms;
    if (session->output_end == EXEC_OUTPUT_FAILED) {
        terminal.outcome.kind = REX_WIRE_SOURCE_OUTCOME_KIND_CAPTURE_FAILED;
        terminal.outcome.value.as_capture_failed.error.kind = str_of("internal");
        terminal.outcome.value.as_capture_failed.error.code = str_of("exec_session_lost");
        terminal.outcome.value.as_capture_failed.error.message = str_of("exec output capture failed");
        terminal.outcome.value.as_capture_failed.has_process_exit = REX_TRUE;
        terminal.outcome.value.as_capture_failed.process_exit.kind =
            REX_WIRE_PROCESS_EXIT_KIND_CODE;
        terminal.outcome.value.as_capture_failed.process_exit.value.as_code = session->exit.code;
    } else {
        terminal.outcome.kind = REX_WIRE_SOURCE_OUTCOME_KIND_EXITED;
        if (session->exit.signal != 0) {
            terminal.outcome.value.as_exited.kind = REX_WIRE_PROCESS_EXIT_KIND_SIGNAL;
            terminal.outcome.value.as_exited.value.as_signal = session->exit.signal;
        } else {
            terminal.outcome.value.as_exited.kind = REX_WIRE_PROCESS_EXIT_KIND_CODE;
            terminal.outcome.value.as_exited.value.as_code = session->exit.code;
        }
    }
    rex_buf_init(&body);
    result = rex_wire_SourceTerminal_write(&body, &terminal, 0U, err);
    if (result == REX_OK)
        result = send_message(state, session->stream_id, REX_MSG_EXEC_TERMINAL, &body, err);
    rex_buf_free(&body);
    if (result == REX_ERR_AGAIN)
        return REX_OK;
    if (result == REX_OK) {
        session->output.drain_deadline_ms = 0U;
        session->terminal.published = 1;
        session->terminal.offset = session->offset;
        session->phase = EXEC_PHASE_TERMINAL;
        result = rex_yamux_finish_stream(state->mux, session->stream_id, err);
        if (result == REX_ERR_INVALID)
            result = REX_OK;
    }
    return result;
}

static rex_result send_session_output(
    reverse_state *state,
    exec_session *session,
    rex_bool *made_progress,
    rex_error *err
)
{
    rex_result result = REX_OK;
    rex_size budget = REVERSE_OUTPUT_QUANTUM;

    *made_progress = REX_FALSE;
    if (session_output_closed(session))
        return REX_OK;
    if (!session->opened) {
        result = send_exec_opened(state, session, err);
        if (result == REX_ERR_AGAIN)
            return REX_OK;
        if (result != REX_OK)
            return result;
        session->opened = 1;
        *made_progress = REX_TRUE;
    }
    if (!session->takeover)
        return REX_OK;
    if (!session->replay_sent) {
        rex_wire_ReplayInfo replay;
        rex_buf body;

        memset(&replay, 0, sizeof(replay));
        replay.earliest_offset = 0U;
        replay.total_bytes = session->offset;
        rex_buf_init(&body);
        result = rex_wire_ReplayInfo_write(&body, &replay, 0U, err);
        if (result == REX_OK)
            result = send_message(state, session->stream_id, REX_MSG_REPLAY_INFO, &body, err);
        rex_buf_free(&body);
        if (result == REX_ERR_AGAIN)
            return REX_OK;
        if (result != REX_OK)
            return result;
        session->replay_sent = 1;
        *made_progress = REX_TRUE;
    }
    while (session->output.head != NULL && budget != 0U) {
        rex_block *block = session->output.head;
        rex_size remaining;
        rex_size chunk;
        rex_u32 window;
        rex_wire_ExecOutputChunk text;
        rex_buf body;

        if (!rex_yamux_has_stream(state->mux, session->stream_id)) {
            abandon_session(state, session);
            break;
        }
        window = rex_yamux_send_window(state->mux, session->stream_id);
        if (window <= REVERSE_OUTPUT_WINDOW_MARGIN)
            break;
        remaining = block->len;
        chunk = window - REVERSE_OUTPUT_WINDOW_MARGIN;
        if (chunk > remaining)
            chunk = remaining;
        if (chunk > budget)
            chunk = budget;
        if (chunk == 0U)
            break;
        memset(&text, 0, sizeof(text));
        text.from_offset = session->offset;
        text.text.data = (char *)block->data;
        text.text.len = chunk;
        rex_buf_init(&body);
        result = rex_wire_ExecOutputChunk_write(&body, &text, 0U, err);
        if (result == REX_OK)
            result = send_message(
                state,
                session->stream_id,
                REX_MSG_EXEC_OUTPUT_CHUNK,
                &body,
                err
            );
        rex_buf_free(&body);
        if (result == REX_ERR_AGAIN) {
            result = REX_OK;
            break;
        }
        if (result != REX_OK)
            return result;
        output_consume(state, session, chunk);
        budget -= chunk;
        *made_progress = REX_TRUE;
    }
    if (session->output.head == NULL && !session_output_closed(session)) {
        result = send_terminal(state, session, err);
        if (result != REX_OK)
            return result;
        if (session_output_closed(session))
            *made_progress = REX_TRUE;
    }
    return result;
}

static rex_result flush_sessions(
    reverse_state *state,
    rex_bool *made_progress,
    rex_error *err
)
{
    exec_session *start;
    exec_session *session;
    rex_result result;

    *made_progress = REX_FALSE;
    start = (state->flush_cursor != NULL) ? state->flush_cursor : state->sessions;
    if (start == NULL)
        return REX_OK;
    session = start;
    do {
        rex_bool one = REX_FALSE;
        result = send_session_output(state, session, &one, err);
        if (result != REX_OK)
            return result;
        if (one)
            *made_progress = REX_TRUE;
        session = (session->next != NULL) ? session->next : state->sessions;
    } while (session != NULL && session != start);
    state->flush_cursor = (start->next != NULL) ? start->next : state->sessions;
    return REX_OK;
}

static rex_result handle_port_event(
    rex_core *core,
    reverse_state *state,
    rex_event *event,
    rex_error *err
)
{
    exec_session *session;

    REX_UNUSED(core);
    session = find_session_by_token(state, event->token);
    if (session == NULL) {
        if (event->block != NULL)
            rex_block_release(&state->core->blocks, event->block);
        return REX_OK;
    }
    switch (event->type) {
    case REX_EVENT_SPAWNED:
        break;
    case REX_EVENT_OUTPUT:
        if (session_output_closed(session)) {
            rex_block_release(&state->core->blocks, event->block);
            break;
        }
        output_enqueue(state, session, event->block);
        break;
    case REX_EVENT_OUTPUT_EOF:
        if (session->output_end == EXEC_OUTPUT_OPEN)
            session->output_end = EXEC_OUTPUT_EOF;
        session->output.drain_deadline_ms = 0U;
        break;
    case REX_EVENT_EXIT:
        session->exit.code = event->code;
        session->exit.signal = event->signal;
        if (session_retiring(session))
            return finish_session_retire(state, session, "session abandoned", err);
        if (session->phase == EXEC_PHASE_RUNNING
            || session->phase == EXEC_PHASE_STOPPING) {
            session->phase = EXEC_PHASE_EXITED;
            if (session->output_end == EXEC_OUTPUT_OPEN)
                session->output.drain_deadline_ms =
                    rex_port_now_ms(state->core->port) + REVERSE_OUTPUT_DRAIN_MS;
        }
        break;
    case REX_EVENT_ERROR:
        session->output_end = EXEC_OUTPUT_FAILED;
        session->output.drain_deadline_ms = 0U;
        break;
    default:
        break;
    }
    REX_UNUSED(err);
    return REX_OK;
}

static rex_result process_port_events(rex_core *core, reverse_state *state, rex_error *err)
{
    rex_event event;
    unsigned count = 0U;

    memset(&event, 0, sizeof(event));
    while (count < REVERSE_PORT_BUDGET && rex_port_poll_event(core->port, &event)) {
        rex_result result = handle_port_event(core, state, &event, err);
        memset(&event, 0, sizeof(event));
        ++count;
        if (result != REX_OK)
            return result;
    }
    return REX_OK;
}

static rex_result expire_retires(
    reverse_state *state,
    rex_u64 now,
    rex_error *err
)
{
    exec_session *session = state->sessions;

    while (session != NULL) {
        exec_session *next = session->next;

        if (session_retiring(session)
            && session->retire.deadline_ms != 0U
            && now >= session->retire.deadline_ms) {
            rex_result result = finish_session_retire(
                state,
                session,
                "session abandon timeout",
                err
            );
            if (result != REX_OK)
                return result;
        }
        session = next;
    }
    return REX_OK;
}

static rex_result expire_output_drains(
    reverse_state *state,
    rex_u64 now
)
{
    exec_session *session;

    for (session = state->sessions; session != NULL; session = session->next) {
        if (session->phase != EXEC_PHASE_EXITED
            || session->output_end != EXEC_OUTPUT_OPEN
            || session->output.drain_deadline_ms == 0U
            || now < session->output.drain_deadline_ms)
            continue;
        session->output.drain_deadline_ms = 0U;
        if (session->output.paused) {
            session->output.paused = 0;
            if (session->proc != NULL)
                rex_proc_set_output_paused(session->proc, REX_FALSE);
        }
        if (session->proc != NULL)
            rex_proc_finish_output(session->proc);
        log_session_event(state, REX_LOG_DEBUG, "session output drained", session);
    }
    return REX_OK;
}

static rex_result expire_timers(
    reverse_state *state,
    rex_u64 now,
    rex_error *err
)
{
    unsigned index;

    if (state->state != REVERSE_DONE && state->handshake_deadline_ms != 0U
        && now >= state->handshake_deadline_ms) {
        rex_error_set(err, REX_ERR_TIMEOUT, "reverse handshake timed out");
        return REX_ERR_TIMEOUT;
    }
    for (index = 0U; index < REVERSE_MAX_STREAMS; ++index) {
        exec_stream *stream = &state->streams[index];
        rex_result result;

        if (stream->id == 0U || stream->deadline_ms == 0U || now < stream->deadline_ms)
            continue;
        if (stream->role == REVERSE_STREAM_EXEC && stream->session != NULL
            && !stream->session->takeover) {
            abandon_session(state, stream->session);
            result = finish_stream_error(
                state,
                stream,
                "timeout",
                "request_timeout",
                "exec takeover timed out",
                err
            );
        } else if (stream->role == REVERSE_STREAM_INPUT) {
            result = finish_stream_error(
                state,
                stream,
                "timeout",
                "request_timeout",
                "exec input timed out",
                err
            );
        } else {
            stream->deadline_ms = 0U;
            result = REX_OK;
        }
        if (result != REX_OK)
            return result;
    }
    {
        rex_result result = expire_retires(state, now, err);
        if (result != REX_OK)
            return result;
    }
    return expire_output_drains(state, now);
}

static rex_result append_input(
    rex_core *core,
    rex_buf *input,
    const void *data,
    rex_size len,
    rex_error *err
)
{
    rex_size limit = core->config.max_envelope_bytes;

    if (limit > REX_SIZE_MAX - REVERSE_INPUT_SLACK)
        limit = REX_SIZE_MAX;
    else
        limit += REVERSE_INPUT_SLACK;
    if (len > limit || input->len > limit - len) {
        rex_error_set(err, REX_ERR_INVALID, "input buffer limit exceeded");
        return REX_ERR_INVALID;
    }
    return rex_buf_append(input, data, len, err);
}

static rex_result handle_stream_event(
    rex_core *core,
    reverse_state *state,
    rex_yamux_event *event,
    rex_error *err
)
{
    exec_stream *stream;
    rex_result result = REX_OK;

    if (event->type == REX_YAMUX_EV_STREAM_OPENED) {
        if (state->control_id == 0U && state->state == REVERSE_WAIT_HELLO) {
            state->control_id = event->stream_id;
        } else if (open_stream(state, event->stream_id) == NULL) {
            result = rex_yamux_reset_stream(state->mux, event->stream_id, err);
        }
        return result;
    }
    if (event->type == REX_YAMUX_EV_STREAM_DATA) {
        if (event->stream_id == state->control_id) {
            result = append_input(
                core,
                &state->control_input,
                event->data,
                event->len,
                err
            );
            if (result == REX_OK && event->len != 0U)
                result = rex_yamux_consume_stream(
                    state->mux,
                    event->stream_id,
                    event->len,
                    err
                );
            if (result == REX_OK)
                result = process_control(core, state, err);
            return result;
        }
        stream = find_stream(state, event->stream_id);
        if (stream == NULL) {
            result = rex_yamux_reset_stream(state->mux, event->stream_id, err);
            if (result == REX_ERR_INVALID)
                result = REX_OK;
            return result;
        }
        result = append_input(
            core,
            &stream->input,
            event->data,
            event->len,
            err
        );
        if (result == REX_OK && event->len != 0U)
            result = rex_yamux_consume_stream(
                state->mux,
                event->stream_id,
                event->len,
                err
            );
        if (result == REX_OK)
            result = process_stream_input(core, state, stream, err);
        return result;
    }
    if (event->type == REX_YAMUX_EV_STREAM_CLOSED
        || event->type == REX_YAMUX_EV_STREAM_RESET) {
        if (event->stream_id == state->control_id) {
            if (state->state != REVERSE_DONE) {
                rex_error_set(err, REX_ERR_INVALID, "control stream closed before activation");
                return REX_ERR_INVALID;
            }
            state->control_id = 0U;
            return REX_OK;
        }
        stream = find_stream(state, event->stream_id);
        if (stream != NULL) {
            if (event->type == REX_YAMUX_EV_STREAM_RESET) {
                if (stream->role == REVERSE_STREAM_EXEC && stream->session != NULL)
                    abandon_session(state, stream->session);
                clear_stream(stream);
                return REX_OK;
            }
            result = process_stream_closed(state, stream, err);
        }
        return result;
    }
    if (event->type == REX_YAMUX_EV_CONNECTION_CLOSED) {
        rex_error_set(err, REX_ERR_CLOSED, "yamux connection closed");
        return REX_ERR_CLOSED;
    }
    if (event->type == REX_YAMUX_EV_ERROR) {
        rex_error_set(err, REX_ERR_INVALID, rex_yamux_last_error(state->mux));
        return REX_ERR_INVALID;
    }
    return REX_OK;
}

static rex_result process_yamux_events(
    rex_core *core,
    reverse_state *state,
    unsigned *processed,
    rex_error *err
)
{
    rex_yamux_event event;
    unsigned count = 0U;

    while (count < REVERSE_EVENT_BUDGET && rex_yamux_next_event(state->mux, &event)) {
        rex_result result = handle_stream_event(core, state, &event, err);
        rex_yamux_event_release(&event);
        if (result != REX_OK) {
            *processed = count;
            return result;
        }
        ++count;
    }
    *processed = count;
    return REX_OK;
}

static rex_result flush_tx(reverse_state *state, rex_error *err)
{
    while (state->tx_offset < state->tx.len) {
        rex_size sent = 0U;
        rex_result result;

        if (state->tx.data == NULL) {
            rex_log_line line;
            rex_log_begin(&line, REX_LOG_ERROR, "reverse", "tx buffer is null");
            rex_log_uint(&line, "len", state->tx.len);
            rex_log_uint(&line, "offset", state->tx_offset);
            rex_log_flush(state->core->port, &line);
            state->tx_offset = 0U;
            rex_buf_clear(&state->tx);
            return REX_ERR_INTERNAL;
        }
        result = rex_net_send_partial(
            state->net,
            state->tx.data + state->tx_offset,
            state->tx.len - state->tx_offset,
            &sent,
            err
        );
        if (result == REX_ERR_AGAIN)
            return REX_OK;
        if (result != REX_OK) {
            rex_log_line line;
            rex_log_begin(&line, REX_LOG_ERROR, "reverse", "tx send failed");
            rex_log_uint(&line, "len", state->tx.len);
            rex_log_uint(&line, "offset", state->tx_offset);
            rex_log_uint(&line, "cap", state->tx.cap);
            rex_log_str(&line, "message", (err != NULL) ? err->message : "");
            rex_log_flush(state->core->port, &line);
            return result;
        }
        state->tx_offset += sent;
    }
    if (state->tx_offset == state->tx.len) {
        rex_buf_clear(&state->tx);
        state->tx_offset = 0U;
    }
    return REX_OK;
}

static rex_result fill_tx(reverse_state *state, rex_error *err)
{
    rex_yamux_frame frame;

    /* tx.len is the append end and tx_offset the unsent start. Compact
       only after half the capacity is consumed; if the tail is short and
       the prefix is small, leave the frame queued for flush_tx to drain. */
    while (state->tx.len - state->tx_offset < REVERSE_TX_LIMIT) {
        rex_size tail = state->tx.cap - state->tx.len;
        rex_size frame_size;
        rex_result result;

        if (tail < (rex_size)REVERSE_TX_MAX_FRAME
            && state->tx_offset != 0U) {
            if (state->tx_offset >= state->tx.cap / 2U) {
                rex_buf_consume(&state->tx, state->tx_offset);
                state->tx_offset = 0U;
            } else {
                break;
            }
        }
        if (!rex_yamux_next_frame(state->mux, &frame))
            break;
        frame_size = (rex_size)REX_YAMUX_HEADER_LEN + frame.body_len;
        result = rex_buf_reserve(&state->tx, state->tx.len + frame_size, err);
        if (result == REX_OK)
            result = rex_buf_append(
                &state->tx,
                frame.header,
                REX_YAMUX_HEADER_LEN,
                err
            );
        if (result == REX_OK)
            result = rex_buf_append(&state->tx, frame.body, frame.body_len, err);
        rex_yamux_frame_release(&frame);
        if (result != REX_OK)
            return result;
    }
    return REX_OK;
}

static rex_result pump_transport(reverse_state *state, rex_error *err)
{
    rex_result result = flush_tx(state, err);

    if (result != REX_OK)
        return result;
    result = fill_tx(state, err);
    if (result != REX_OK)
        return result;
    return flush_tx(state, err);
}

static rex_result poll_net(
    reverse_state *state,
    rex_bool *got_input,
    rex_bool *peer_closed,
    rex_error *err
)
{
    rex_u8 buffer[16384];
    rex_size total = 0U;

    *got_input = REX_FALSE;
    *peer_closed = REX_FALSE;
    while (total < REVERSE_INPUT_BUDGET) {
        rex_size got = 0U;
        rex_result result = rex_net_recv(
            state->net,
            buffer,
            sizeof(buffer),
            &got,
            0U,
            err
        );
        if (result == REX_ERR_TIMEOUT)
            break;
        if (result != REX_OK)
            return result;
        if (got == 0U) {
            *peer_closed = REX_TRUE;
            break;
        }
        result = rex_yamux_input(state->mux, buffer, got, err);
        if (result != REX_OK)
            return result;
        *got_input = REX_TRUE;
        total += got;
        if (got < sizeof(buffer))
            break;
    }
    return REX_OK;
}

static rex_u32 wait_timeout_ms(reverse_state *state)
{
    if (state->tx.len > state->tx_offset)
        return REVERSE_WAIT_BUSY;
    if (state->state != REVERSE_DONE)
        return REVERSE_WAIT_ACTIVE;
    if (state->sessions != NULL)
        return REVERSE_WAIT_ACTIVE;
    return REVERSE_WAIT_IDLE;
}

static void drain_transport(reverse_state *state, rex_u32 timeout_ms)
{
    rex_u64 deadline = rex_port_now_ms(state->core->port) + timeout_ms;
    rex_error drain_error;

    rex_error_clear(&drain_error);
    while (rex_port_now_ms(state->core->port) < deadline) {
        rex_event event;
        rex_result result = pump_transport(state, &drain_error);
        if (result != REX_OK)
            break;
        if (state->tx.len == state->tx_offset)
            break;
        memset(&event, 0, sizeof(event));
        if (rex_port_wait_event(state->core->port, &event, 1U) && event.block != NULL)
            rex_block_release(&state->core->blocks, event.block);
    }
}

static void shutdown_sessions(reverse_state *state)
{
    exec_session *session = state->sessions;

    {
        rex_log_line line;
        rex_log_begin(&line, REX_LOG_INFO, "reverse", "shutdown sessions start");
        rex_log_flush(state->core->port, &line);
    }
    while (session != NULL) {
        exec_session *next = session->next;
        log_session_event(state, REX_LOG_DEBUG, "shutdown release start", session);
        release_pending_blocks(state, session);
        if (session->proc != NULL)
            rex_proc_release(session->proc);
        log_session_event(state, REX_LOG_DEBUG, "shutdown release done", session);
        free(session);
        session = next;
    }
    state->sessions = NULL;
}

rex_result rex_reverse_run(rex_core *core, rex_error *err)
{
    reverse_state state;
    rex_result result;
    rex_bool running;
    unsigned index;

    if (core == NULL || core->port == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid reverse core");
        return REX_ERR_INVALID;
    }
    if (core->config.daemon_id[0] == '\0' || core->config.target[0] == '\0') {
        rex_error_set(err, REX_ERR_INVALID, "target and daemon_id are required");
        return REX_ERR_INVALID;
    }
    if (core->config.reverse_broker_host[0] == '\0'
        || core->config.reverse_broker_port == 0U) {
        rex_error_set(err, REX_ERR_INVALID, "reverse broker address is required");
        return REX_ERR_INVALID;
    }
    memset(&state, 0, sizeof(state));
    state.core = core;
    fill_hostname(&state);
    make_identity(core, &state);
    rex_buf_init(&state.control_input);
    rex_buf_init(&state.tx);
    rex_arena_init(&state.arena);
    for (index = 0U; index < REVERSE_MAX_STREAMS; ++index) {
        rex_buf_init(&state.streams[index].input);
    }

    {
        rex_log_line line;
        rex_log_begin(&line, REX_LOG_INFO, "reverse", "connecting");
        rex_log_str(&line, "broker", core->config.reverse_broker_host);
        rex_log_uint(&line, "port", core->config.reverse_broker_port);
        rex_log_str(&line, "target", core->config.target);
        rex_log_flush(core->port, &line);
    }
    result = rex_net_connect(
        core->config.reverse_broker_host,
        core->config.reverse_broker_port,
        5000U,
        &state.net,
        err
    );
    if (result != REX_OK) {
        rex_log_line line;
        rex_log_begin(&line, REX_LOG_ERROR, "reverse", "connect failed");
        rex_log_str(&line, "broker", core->config.reverse_broker_host);
        rex_log_uint(&line, "port", core->config.reverse_broker_port);
        rex_log_result(&line, result);
        rex_log_str(&line, "message", err->message);
        rex_log_flush(core->port, &line);
        core->stop_reason = "error";
        goto done;
    }
    {
        rex_log_line line;
        rex_log_begin(&line, REX_LOG_INFO, "reverse", "connected");
        rex_log_flush(core->port, &line);
    }
    result = send_registration(core, &state, err);
    if (result != REX_OK) {
        rex_log_line line;
        rex_log_begin(&line, REX_LOG_ERROR, "reverse", "registration send failed");
        rex_log_result(&line, result);
        rex_log_str(&line, "message", err->message);
        rex_log_flush(core->port, &line);
        core->stop_reason = "error";
        goto done;
    }
    result = recv_registration_ack(&state, err);
    if (result != REX_OK) {
        rex_log_line line;
        rex_log_begin(&line, REX_LOG_ERROR, "reverse", "registration rejected");
        rex_log_result(&line, result);
        rex_log_str(&line, "message", err->message);
        rex_log_flush(core->port, &line);
        core->stop_reason = "error";
        goto done;
    }
    {
        rex_log_line line;
        rex_log_begin(&line, REX_LOG_INFO, "reverse", "registered");
        rex_log_str(&line, "target", core->config.target);
        rex_log_str(&line, "instance", state.instance);
        rex_log_flush(core->port, &line);
    }
    state.handshake_deadline_ms = rex_port_now_ms(core->port)
        + REVERSE_HANDSHAKE_TIMEOUT_MS;
    result = rex_net_set_nonblocking(state.net, err);
    if (result != REX_OK)
        goto done;
    state.mux = rex_yamux_create(REX_YAMUX_MODE_SERVER, NULL, err);
    if (state.mux == NULL) {
        result = REX_ERR_NOMEM;
        goto done;
    }

    running = REX_TRUE;
    while (running) {
        rex_bool got_input = REX_FALSE;
        rex_bool peer_closed = REX_FALSE;
        rex_bool made_progress = REX_FALSE;
        unsigned processed = 0U;
        rex_event event;

        if (core->stopping || rex_port_stop_requested(core->port)) {
            core->stop_reason = "signal";
            {
                rex_log_line line;
                rex_log_begin(&line, REX_LOG_INFO, "reverse", "stop requested");
                rex_log_str(&line, "reason", "signal");
                rex_log_flush(core->port, &line);
            }
            break;
        }
        result = process_port_events(core, &state, err);
        if (result != REX_OK)
            break;
        result = expire_timers(&state, rex_port_now_ms(core->port), err);
        if (result != REX_OK)
            break;
        result = flush_sessions(&state, &made_progress, err);
        if (result != REX_OK)
            break;
        result = pump_transport(&state, err);
        if (result != REX_OK)
            break;
        result = process_yamux_events(core, &state, &processed, err);
        if (result != REX_OK)
            break;
        if (processed == REVERSE_EVENT_BUDGET)
            continue;
        result = poll_net(&state, &got_input, &peer_closed, err);
        if (result != REX_OK)
            break;
        if (peer_closed) {
            core->stop_reason = "peer_closed";
            {
                rex_log_line line;
                rex_log_begin(&line, REX_LOG_INFO, "reverse", "peer closed");
                rex_log_flush(core->port, &line);
            }
            result = REX_OK;
            break;
        }
        if (got_input)
            continue;
        result = pump_transport(&state, err);
        if (result != REX_OK)
            break;
        if (made_progress)
            continue;
        memset(&event, 0, sizeof(event));
        if (rex_port_wait_event(core->port, &event, wait_timeout_ms(&state))) {
            result = handle_port_event(core, &state, &event, err);
            if (result != REX_OK)
                break;
            continue;
        }
    }

    if (result != REX_OK && core->stop_reason[0] == 'n') {
        rex_log_line line;
        core->stop_reason = "error";
        rex_log_begin(&line, REX_LOG_ERROR, "reverse", "loop failed");
        rex_log_result(&line, result);
        rex_log_str(&line, "message", (err != NULL) ? err->message : "");
        rex_log_flush(core->port, &line);
    }
    if (core->stop_reason[0] == 'n')
        core->stop_reason = "shutdown";

done:
    shutdown_sessions(&state);
    drain_transport(&state, 200U);
    if (state.mux != NULL)
        rex_yamux_destroy(state.mux);
    if (state.net != NULL)
        rex_net_close(state.net);
    rex_arena_reset(&state.arena);
    rex_buf_free(&state.control_input);
    rex_buf_free(&state.tx);
    for (index = 0U; index < REVERSE_MAX_STREAMS; ++index)
        rex_buf_free(&state.streams[index].input);
    return result;
}
