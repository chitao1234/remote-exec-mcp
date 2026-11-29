#include "rex/rex_reverse.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(REX_PLATFORM_POSIX)
#include <unistd.h>
#endif

#include "rex/rex_block.h"
#include "rex/rex_build_version.h"
#include "rex/rex_envelope.h"
#include "rex/rex_net.h"
#include "rex/rex_port.h"
#include "rex/rex_yamux.h"
#include "rex/rex_transfer.h"
#include "rex/generated/contract.h"
#include "rex/generated/messages.h"
#include "rex/generated/wire_types.h"

typedef enum {
    REVERSE_WAIT_HELLO = 0,
    REVERSE_WAIT_ACTIVATE,
    REVERSE_DONE
} reverse_link_phase;

typedef enum {
    REVERSE_STREAM_UNKNOWN = 1,
    REVERSE_STREAM_EXEC,
    REVERSE_STREAM_REQUEST,
    REVERSE_STREAM_RELEASE_WAIT,
    REVERSE_STREAM_INPUT,
    REVERSE_STREAM_TRANSFER,
    REVERSE_STREAM_REPLY
} reverse_stream_role;

#define REVERSE_MAX_STREAMS 32
#define REVERSE_MAX_TRANSFERS 4U
#define REVERSE_TRANSFER_FLUSH_BYTES (256U * 1024U)
#define REVERSE_TRANSFER_FRAMES_PER_TURN 4U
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
#define REVERSE_OUTPUT_QUANTUM (64U * 1024U)
#define REVERSE_HANDSHAKE_TIMEOUT_MS 10000U
#define REVERSE_CONNECT_TIMEOUT_MS 5000U
#define REVERSE_REGISTRATION_TIMEOUT_MS 5000U
#define REVERSE_RECONNECT_MIN_MS 250U
#define REVERSE_RECONNECT_MAX_MS 10000U
/* Root exit can leave descendants writing to the pipe; drain them for a
   bounded window before selecting the finite tail. */
#define REVERSE_OUTPUT_DRAIN_MS 3000U

typedef struct exec_session exec_session;

typedef enum {
    EXEC_SOURCE_RUNNING = 0,
    EXEC_SOURCE_STOPPING,
    EXEC_SOURCE_EXITED,
    EXEC_SOURCE_TERMINAL
} exec_source_phase;

typedef enum {
    EXEC_RETIRE_NONE = 0,
    EXEC_RETIRE_ABANDONING,
    EXEC_RETIRE_ABANDONED
} exec_retirement_phase;

typedef enum {
    EXEC_OUTPUT_OPEN = 0,
    EXEC_OUTPUT_EOF,
    EXEC_OUTPUT_FAILED
} exec_output_end;

typedef enum {
    EXEC_DISPOSE_TERMINATE = 0,
    EXEC_DISPOSE_RETIRED
} exec_disposition;

/* Delivery belongs to the current attachment; retained source facts survive
   detach. The cursor also controls capture backpressure while disconnected. */
typedef struct {
    rex_u32 stream_id;
    int opened;
    int takeover;
    int replay_sent;
    int terminal_sent;
    rex_u64 sent_offset;
} exec_attachment;

typedef struct {
    int code;
    int signal;
} exec_process_exit;

typedef struct {
    char *data;
    rex_size capacity;
    rex_size start;
    rex_size used;
    rex_u64 earliest_offset;
    rex_u64 drain_deadline_ms;
    int paused;
} exec_output;

typedef struct {
    exec_retirement_phase phase;
    rex_u64 deadline_ms;
} exec_retire;

typedef struct {
    rex_u32 id;
    reverse_stream_role role;
    rex_buf input;
    rex_u64 content_bytes;
    rex_u64 received;
    char interrupt_data[8];
    rex_size interrupt_len;
    int input_rejected;
    rex_u64 deadline_ms;
    exec_session *session;
    rex_transfer *transfer;
} exec_stream;

struct exec_session {
    struct exec_session *next;
    exec_attachment attachment;
    rex_u64 token;
    rex_proc *proc;
    rex_u64 offset;
    rex_u64 started_ms;
    rex_u64 detached_since_ms;
    char owner_broker_id[64];
    char id[32];
    exec_output output;
    exec_output_end output_end;
    exec_source_phase source_phase;
    rex_wire_SourceTerminal terminal;
    exec_retire retire;
    exec_process_exit exit;
};

static int session_output_closed(const exec_session *session)
{
    return session->source_phase == EXEC_SOURCE_TERMINAL
        || session->retire.phase != EXEC_RETIRE_NONE;
}

static int session_has_terminal(const exec_session *session)
{
    return session->source_phase == EXEC_SOURCE_TERMINAL;
}

static int session_retiring(const exec_session *session)
{
    return session->retire.phase == EXEC_RETIRE_ABANDONING;
}

static int session_orphaned(const exec_session *session)
{
    return session->retire.phase == EXEC_RETIRE_ABANDONED;
}

static void reset_session_attachment(exec_session *session, rex_u32 stream_id)
{
    session->attachment.stream_id = stream_id;
    session->attachment.opened = 0;
    session->attachment.takeover = 0;
    session->attachment.replay_sent = 0;
    session->attachment.terminal_sent = 0;
    /* Keep the cursor on detach: capture still applies backpressure against
       the last delivered offset until Resume chooses a new cursor. */
}

typedef struct link_state link_state;

typedef struct {
    exec_session *sessions;
    exec_session *flush_cursor;
    unsigned max_open_sessions;
    link_state *active_link;
    link_state *candidate_link;
} broker_state;

struct link_state {
    rex_net *net;
    rex_yamux *mux;
    rex_u32 control_id;
    reverse_link_phase state;
    rex_buf control_input;
    rex_buf control_reply;
    rex_message_kind control_reply_kind;
    rex_arena arena;
    char connection[17];
    char observed_connection[17];
    char broker_id[64];
    rex_buf tx;
    rex_size tx_offset;
    rex_u64 handshake_deadline_ms;
    exec_stream streams[REVERSE_MAX_STREAMS];
    struct {
        rex_transfer *transfer;
        rex_u32 stream_id;
    } transfers[REVERSE_MAX_TRANSFERS];
    unsigned transfer_count;
};

static const char *active_connection_id(const broker_state *broker)
{
    return (broker->active_link != NULL)
        ? broker->active_link->connection
        : "";
}

typedef struct {
    rex_core *core;
    char instance[17];
    char hostname[64];
    rex_wire_InstanceId instance_id;
    unsigned long session_counter;
    char *send_buffer;
    rex_size send_capacity;
    broker_state broker;
} daemon_state;

typedef struct {
    daemon_state *daemon;
    broker_state *broker;
    link_state *link;
} reverse_context;

static void log_session_event(
    reverse_context *state,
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
    rex_log_uint(&line, "stream", session->attachment.stream_id);
    rex_log_flush(state->daemon->core->port, &line);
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
#if defined(REX_PLATFORM_OS2)
    return "i386";
#else
    return (sizeof(void *) == 8U) ? "x86_64" : "i386";
#endif
}

static const char *host_platform(void)
{
#if defined(REX_PLATFORM_OS2)
    return "os2";
#elif defined(REX_PLATFORM_LINUX)
    return "linux";
#elif defined(REX_PLATFORM_MACOS)
    return "macos";
#elif defined(REX_PLATFORM_FREEBSD)
    return "freebsd";
#else
    return "posix";
#endif
}

static void fill_hostname(daemon_state *daemon)
{
#if defined(REX_PLATFORM_OS2)
    const char *name = getenv("HOSTNAME");
    if (name != NULL && name[0] != '\0')
        snprintf(daemon->hostname, sizeof(daemon->hostname), "%s", name);
    else
        snprintf(daemon->hostname, sizeof(daemon->hostname), "os2");
#else
    if (gethostname(daemon->hostname, sizeof(daemon->hostname) - 1U) != 0)
        daemon->hostname[0] = '\0';
    daemon->hostname[sizeof(daemon->hostname) - 1U] = '\0';
    if (daemon->hostname[0] == '\0')
        snprintf(daemon->hostname, sizeof(daemon->hostname), "%s", host_platform());
#endif
}

static void make_instance(daemon_state *daemon)
{
    static unsigned long counter;
    unsigned long seed;
    unsigned index;

    ++counter;
    seed = (unsigned long)rex_port_now_ms(daemon->core->port) + counter;
    snprintf(daemon->instance, sizeof(daemon->instance), "c89-inst-%07lu", seed % 10000000UL);
    for (index = 0U; index < 16U; ++index)
        daemon->instance_id.value[index] = (rex_u8)daemon->instance[index];
}

static void make_connection(daemon_state *daemon, link_state *link)
{
    static unsigned long counter;
    unsigned long seed;

    ++counter;
    seed = (unsigned long)rex_port_now_ms(daemon->core->port) + counter;
    snprintf(
        link->connection,
        sizeof(link->connection),
        "c89-conn-%07lu",
        (seed ^ 0x5A5AUL) % 10000000UL
    );
}

static exec_stream *find_stream(reverse_context *state, rex_u32 id)
{
    unsigned index;

    for (index = 0U; index < REVERSE_MAX_STREAMS; ++index) {
        if (state->link->streams[index].id == id && id != 0U)
            return &state->link->streams[index];
    }
    return NULL;
}

static exec_stream *open_stream(reverse_context *state, rex_u32 id)
{
    unsigned index;

    for (index = 0U; index < REVERSE_MAX_STREAMS; ++index) {
        exec_stream *stream = &state->link->streams[index];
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
    stream->content_bytes = 0U;
    stream->received = 0U;
    stream->interrupt_len = 0U;
    stream->input_rejected = 0;
    stream->deadline_ms = 0U;
    stream->session = NULL;
    stream->transfer = NULL;
}

static exec_session *find_session_by_token(reverse_context *state, rex_u64 token)
{
    exec_session *session;

    for (session = state->broker->sessions; session != NULL; session = session->next) {
        if (session->token == token && token != 0U)
            return session;
    }
    return NULL;
}

static exec_session *find_session_by_id(reverse_context *state, rex_str id)
{
    exec_session *session;

    for (session = state->broker->sessions; session != NULL; session = session->next) {
        if (str_equal(id, session->id))
            return session;
    }
    return NULL;
}

static int broker_allowed(const rex_config *config, rex_str broker_id)
{
    const char *list = config->allowed_brokers;

    if (config->expected_broker_id[0] != '\0'
        && !str_equal(broker_id, config->expected_broker_id))
        return 0;
    if (list[0] == '\0')
        return 1;
    while (*list != '\0') {
        const char *end;
        rex_size length;

        while (*list == ' ' || *list == '\t' || *list == ',')
            ++list;
        end = list;
        while (*end != '\0' && *end != ',')
            ++end;
        while (end > list && (end[-1] == ' ' || end[-1] == '\t'))
            --end;
        length = (rex_size)(end - list);
        if (length == broker_id.len && (length == 0U || memcmp(list, broker_id.data, length) == 0))
            return 1;
        list = end;
        while (*list == ' ' || *list == '\t')
            ++list;
        if (*list == ',')
            ++list;
    }
    return 0;
}

static int session_owned_by_link(const reverse_context *state, const exec_session *session)
{
    return strcmp(session->owner_broker_id, state->link->broker_id) == 0;
}

static exec_session *find_owned_session(reverse_context *state, rex_str id)
{
    exec_session *session = find_session_by_id(state, id);

    return (session != NULL && session_owned_by_link(state, session)) ? session : NULL;
}

static unsigned session_count(reverse_context *state)
{
    unsigned count = 0U;
    exec_session *session;

    for (session = state->broker->sessions; session != NULL; session = session->next)
        ++count;
    return count;
}

static void release_output(exec_session *session)
{
    free(session->output.data);
    session->output.data = NULL;
    session->output.capacity = 0U;
    session->output.start = 0U;
    session->output.used = 0U;
    session->output.earliest_offset = 0U;
    session->attachment.sent_offset = 0U;
}

static void remove_session(
    reverse_context *state,
    exec_session *session,
    exec_disposition disposition
)
{
    exec_session **link = &state->broker->sessions;
    unsigned index;

    while (*link != NULL) {
        if (*link == session) {
            *link = session->next;
            break;
        }
        link = &(*link)->next;
    }
    for (index = 0U; index < REVERSE_MAX_STREAMS; ++index) {
        exec_stream *stream = &state->link->streams[index];
        if (stream->id != 0U && stream->session == session) {
            if (state->link->mux != NULL)
                rex_yamux_reset_stream(state->link->mux, stream->id, NULL);
            clear_stream(stream);
        }
    }
    if (state->broker->flush_cursor == session)
        state->broker->flush_cursor = session->next;
    log_session_event(state, REX_LOG_DEBUG, "session removed", session);
    release_output(session);
    if (session->proc != NULL) {
        if (disposition == EXEC_DISPOSE_TERMINATE)
            rex_proc_release(session->proc);
        else
            rex_proc_release_retired(session->proc);
    }
    free(session);
}

static void abandon_session(reverse_context *state, exec_session *session)
{
    /* Losing an attachment must not replace accepted retirement work or its
       deadline; release waiters still depend on that cleanup completing. */
    if (session == NULL || session_retiring(session))
        return;
    if (session->proc != NULL) {
        rex_proc_kill(session->proc);
        rex_proc_release(session->proc);
        session->proc = NULL;
    }
    log_session_event(state, REX_LOG_DEBUG, "session abandoned", session);
    session->retire.phase = EXEC_RETIRE_ABANDONED;
    session->output.drain_deadline_ms = 0U;
    session->output.paused = 0;
    release_output(session);
}

static rex_size output_high_water(const exec_session *session)
{
    rex_size high = session->output.capacity / 2U;

    if (high == 0U)
        high = 1U;
    return high;
}

static rex_size output_low_water(const exec_session *session)
{
    rex_size low = session->output.capacity / 4U;

    if (low == 0U)
        low = 1U;
    return low;
}

static void update_backpressure(reverse_context *state, exec_session *session)
{
    rex_size high;
    rex_size low;
    rex_u64 queued;

    REX_UNUSED(state);
    if (session->proc == NULL || session->retire.phase != EXEC_RETIRE_NONE)
        return;
    high = output_high_water(session);
    low = output_low_water(session);
    queued = session->offset - session->attachment.sent_offset;
    if (!session->output.paused && queued >= (rex_u64)high) {
        session->output.paused = 1;
        rex_proc_set_output_paused(session->proc, REX_TRUE);
    } else if (session->output.paused && queued <= (rex_u64)low) {
        session->output.paused = 0;
        rex_proc_set_output_paused(session->proc, REX_FALSE);
    }
}

static void replay_append(exec_session *session, const rex_u8 *data, rex_size len)
{
    exec_output *output = &session->output;
    rex_size original = len;
    rex_size drop;
    rex_size write;
    rex_size first;

    if (output->data == NULL || output->capacity == 0U || data == NULL || len == 0U)
        return;
    if (len > output->capacity) {
        data += len - output->capacity;
        len = output->capacity;
        output->start = 0U;
        output->used = 0U;
        output->earliest_offset =
            session->offset + (rex_u64)(original - output->capacity);
    } else if (output->used + len > output->capacity) {
        drop = output->used + len - output->capacity;
        output->start = (output->start + drop) % output->capacity;
        output->used -= drop;
        output->earliest_offset += (rex_u64)drop;
    }
    write = (output->start + output->used) % output->capacity;
    first = output->capacity - write;
    if (first > len)
        first = len;
    memcpy(output->data + write, data, first);
    if (len > first)
        memcpy(output->data, data + first, len - first);
    output->used += len;
    session->offset += (rex_u64)original;
}

static rex_size replay_read(
    const exec_session *session,
    rex_u64 from_offset,
    char *out,
    rex_size len
)
{
    const exec_output *output = &session->output;
    rex_size physical;
    rex_size first;
    rex_size available;

    if (output->data == NULL || output->capacity == 0U
        || from_offset < output->earliest_offset
        || from_offset >= session->offset)
        return 0U;
    available = (rex_size)(session->offset - from_offset);
    if (available < len)
        len = available;
    if (len == 0U)
        return 0U;
    physical = (output->start + (rex_size)(from_offset - output->earliest_offset))
        % output->capacity;
    first = output->capacity - physical;
    if (first > len)
        first = len;
    memcpy(out, output->data + physical, first);
    if (len > first)
        memcpy(out + first, output->data, len - first);
    return len;
}

static rex_bool evict_abandoned(reverse_context *state)
{
    exec_session *session;

    for (session = state->broker->sessions; session != NULL; session = session->next) {
        if (session_orphaned(session)) {
            remove_session(state, session, EXEC_DISPOSE_TERMINATE);
            return REX_TRUE;
        }
    }
    return REX_FALSE;
}

static exec_session *create_session(
    rex_core *core,
    reverse_context *state,
    rex_u32 stream_id,
    rex_error *err
)
{
    exec_session *session;
    rex_u64 now;
    unsigned long counter;

    while (session_count(state) >= state->broker->max_open_sessions) {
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
    session->output.capacity = core->config.replay_window_bytes;
    session->output.data = (char *)malloc(session->output.capacity);
    if (session->output.data == NULL) {
        free(session);
        rex_error_set(err, REX_ERR_NOMEM, "exec replay allocation failed");
        return NULL;
    }
    counter = ++state->daemon->session_counter;
    now = rex_port_now_ms(core->port);
    session->attachment.stream_id = stream_id;
    session->token = now * 1000U + (counter % 1000U);
    if (session->token == 0U)
        session->token = 1U;
    session->started_ms = now;
    session->source_phase = EXEC_SOURCE_RUNNING;
    session->retire.phase = EXEC_RETIRE_NONE;
    snprintf(
        session->id,
        sizeof(session->id),
        "c89s%07lu%08lu",
        (unsigned long)(now % 10000000U),
        counter
    );
    session->next = state->broker->sessions;
    state->broker->sessions = session;
    log_session_event(state, REX_LOG_DEBUG, "session created", session);
    return session;
}

static rex_result write_envelope_stream(
    reverse_context *state,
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
            state->link->mux,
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
    reverse_context *state,
    rex_u32 stream_id,
    rex_message_kind kind,
    rex_buf *body,
    rex_error *err
)
{
    return write_envelope_stream(state, stream_id, kind, body, err);
}

/* A reply owns its encoded bytes until mux accepts them. Requests have
   already executed; retry delivery, never the operation that produced it. */
static rex_result flush_reply(reverse_context *state, exec_stream *stream, rex_error *err)
{
    rex_size accepted = 0U;
    rex_result result;

    if (!rex_yamux_has_stream(state->link->mux, stream->id)) {
        clear_stream(stream);
        return REX_OK;
    }
    result = rex_yamux_write_stream(state->link->mux, stream->id,
        stream->input.data, stream->input.len, &accepted, err);
    if (result == REX_ERR_AGAIN)
        return REX_OK;
    if (result != REX_OK)
        return result;
    if (accepted != stream->input.len) {
        rex_error_set(err, REX_ERR_IO, "yamux accepted a partial reply");
        return REX_ERR_IO;
    }
    result = rex_yamux_finish_stream(state->link->mux, stream->id, err);
    clear_stream(stream);
    return result;
}

static rex_result finish_reply_body(
    reverse_context *state,
    exec_stream *stream,
    rex_message_kind kind,
    const rex_buf *body,
    rex_error *err
)
{
    rex_buf envelope;
    rex_result result;

    rex_buf_init(&envelope);
    result = rex_envelope_encode(&envelope, kind, view_of(body->data, body->len), err);
    if (result != REX_OK) {
        rex_buf_free(&envelope);
        return result;
    }
    /* The handler has finished reading the request. Reuse its buffer slot
       for the reply; process_stream_input must not consume it as input. */
    rex_buf_free(&stream->input);
    stream->input = envelope;
    stream->role = REVERSE_STREAM_REPLY;
    stream->session = NULL;
    stream->deadline_ms = rex_port_now_ms(state->daemon->core->port)
        + state->daemon->core->config.request_timeout_ms;
    return flush_reply(state, stream, err);
}

static rex_result flush_replies(reverse_context *state, rex_error *err)
{
    unsigned index;

    for (index = 0U; index < REVERSE_MAX_STREAMS; ++index) {
        exec_stream *stream = &state->link->streams[index];
        if (stream->id != 0U && stream->role == REVERSE_STREAM_REPLY) {
            rex_result result = flush_reply(state, stream, err);
            if (result != REX_OK)
                return result;
        }
    }
    return REX_OK;
}

static rex_result finish_stream_error(
    reverse_context *state,
    exec_stream *stream,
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
        result = finish_reply_body(state, stream, REX_MSG_ERROR, &body, err);
    rex_buf_free(&body);
    return result;
}


static rex_result transfer_send_link(
    void *ctx,
    rex_u32 stream_id,
    rex_message_kind kind,
    const void *data,
    rex_size len,
    rex_error *err
)
{
    link_state *link = (link_state *)ctx;
    rex_buf envelope;
    rex_size expected;
    rex_size accepted = 0U;
    rex_result result;

    if (link == NULL || link->mux == NULL) {
        rex_error_set(err, REX_ERR_CLOSED, "transfer link is closed");
        return REX_ERR_CLOSED;
    }
    rex_buf_init(&envelope);
    result = rex_envelope_encode(&envelope, kind, view_of(data, len), err);
    expected = envelope.len;
    if (result == REX_OK) {
        result = rex_yamux_write_stream(
            link->mux,
            stream_id,
            envelope.data,
            envelope.len,
            &accepted,
            err
        );
        if (result == REX_OK && accepted != expected) {
            rex_error_set(err, REX_ERR_IO, "yamux accepted a partial transfer message");
            result = REX_ERR_IO;
        }
    }
    rex_buf_free(&envelope);
    return result;
}

static rex_u32 transfer_window_link(void *ctx, rex_u32 stream_id)
{
    link_state *link = (link_state *)ctx;

    if (link == NULL || link->mux == NULL)
        return 0U;
    return rex_yamux_send_window(link->mux, stream_id);
}

static rex_result transfer_consume_link(
    void *ctx,
    rex_u32 stream_id,
    rex_size len,
    rex_error *err
)
{
    link_state *link = (link_state *)ctx;
    rex_result result;

    if (link == NULL || link->mux == NULL)
        return REX_OK;
    result = rex_yamux_consume_stream(link->mux, stream_id, len, err);
    if (result == REX_ERR_INVALID)
        return REX_OK;
    return result;
}

static exec_stream *link_find_stream(link_state *link, rex_u32 stream_id)
{
    unsigned index;

    if (link == NULL || stream_id == 0U)
        return NULL;
    for (index = 0U; index < REVERSE_MAX_STREAMS; ++index) {
        if (link->streams[index].id == stream_id)
            return &link->streams[index];
    }
    return NULL;
}

static void transfer_abort_slots(link_state *link)
{
    unsigned index;

    if (link == NULL)
        return;
    for (index = 0U; index < REVERSE_MAX_TRANSFERS; ++index) {
        if (link->transfers[index].transfer != NULL) {
            rex_transfer_abort(link->transfers[index].transfer);
            rex_transfer_free(link->transfers[index].transfer);
        }
        link->transfers[index].transfer = NULL;
        link->transfers[index].stream_id = 0U;
    }
    link->transfer_count = 0U;
}

static rex_result transfer_finish_slot(
    reverse_context *state,
    unsigned slot,
    int finish_stream,
    rex_error *err
)
{
    link_state *link = state->link;
    rex_transfer *transfer = link->transfers[slot].transfer;
    rex_u32 stream_id = link->transfers[slot].stream_id;
    rex_result result = REX_OK;

    if (transfer == NULL)
        return REX_OK;
    if (finish_stream && link->mux != NULL && stream_id != 0U)
        result = rex_yamux_finish_stream(link->mux, stream_id, err);
    {
        exec_stream *stream = link_find_stream(link, stream_id);

        if (stream != NULL)
            clear_stream(stream);
    }
    rex_transfer_free(transfer);
    link->transfers[slot].transfer = NULL;
    link->transfers[slot].stream_id = 0U;
    if (link->transfer_count > 0U)
        --link->transfer_count;
    return result;
}

static void transfer_abort_by_pointer(reverse_context *state, rex_transfer *transfer)
{
    link_state *link = state->link;
    unsigned index;

    if (transfer == NULL)
        return;
    for (index = 0U; index < REVERSE_MAX_TRANSFERS; ++index) {
        if (link->transfers[index].transfer == transfer) {
            (void)transfer_finish_slot(state, index, 0, NULL);
            return;
        }
    }
    rex_transfer_abort(transfer);
    rex_transfer_free(transfer);
}

static rex_result transfer_stream_failed(
    reverse_context *state,
    rex_u32 stream_id,
    rex_transfer *transfer,
    rex_error *err
)
{
    rex_log_line line;
    rex_result result;

    rex_log_begin(&line, REX_LOG_WARN, "transfer", "stream failed");
    rex_log_uint(&line, "stream", stream_id);
    rex_log_str(&line, "message", err != NULL ? err->message : "");
    rex_log_flush(state->daemon->core->port, &line);
    /* An operation/encoding/send failure ends this transfer. If even RST
       cannot be queued, leave connection teardown to the link owner. */
    result = rex_yamux_reset_stream(state->link->mux, stream_id, err);
    transfer_abort_by_pointer(state, transfer);
    return result;
}

static rex_result flush_transfers(
    reverse_context *state,
    rex_bool *made_progress,
    rex_error *err
)
{
    link_state *link = state->link;
    unsigned index;
    rex_u64 now = rex_port_now_ms(state->daemon->core->port);

    *made_progress = REX_FALSE;
    if (link == NULL)
        return REX_OK;
    for (index = 0U; index < REVERSE_MAX_TRANSFERS; ++index) {
        rex_transfer *transfer = link->transfers[index].transfer;
        rex_result result;

        if (transfer == NULL)
            continue;
        /* Input removes a reset mux stream before its RESET event is
           dispatched. Do not send pending transfer frames in that gap. */
        if (!rex_yamux_has_stream(link->mux, link->transfers[index].stream_id)) {
            (void)transfer_finish_slot(state, index, 0, NULL);
            *made_progress = REX_TRUE;
            continue;
        }
        {
            exec_stream *stream = link_find_stream(
                link,
                link->transfers[index].stream_id
            );

            if (stream != NULL && stream->input.len != 0U) {
                rex_size before = stream->input.len;

                result = rex_transfer_process(
                    transfer,
                    &stream->input,
                    REVERSE_TRANSFER_FRAMES_PER_TURN,
                    now,
                    err
                );
                if (result != REX_OK) {
                    result = transfer_stream_failed(state,
                        link->transfers[index].stream_id, transfer, err);
                    if (result != REX_OK)
                        return result;
                    *made_progress = REX_TRUE;
                    continue;
                }
                if (stream->input.len < before)
                    *made_progress = REX_TRUE;
            }
        }
        result = rex_transfer_flush(
            transfer,
            REVERSE_TRANSFER_FLUSH_BYTES,
            now,
            err
        );
        if (result != REX_OK) {
            result = transfer_stream_failed(state,
                link->transfers[index].stream_id, transfer, err);
            if (result != REX_OK)
                return result;
            *made_progress = REX_TRUE;
            continue;
        }
        if (rex_transfer_finished(transfer)) {
            result = transfer_finish_slot(state, index, 1, err);
            if (result != REX_OK)
                return result;
            *made_progress = REX_TRUE;
        }
    }
    return REX_OK;
}

static rex_result handle_transfer_open(
    rex_core *core,
    reverse_context *state,
    exec_stream *stream,
    rex_view body,
    int importing,
    rex_error *err
)
{
    rex_transfer_limits limits;
    rex_transfer_io io;
    rex_transfer *transfer = NULL;
    rex_result result;
    unsigned slot;
    unsigned index;

    if (state->link->transfer_count >= REVERSE_MAX_TRANSFERS)
        return finish_stream_error(
            state,
            stream,
            "unavailable",
            "busy",
            "transfer capacity reached",
            err
        );
    limits.max_archive_bytes = core->config.transfer_max_archive_bytes;
    limits.max_entry_bytes = core->config.transfer_max_entry_bytes;
    limits.max_entries = core->config.transfer_max_entries;
    limits.max_path_bytes = core->config.transfer_max_path_bytes;
    limits.max_envelope_bytes = core->config.max_envelope_bytes;
    limits.request_timeout_ms = core->config.request_timeout_ms;
    io.ctx = state->link;
    io.send = transfer_send_link;
    io.window = transfer_window_link;
    io.consume = transfer_consume_link;
    rex_arena_reset(&state->link->arena);
    if (importing) {
        rex_wire_ImportOpen open;

        memset(&open, 0, sizeof(open));
        result = rex_wire_ImportOpen_decode(
            body,
            &open,
            &state->link->arena,
            0U,
            err
        );
        if (result == REX_OK)
            result = rex_transfer_import_open(
                &transfer,
                &io,
                stream->id,
                core->config.daemon_id,
                state->daemon->instance,
                &open,
                &limits,
                err
            );
    } else {
        rex_wire_ExportOpen open;

        memset(&open, 0, sizeof(open));
        result = rex_wire_ExportOpen_decode(
            body,
            &open,
            &state->link->arena,
            0U,
            err
        );
        if (result == REX_OK)
            result = rex_transfer_export_open(
                &transfer,
                &io,
                stream->id,
                core->config.daemon_id,
                state->daemon->instance,
                &open,
                &limits,
                err
            );
    }
    rex_arena_reset(&state->link->arena);
    if (result != REX_OK || transfer == NULL) {
        if (transfer != NULL)
            rex_transfer_free(transfer);
        if (result == REX_ERR_INVALID) {
            return finish_stream_error(
                state,
                stream,
                "invalid_input",
                "bad_request",
                "invalid transfer open",
                err
            );
        }
        if (result == REX_OK) {
            result = REX_ERR_INTERNAL;
            rex_error_set(err, result, "transfer open returned no state");
        } else if (err == NULL || err->message[0] == '\0') {
            rex_error_set(err, result, "transfer initialization failed");
        }
        return finish_stream_error(
            state,
            stream,
            "internal",
            "internal_error",
            (err != NULL && err->message[0] != '\0')
                ? err->message
                : "transfer initialization failed",
            err
        );
    }
    for (slot = 0U; slot < REVERSE_MAX_TRANSFERS; ++slot) {
        if (state->link->transfers[slot].transfer == NULL)
            break;
    }
    if (slot == REVERSE_MAX_TRANSFERS) {
        rex_transfer_free(transfer);
        return finish_stream_error(
            state,
            stream,
            "unavailable",
            "busy",
            "transfer capacity reached",
            err
        );
    }
    state->link->transfers[slot].transfer = transfer;
    state->link->transfers[slot].stream_id = stream->id;
    ++state->link->transfer_count;
    stream->role = REVERSE_STREAM_TRANSFER;
    stream->transfer = transfer;
    stream->deadline_ms = rex_port_now_ms(core->port)
        + core->config.request_timeout_ms;
    rex_transfer_touch(transfer, rex_port_now_ms(core->port));
    for (index = 0U; index < REVERSE_MAX_STREAMS; ++index) {
        if (state->link->streams[index].id == stream->id) {
            state->link->streams[index].transfer = transfer;
            break;
        }
    }
    return REX_OK;
}

static rex_result build_welcome(
    rex_core *core,
    reverse_context *state,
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
    welcome.instance_id = state->daemon->instance_id;
    welcome.connection_id = str_of(state->link->connection);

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
    welcome.metadata.daemon_instance_id.data = state->daemon->instance;
    welcome.metadata.daemon_instance_id.len = 16U;
    welcome.metadata.identity.daemon_version = str_of(REX_BUILD_VERSION);
    welcome.metadata.identity.hostname = str_of(state->daemon->hostname);
    welcome.metadata.identity.platform = str_of(host_platform());
    welcome.metadata.identity.arch = str_of(host_arch());
    welcome.metadata.capabilities.supports_exec = REX_TRUE;
    welcome.metadata.capabilities.supports_apply_patch = REX_FALSE;
    welcome.metadata.capabilities.supports_pty = REX_FALSE;
    welcome.metadata.capabilities.supports_port_forward = REX_FALSE;
    welcome.metadata.capabilities.supports_file_tools = REX_FALSE;
    welcome.metadata.capabilities.has_supports_transfer = REX_TRUE;
    welcome.metadata.capabilities.supports_transfer = REX_TRUE;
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
            REVERSE_REGISTRATION_TIMEOUT_MS,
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

static rex_result send_registration(rex_core *core, reverse_context *state, rex_error *err)
{
    rex_wire_ReverseRegistration registration;
    rex_buf tlv;
    rex_buf out;
    rex_u8 length[4];
    rex_u8 major[2];
    rex_result result;

    memset(&registration, 0, sizeof(registration));
    registration.target = str_of(core->config.target);
    registration.daemon_instance_id.data = state->daemon->instance;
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
        result = rex_net_send_all(state->link->net, out.data, out.len, err);
    rex_buf_free(&out);
    return result;
}

static rex_result recv_registration_ack(reverse_context *state, rex_error *err)
{
    rex_u8 preface[10];
    rex_u8 length_bytes[4];
    rex_u8 *payload;
    rex_u32 length;
    rex_u16 major;
    rex_wire_ReverseRegistrationAck ack;
    rex_result result;

    result = recv_exact(state->link->net, preface, sizeof(preface), err);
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
    result = recv_exact(state->link->net, length_bytes, sizeof(length_bytes), err);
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
    result = recv_exact(state->link->net, payload, (rex_size)length, err);
    if (result == REX_OK) {
        rex_arena_reset(&state->link->arena);
        memset(&ack, 0, sizeof(ack));
        result = rex_wire_ReverseRegistrationAck_decode(
            view_of(payload, (rex_size)length),
            &ack,
            &state->link->arena,
            0U,
            err
        );
        if (result == REX_OK && !ack.accepted) {
            rex_error_set(err, REX_ERR_INVALID, "reverse registration was rejected");
            result = REX_ERR_INVALID;
        }
        rex_arena_reset(&state->link->arena);
    }
    free(payload);
    return result;
}

static void link_teardown(link_state *link);
static void link_invalidate(link_state *link);
static void link_close(link_state *link);
static void detach_sessions(reverse_context *state, rex_u64 now);

static int link_is_candidate(const reverse_context *state)
{
    return state->daemon->core->config.connection_mode == REX_CONNECTION_DIRECT
        && state->broker->candidate_link == state->link;
}

static rex_result flush_control_reply(reverse_context *state, rex_error *err)
{
    link_state *link = state->link;
    link_state *previous = NULL;
    rex_result result;
    rex_size accepted = 0U;
    rex_message_kind kind = link->control_reply_kind;
    int direct = state->daemon->core->config.connection_mode == REX_CONNECTION_DIRECT;

    if (kind == 0)
        return REX_OK;
    /* A candidate may have waited while the old active connection changed. */
    if (kind == REX_MSG_ACTIVATED && direct) {
        if (state->broker->candidate_link != link
            || strcmp(link->observed_connection, active_connection_id(state->broker)) != 0) {
            rex_error_set(err, REX_ERR_INVALID, "candidate activation became stale");
            return REX_ERR_INVALID;
        }
        previous = state->broker->active_link;
    }
    result = rex_yamux_write_stream(link->mux, link->control_id,
        link->control_reply.data, link->control_reply.len, &accepted, err);
    if (result == REX_ERR_AGAIN)
        return REX_OK;
    if (result != REX_OK)
        return result;
    if (accepted != link->control_reply.len) {
        rex_error_set(err, REX_ERR_IO, "yamux accepted a partial control reply");
        return REX_ERR_IO;
    }
    rex_buf_free(&link->control_reply);
    link->control_reply_kind = 0;
    if (kind == REX_MSG_WELCOME) {
        link->state = REVERSE_WAIT_ACTIVATE;
    } else {
        /* Commit the handover exactly once, after accepting Activated. */
        if (previous != NULL && previous != link) {
            detach_sessions(state, rex_port_now_ms(state->daemon->core->port));
            state->broker->active_link = NULL;
            link_teardown(previous);
        }
        if (direct) {
            state->broker->active_link = link;
            state->broker->candidate_link = NULL;
        }
        link->state = REVERSE_DONE;
        {
            rex_log_line line;
            rex_log_begin(&line, REX_LOG_INFO, "reverse", "ready");
            rex_log_str(&line, "connection", link->connection);
            rex_log_flush(state->daemon->core->port, &line);
        }
    }
    return REX_OK;
}

static rex_result queue_control_reply(
    reverse_context *state,
    rex_message_kind kind,
    const rex_buf *body,
    rex_error *err
)
{
    rex_result result = rex_envelope_encode(&state->link->control_reply,
        kind, view_of(body->data, body->len), err);
    if (result != REX_OK)
        return result;
    state->link->control_reply_kind = kind;
    return flush_control_reply(state, err);
}

static rex_result handle_hello(
    rex_core *core,
    reverse_context *state,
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
    rex_arena_reset(&state->link->arena);
    memset(&hello, 0, sizeof(hello));
    result = rex_wire_Hello_decode(
        view_of(body.data + 10U, body.len - 10U),
        &hello,
        &state->link->arena,
        0U,
        err
    );
    if (result != REX_OK)
        return result;
    if (hello.min_minor > REX_PROTOCOL_MAX_MINOR) {
        rex_error_set(err, REX_ERR_INVALID, "no compatible protocol minor");
        return REX_ERR_INVALID;
    }
    if (hello.broker_id.len == 0U) {
        rex_error_set(err, REX_ERR_INVALID, "broker identity is empty");
        return REX_ERR_INVALID;
    }
    if (!broker_allowed(&core->config, hello.broker_id)) {
        rex_error_set(err, REX_ERR_INVALID, "broker identity is not allowed");
        return REX_ERR_INVALID;
    }
    if (hello.broker_id.len >= sizeof(state->link->broker_id)) {
        rex_error_set(err, REX_ERR_INVALID, "broker identity is too long");
        return REX_ERR_INVALID;
    }
    memcpy(state->link->broker_id, hello.broker_id.data, hello.broker_id.len);
    state->link->broker_id[hello.broker_id.len] = '\0';
    if (core->config.connection_mode == REX_CONNECTION_DIRECT) {
        snprintf(
            state->link->observed_connection,
            sizeof(state->link->observed_connection),
            "%s",
            active_connection_id(state->broker)
        );
    }
    result = build_welcome(core, state, &welcome, err);
    if (result == REX_OK) {
        result = queue_control_reply(state, REX_MSG_WELCOME, &welcome, err);
        rex_buf_free(&welcome);
    }
    rex_arena_reset(&state->link->arena);
    return result;
}

static rex_result handle_activate(
    rex_core *core,
    reverse_context *state,
    rex_view body,
    rex_error *err
)
{
    rex_wire_Activate activate;
    rex_wire_Activated activated;
    rex_buf reply;
    rex_result result;
    int direct = core->config.connection_mode == REX_CONNECTION_DIRECT;

    rex_arena_reset(&state->link->arena);
    memset(&activate, 0, sizeof(activate));
    result = rex_wire_Activate_decode(body, &activate, &state->link->arena, 0U, err);
    if (result != REX_OK)
        return result;
    if (!str_equal(activate.connection_id, state->link->connection)) {
        rex_error_set(err, REX_ERR_INVALID, "activation connection id mismatch");
        return REX_ERR_INVALID;
    }
    if (direct && state->broker->candidate_link != state->link) {
        rex_error_set(err, REX_ERR_INVALID, "activation is not for a candidate link");
        return REX_ERR_INVALID;
    }
    if (direct
        && strcmp(
            state->link->observed_connection,
            active_connection_id(state->broker)
        ) != 0) {
        rex_error_set(err, REX_ERR_INVALID, "candidate observed a stale active connection");
        return REX_ERR_INVALID;
    }
    memset(&activated, 0, sizeof(activated));
    activated.connection_id = str_of(state->link->connection);
    rex_buf_init(&reply);
    result = rex_wire_Activated_write(&reply, &activated, 0U, err);
    if (result == REX_OK)
        result = queue_control_reply(state, REX_MSG_ACTIVATED, &reply, err);
    rex_buf_free(&reply);
    rex_arena_reset(&state->link->arena);
    return result;
}

static rex_result process_control(
    rex_core *core,
    reverse_context *state,
    rex_error *err
)
{
    for (;;) {
        rex_message_kind kind;
        rex_view body;
        rex_size consumed;
        rex_envelope_status status;
        rex_result result;

        if (state->link->control_reply_kind != 0)
            return REX_OK;
        status = rex_envelope_decode_limited(
            view_of(state->link->control_input.data, state->link->control_input.len),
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
        if (kind == REX_MSG_HELLO && state->link->state == REVERSE_WAIT_HELLO) {
            result = handle_hello(core, state, body, err);
        } else if (kind == REX_MSG_ACTIVATE && state->link->state == REVERSE_WAIT_ACTIVATE) {
            result = handle_activate(core, state, body, err);
        } else if (kind == REX_MSG_ERROR) {
            rex_error_set(err, REX_ERR_INVALID, "peer rejected the handshake");
            result = REX_ERR_INVALID;
        } else {
            rex_error_set(err, REX_ERR_INVALID, "unexpected control message");
            result = REX_ERR_INVALID;
        }
        if (result != REX_OK)
            return result;
        rex_buf_consume(&state->link->control_input, consumed);
    }
}

static rex_result send_exec_opened(reverse_context *state, exec_session *session, rex_error *err)
{
    rex_wire_ExecControlResponse response;
    rex_buf body;
    rex_result result;

    memset(&response, 0, sizeof(response));
    response.daemon_session_id = str_of(session->id);
    response.daemon_instance_id.data = state->daemon->instance;
    response.daemon_instance_id.len = 16U;
    rex_buf_init(&body);
    result = rex_wire_ExecControlResponse_write(&body, &response, 0U, err);
    if (result == REX_OK)
        result = send_message(state, session->attachment.stream_id, REX_MSG_EXEC_OPENED, &body, err);
    rex_buf_free(&body);
    return result;
}

static rex_result send_exec_response(
    reverse_context *state,
    exec_stream *stream,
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
    response.daemon_instance_id.data = state->daemon->instance;
    response.daemon_instance_id.len = 16U;
    rex_buf_init(&body);
    result = rex_wire_ExecControlResponse_write(&body, &response, 0U, err);
    if (result == REX_OK)
        result = finish_reply_body(state, stream, REX_MSG_EXEC_WRITE_RESPONSE, &body, err);
    rex_buf_free(&body);
    return result;
}

static void fail_stream(reverse_context *state, exec_stream *stream)
{
    if (stream->id != 0U)
        rex_yamux_reset_stream(state->link->mux, stream->id, NULL);
    clear_stream(stream);
}

static rex_result handle_exec_open(
    rex_core *core,
    reverse_context *state,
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

    rex_arena_reset(&state->link->arena);
    memset(&open, 0, sizeof(open));
    result = rex_wire_ExecOpen_decode(body, &open, &state->link->arena, 0U, err);
    if (result != REX_OK) {
        rex_arena_reset(&state->link->arena);
        return finish_stream_error(
            state,
            stream,
            "invalid_input",
            "bad_request",
            "invalid ExecOpen body",
            err
        );
    }
    if (open.kind == REX_WIRE_EXEC_OPEN_KIND_RESUME) {
        rex_wire_ExecResume *attach = &open.value.as_resume;
        rex_u64 from_offset;
        exec_stream *previous;

        session = find_owned_session(state, attach->daemon_session_id);
        if (session == NULL || session_orphaned(session)) {
            rex_arena_reset(&state->link->arena);
            return finish_stream_error(
                state,
                stream,
                "not_found",
                "unknown_session",
                "Unknown daemon session",
                err
            );
        }
        if (session_retiring(session)) {
            rex_arena_reset(&state->link->arena);
            return finish_stream_error(
                state,
                stream,
                "conflict",
                "exec_session_closing",
                "exec session is closing",
                err
            );
        }
        previous = (session->attachment.stream_id != 0U
            && session->attachment.stream_id != stream->id)
            ? find_stream(state, session->attachment.stream_id)
            : NULL;
        if (previous != NULL) {
            rex_yamux_reset_stream(state->link->mux, previous->id, NULL);
            clear_stream(previous);
        }
        from_offset = attach->from_offset;
        if (from_offset > session->offset)
            from_offset = session->offset;
        rex_arena_reset(&state->link->arena);
        reset_session_attachment(session, stream->id);
        session->attachment.takeover = 1;
        session->detached_since_ms = 0U;
        session->attachment.sent_offset = from_offset;
        stream->role = REVERSE_STREAM_EXEC;
        stream->session = session;
        stream->deadline_ms = rex_port_now_ms(core->port) + core->config.request_timeout_ms;
        log_session_event(state, REX_LOG_DEBUG, "session resumed", session);
        return REX_OK;
    }
    if (open.kind != REX_WIRE_EXEC_OPEN_KIND_START) {
        rex_arena_reset(&state->link->arena);
        return finish_stream_error(
            state,
            stream,
            "invalid_input",
            "bad_request",
            "unknown exec open kind",
            err
        );
    }
    request = &open.value.as_start;
    if (request->tty) {
        rex_arena_reset(&state->link->arena);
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
        rex_arena_reset(&state->link->arena);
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
    rex_arena_reset(&state->link->arena);
    if (result != REX_OK) {
        int invalid = (result == REX_ERR_INVALID);
        int timed_out = (result == REX_ERR_TIMEOUT);
        remove_session(state, session, EXEC_DISPOSE_TERMINATE);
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
    snprintf(
        session->owner_broker_id,
        sizeof(session->owner_broker_id),
        "%s",
        state->link->broker_id
    );
    stream->deadline_ms = rex_port_now_ms(core->port) + core->config.request_timeout_ms;
    stream->role = REVERSE_STREAM_EXEC;
    stream->session = session;
    result = send_exec_opened(state, session, err);
    if (result == REX_ERR_AGAIN)
        return REX_OK;
    if (result != REX_OK) {
        remove_session(state, session, EXEC_DISPOSE_TERMINATE);
        fail_stream(state, stream);
        return result;
    }
    session->attachment.opened = 1;
    return REX_OK;
}

static rex_result send_exec_control_reply(
    reverse_context *state,
    exec_stream *stream,
    rex_message_kind kind,
    rex_error *err
)
{
    rex_buf reply;
    rex_result result;

    rex_buf_init(&reply);
    result = finish_reply_body(state, stream, kind, &reply, err);
    rex_buf_free(&reply);
    return result;
}

static rex_result finish_session_retire(
    reverse_context *state,
    exec_session *session,
    const char *reason,
    rex_error *err
)
{
    exec_stream *waiters[REVERSE_MAX_STREAMS];
    unsigned count = 0U;
    unsigned index;
    rex_result result = REX_OK;

    /* The link owns requests; the session owns accepted cleanup. Unlink its
       waiters before remove_session resets the remaining source streams.
       These fixed-table slots stay valid throughout this synchronous turn. */
    for (index = 0U; index < REVERSE_MAX_STREAMS; ++index) {
        exec_stream *stream = &state->link->streams[index];

        if (stream->id != 0U && stream->role == REVERSE_STREAM_RELEASE_WAIT
            && stream->session == session) {
            stream->session = NULL;
            waiters[count++] = stream;
        }
    }
    log_session_event(state, REX_LOG_DEBUG, reason, session);
    remove_session(state, session, EXEC_DISPOSE_RETIRED);
    for (index = 0U; index < count; ++index) {
        result = send_exec_control_reply(
            state,
            waiters[index],
            REX_MSG_EXEC_RELEASED,
            err
        );
        if (result != REX_OK)
            return result;
    }
    return REX_OK;
}

static rex_result handle_exec_release(
    reverse_context *state,
    exec_stream *stream,
    rex_view body,
    rex_error *err
)
{
    rex_wire_ExecRelease release;
    exec_session *session;
    rex_result result;
    int finish_now;

    rex_arena_reset(&state->link->arena);
    memset(&release, 0, sizeof(release));
    result = rex_wire_ExecRelease_decode(body, &release, &state->link->arena, 0U, err);
    if (result != REX_OK) {
        rex_arena_reset(&state->link->arena);
        return finish_stream_error(
            state,
            stream,
            "invalid_input",
            "bad_request",
            "invalid exec control body",
            err
        );
    }
    if (release.mode.kind != REX_WIRE_EXEC_RELEASE_MODE_KIND_COMMITTED
        && release.mode.kind != REX_WIRE_EXEC_RELEASE_MODE_KIND_ABANDON) {
        rex_arena_reset(&state->link->arena);
        return finish_stream_error(
            state,
            stream,
            "invalid_input",
            "bad_request",
            "unknown exec release mode",
            err
        );
    }
    session = find_session_by_id(state, release.daemon_session_id);
    if (session == NULL) {
        stream->role = REVERSE_STREAM_REQUEST;
        rex_arena_reset(&state->link->arena);
        return send_exec_control_reply(
            state,
            stream,
            REX_MSG_EXEC_RELEASED,
            err
        );
    }
    if (!session_owned_by_link(state, session)) {
        rex_arena_reset(&state->link->arena);
        return finish_stream_error(
            state,
            stream,
            "permission_denied",
            "unauthorized",
            "session belongs to another broker",
            err
        );
    }
    stream->role = REVERSE_STREAM_REQUEST;
    if (release.mode.kind == REX_WIRE_EXEC_RELEASE_MODE_KIND_COMMITTED) {
        if (session_retiring(session)) {
            rex_arena_reset(&state->link->arena);
            return finish_stream_error(
                state,
                stream,
                "not_found",
                "unknown_session",
                "Unknown daemon session",
                err
            );
        }
        if (!session_has_terminal(session)
            || session->terminal.outcome.kind
                != REX_WIRE_SOURCE_OUTCOME_KIND_EXITED
            || session->terminal.final_offset != release.mode.value.as_committed) {
            rex_arena_reset(&state->link->arena);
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
        remove_session(state, session, EXEC_DISPOSE_RETIRED);
        rex_arena_reset(&state->link->arena);
        return send_exec_control_reply(
            state,
            stream,
            REX_MSG_EXEC_RELEASED,
            err
        );
    }
    stream->role = REVERSE_STREAM_RELEASE_WAIT;
    stream->session = session;
    if (session_retiring(session)) {
        rex_arena_reset(&state->link->arena);
        return REX_OK;
    }
    finish_now = (session->source_phase == EXEC_SOURCE_TERMINAL
        || session->source_phase == EXEC_SOURCE_EXITED
        || session_orphaned(session));
    session->retire.phase = EXEC_RETIRE_ABANDONING;
    session->retire.deadline_ms = 0U;
    session->output.drain_deadline_ms = 0U;
    release_output(session);
    if (session->output.paused) {
        session->output.paused = 0;
        if (session->proc != NULL)
            rex_proc_set_output_paused(session->proc, REX_FALSE);
    }
    log_session_event(state, REX_LOG_DEBUG, "session abandon", session);
    if (finish_now) {
        rex_arena_reset(&state->link->arena);
        return finish_session_retire(state, session, "session abandoned", err);
    }
    if (session->proc != NULL)
        rex_proc_kill(session->proc);
    session->retire.deadline_ms = rex_port_now_ms(state->daemon->core->port)
        + state->daemon->core->config.abandon_timeout_ms;
    rex_arena_reset(&state->link->arena);
    return REX_OK;
}

static rex_result handle_exec_stop(
    reverse_context *state,
    exec_stream *stream,
    rex_view body,
    rex_error *err
)
{
    rex_wire_ExecStop stop;
    exec_session *session;
    rex_result result;

    rex_arena_reset(&state->link->arena);
    memset(&stop, 0, sizeof(stop));
    result = rex_wire_ExecStop_decode(body, &stop, &state->link->arena, 0U, err);
    if (result != REX_OK) {
        rex_arena_reset(&state->link->arena);
        return finish_stream_error(
            state,
            stream,
            "invalid_input",
            "bad_request",
            "invalid exec control body",
            err
        );
    }
    session = find_owned_session(state, stop.daemon_session_id);
    if (session == NULL) {
        rex_arena_reset(&state->link->arena);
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
    if (session_retiring(session) || session_orphaned(session)) {
        rex_arena_reset(&state->link->arena);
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
    if (session->source_phase == EXEC_SOURCE_RUNNING)
        session->source_phase = EXEC_SOURCE_STOPPING;
    if (session->proc != NULL && session->source_phase == EXEC_SOURCE_STOPPING)
        rex_proc_kill(session->proc);
    rex_arena_reset(&state->link->arena);
    return send_exec_control_reply(
        state,
        stream,
        REX_MSG_EXEC_STOPPED,
        err
    );
}

static rex_result handle_exec_write_start(
    reverse_context *state,
    exec_stream *stream,
    rex_view body,
    rex_error *err
)
{
    rex_wire_ExecWriteStart start;
    exec_session *session;
    rex_result result;

    rex_arena_reset(&state->link->arena);
    memset(&start, 0, sizeof(start));
    result = rex_wire_ExecWriteStart_decode(body, &start, &state->link->arena, 0U, err);
    if (result != REX_OK) {
        rex_arena_reset(&state->link->arena);
        return finish_stream_error(
            state,
            stream,
            "invalid_input",
            "bad_request",
            "invalid ExecWriteStart body",
            err
        );
    }
    session = find_owned_session(state, start.daemon_session_id);
    if (session == NULL || session->proc == NULL || session_retiring(session)
        || session_orphaned(session)) {
        rex_arena_reset(&state->link->arena);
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
        if (session->source_phase == EXEC_SOURCE_STOPPING) {
            rex_arena_reset(&state->link->arena);
            return finish_stream_error(
                state,
                stream,
                "conflict",
                "exec_session_closing",
                "exec session is closing",
                err
            );
        }
        if (session->source_phase == EXEC_SOURCE_EXITED
            || session->source_phase == EXEC_SOURCE_TERMINAL) {
            rex_arena_reset(&state->link->arena);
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
        rex_arena_reset(&state->link->arena);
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
    stream->deadline_ms = rex_port_now_ms(state->daemon->core->port)
        + state->daemon->core->config.request_timeout_ms;
    stream->content_bytes = start.content_bytes;
    stream->received = 0U;
    stream->interrupt_len = 0U;
    stream->input_rejected = 0;
    if (start.content_bytes != 0U && start.content_bytes != 1U
        && start.content_bytes != 2U && start.content_bytes != 6U) {
        stream->input_rejected = 1;
    }
    rex_arena_reset(&state->link->arena);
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
    reverse_context *state,
    exec_stream *stream,
    rex_error *err
)
{
    rex_result result = REX_OK;

    for (;;) {
        if (stream->id == 0U || stream->role == REVERSE_STREAM_REPLY)
            return REX_OK;
        if (stream->role == REVERSE_STREAM_TRANSFER) {
            rex_result result = rex_transfer_process(
                stream->transfer,
                &stream->input,
                REVERSE_TRANSFER_FRAMES_PER_TURN,
                rex_port_now_ms(core->port),
                err
            );

            if (result != REX_OK)
                return transfer_stream_failed(state, stream->id, stream->transfer, err);
            return REX_OK;
        }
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
        if (stream->role == REVERSE_STREAM_REQUEST
            || stream->role == REVERSE_STREAM_RELEASE_WAIT)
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
                } else if (kind == REX_MSG_EXEC_STOP) {
                    result = handle_exec_stop(state, stream, body, err);
                    if (result != REX_OK)
                        return result;
                } else if (kind == REX_MSG_EXEC_RELEASE) {
                    result = handle_exec_release(state, stream, body, err);
                    if (result != REX_OK)
                        return result;
                } else if (kind == REX_MSG_EXEC_WRITE_START) {
                    result = handle_exec_write_start(state, stream, body, err);
                    if (result != REX_OK)
                        return result;
                } else if (kind == REX_MSG_EXPORT_OPEN) {
                    result = handle_transfer_open(
                        core,
                        state,
                        stream,
                        body,
                        0,
                        err
                    );
                    if (result != REX_OK)
                        return result;
                } else if (kind == REX_MSG_IMPORT_OPEN) {
                    result = handle_transfer_open(
                        core,
                        state,
                        stream,
                        body,
                        1,
                        err
                    );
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
                        stream->session->attachment.takeover = 1;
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
            if (stream->id == 0U || stream->role == REVERSE_STREAM_REPLY)
                return REX_OK;
            rex_buf_consume(&stream->input, consumed);
            if (stream->role == REVERSE_STREAM_REQUEST
                || stream->role == REVERSE_STREAM_RELEASE_WAIT)
                return REX_OK;
        }
    }
}

static rex_result finish_input_stream(
    reverse_context *state,
    exec_stream *stream,
    rex_error *err
)
{
    rex_result result;
    exec_session *session = stream->session;

    if (session == NULL || session->proc == NULL || session_retiring(session)
        || session_orphaned(session)) {
        return finish_stream_error(
            state,
            stream,
            "not_found",
            "unknown_session",
            "Unknown daemon session",
            err
        );
    }
    if (session->source_phase == EXEC_SOURCE_STOPPING && stream->content_bytes != 0U) {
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
    result = send_exec_response(state, stream, session->id, err);
    return result;
}

static rex_result process_stream_closed(
    reverse_context *state,
    exec_stream *stream,
    rex_error *err
)
{
    if (stream->role == REVERSE_STREAM_REPLY
        || stream->role == REVERSE_STREAM_RELEASE_WAIT)
        return REX_OK;
    if (stream->role == REVERSE_STREAM_INPUT)
        return finish_input_stream(state, stream, err);
    if (stream->role == REVERSE_STREAM_TRANSFER) {
        transfer_abort_by_pointer(state, stream->transfer);
        return REX_OK;
    }
    clear_stream(stream);
    return REX_OK;
}

static void publish_terminal(reverse_context *state, exec_session *session)
{
    rex_wire_SourceTerminal *terminal = &session->terminal;

    if (session->retire.phase != EXEC_RETIRE_NONE
        || session->source_phase != EXEC_SOURCE_EXITED
        || session->output_end == EXEC_OUTPUT_OPEN)
        return;
    memset(terminal, 0, sizeof(*terminal));
    terminal->final_offset = session->offset;
    terminal->wall_time_ms = rex_port_now_ms(state->daemon->core->port) - session->started_ms;
    if (session->output_end == EXEC_OUTPUT_FAILED) {
        terminal->outcome.kind = REX_WIRE_SOURCE_OUTCOME_KIND_CAPTURE_FAILED;
        terminal->outcome.value.as_capture_failed.error.kind = str_of("internal");
        terminal->outcome.value.as_capture_failed.error.code = str_of("exec_session_lost");
        terminal->outcome.value.as_capture_failed.error.message =
            str_of("exec output capture failed");
        terminal->outcome.value.as_capture_failed.has_process_exit = REX_TRUE;
        terminal->outcome.value.as_capture_failed.process_exit.kind =
            REX_WIRE_PROCESS_EXIT_KIND_CODE;
        terminal->outcome.value.as_capture_failed.process_exit.value.as_code =
            session->exit.code;
    } else {
        terminal->outcome.kind = REX_WIRE_SOURCE_OUTCOME_KIND_EXITED;
        if (session->exit.signal != 0) {
            terminal->outcome.value.as_exited.kind = REX_WIRE_PROCESS_EXIT_KIND_SIGNAL;
            terminal->outcome.value.as_exited.value.as_signal = session->exit.signal;
        } else {
            terminal->outcome.value.as_exited.kind = REX_WIRE_PROCESS_EXIT_KIND_CODE;
            terminal->outcome.value.as_exited.value.as_code = session->exit.code;
        }
    }
    session->attachment.terminal_sent = 0;
    session->output.drain_deadline_ms = 0U;
    session->source_phase = EXEC_SOURCE_TERMINAL;
}

static rex_result send_read_failure(
    reverse_context *state,
    exec_session *session,
    rex_error *err
)
{
    rex_wire_ExecReadFailure failure;
    rex_buf body;
    rex_result result;

    memset(&failure, 0, sizeof(failure));
    failure.error.kind = str_of("internal");
    failure.error.code = str_of("file_read_failed");
    failure.error.message = str_of("exec replay read failed");
    if (session_has_terminal(session)) {
        failure.has_known_terminal = REX_TRUE;
        failure.known_terminal = session->terminal;
    }
    rex_buf_init(&body);
    result = rex_wire_ExecReadFailure_write(&body, &failure, 0U, err);
    if (result == REX_OK)
        result = send_message(
            state,
            session->attachment.stream_id,
            REX_MSG_EXEC_READ_FAILURE,
            &body,
            err
        );
    rex_buf_free(&body);
    return result;
}

static rex_result send_terminal(reverse_context *state, exec_session *session, rex_error *err)
{
    rex_buf body;
    rex_result result;

    publish_terminal(state, session);
    if (!session_has_terminal(session) || session->attachment.terminal_sent)
        return REX_OK;
    if (state->link->mux == NULL || session->attachment.stream_id == 0U)
        return REX_OK;
    if (!rex_yamux_has_stream(state->link->mux, session->attachment.stream_id))
        return REX_OK;
    rex_buf_init(&body);
    result = rex_wire_SourceTerminal_write(&body, &session->terminal, 0U, err);
    if (result == REX_OK)
        result = send_message(state, session->attachment.stream_id, REX_MSG_EXEC_TERMINAL, &body, err);
    rex_buf_free(&body);
    if (result == REX_ERR_AGAIN)
        return REX_OK;
    if (result == REX_OK) {
        session->attachment.terminal_sent = 1;
        result = rex_yamux_finish_stream(state->link->mux, session->attachment.stream_id, err);
        if (result == REX_ERR_INVALID)
            result = REX_OK;
    }
    return result;
}

static rex_result send_session_output(
    reverse_context *state,
    exec_session *session,
    rex_bool *made_progress,
    rex_error *err
)
{
    rex_result result = REX_OK;
    rex_size budget = REVERSE_OUTPUT_QUANTUM;

    *made_progress = REX_FALSE;
    if (session->retire.phase != EXEC_RETIRE_NONE)
        return REX_OK;
    publish_terminal(state, session);
    if (state->link->mux == NULL || session->attachment.stream_id == 0U)
        return REX_OK;
    if (!session->attachment.opened) {
        result = send_exec_opened(state, session, err);
        if (result == REX_ERR_AGAIN)
            return REX_OK;
        if (result != REX_OK)
            return result;
        session->attachment.opened = 1;
        *made_progress = REX_TRUE;
    }
    if (!session->attachment.takeover)
        return REX_OK;
    if (!session->attachment.replay_sent) {
        rex_wire_ReplayInfo replay;
        rex_buf body;

        memset(&replay, 0, sizeof(replay));
        replay.earliest_offset = session->output.earliest_offset;
        replay.total_bytes = session->offset;
        rex_buf_init(&body);
        result = rex_wire_ReplayInfo_write(&body, &replay, 0U, err);
        if (result == REX_OK)
            result = send_message(state, session->attachment.stream_id, REX_MSG_REPLAY_INFO, &body, err);
        rex_buf_free(&body);
        if (result == REX_ERR_AGAIN)
            return REX_OK;
        if (result != REX_OK)
            return result;
        session->attachment.replay_sent = 1;
        *made_progress = REX_TRUE;
    }
    while (session->attachment.sent_offset < session->offset && budget != 0U) {
        rex_size chunk;
        rex_size copied;
        rex_u32 window;
        rex_wire_ExecOutputChunk text;
        rex_buf body;

        if (!rex_yamux_has_stream(state->link->mux, session->attachment.stream_id)) {
            abandon_session(state, session);
            break;
        }
        if (session->attachment.sent_offset < session->output.earliest_offset) {
            rex_wire_GapInfo gap;

            memset(&gap, 0, sizeof(gap));
            gap.from_offset = session->attachment.sent_offset;
            gap.to_offset = session->output.earliest_offset;
            gap.reason = REX_WIRE_GAP_REASON_REPLAY_OVERFLOW;
            rex_buf_init(&body);
            result = rex_wire_GapInfo_write(&body, &gap, 0U, err);
            if (result == REX_OK)
                result = send_message(
                    state,
                    session->attachment.stream_id,
                    REX_MSG_EXEC_GAP,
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
            session->attachment.sent_offset = session->output.earliest_offset;
            update_backpressure(state, session);
            *made_progress = REX_TRUE;
            continue;
        }
        window = rex_yamux_send_window(state->link->mux, session->attachment.stream_id);
        if (window <= REVERSE_OUTPUT_WINDOW_MARGIN)
            break;
        chunk = (rex_size)(session->offset - session->attachment.sent_offset);
        if (chunk > window - REVERSE_OUTPUT_WINDOW_MARGIN)
            chunk = window - REVERSE_OUTPUT_WINDOW_MARGIN;
        if (chunk > budget)
            chunk = budget;
        if (chunk > state->daemon->send_capacity)
            chunk = state->daemon->send_capacity;
        if (chunk == 0U)
            break;
        copied = replay_read(
            session,
            session->attachment.sent_offset,
            state->daemon->send_buffer,
            chunk
        );
        if (copied == 0U) {
            result = send_read_failure(state, session, err);
            if (result == REX_ERR_AGAIN)
                return REX_OK;
            if (result != REX_OK)
                return result;
            break;
        }
        memset(&text, 0, sizeof(text));
        text.from_offset = session->attachment.sent_offset;
        text.text.data = state->daemon->send_buffer;
        text.text.len = copied;
        rex_buf_init(&body);
        result = rex_wire_ExecOutputChunk_write(&body, &text, 0U, err);
        if (result == REX_OK)
            result = send_message(
                state,
                session->attachment.stream_id,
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
        session->attachment.sent_offset += (rex_u64)copied;
        budget -= copied;
        update_backpressure(state, session);
        *made_progress = REX_TRUE;
    }
    if (session->attachment.sent_offset == session->offset) {
        int delivered = session->attachment.terminal_sent;

        result = send_terminal(state, session, err);
        if (result != REX_OK)
            return result;
        if (!delivered && session->attachment.terminal_sent)
            *made_progress = REX_TRUE;
    }
    return result;
}

static rex_result flush_sessions(
    reverse_context *state,
    rex_bool *made_progress,
    rex_error *err
)
{
    exec_session *start;
    exec_session *session;
    rex_result result;

    *made_progress = REX_FALSE;
    start = (state->broker->flush_cursor != NULL) ? state->broker->flush_cursor : state->broker->sessions;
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
        session = (session->next != NULL) ? session->next : state->broker->sessions;
    } while (session != NULL && session != start);
    state->broker->flush_cursor = (start->next != NULL) ? start->next : state->broker->sessions;
    return REX_OK;
}

static rex_result handle_port_event(
    rex_core *core,
    reverse_context *state,
    rex_event *event,
    rex_error *err
)
{
    exec_session *session;

    REX_UNUSED(core);
    session = find_session_by_token(state, event->token);
    if (session == NULL) {
        if (event->block != NULL)
            rex_block_release(&state->daemon->core->blocks, event->block);
        return REX_OK;
    }
    switch (event->type) {
    case REX_EVENT_SPAWNED:
        break;
    case REX_EVENT_OUTPUT:
        if (session_output_closed(session)) {
            rex_block_release(&state->daemon->core->blocks, event->block);
            break;
        }
        replay_append(session, event->block->data, event->block->len);
        rex_block_release(&state->daemon->core->blocks, event->block);
        update_backpressure(state, session);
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
        if (session->retire.phase == EXEC_RETIRE_NONE
            && (session->source_phase == EXEC_SOURCE_RUNNING
                || session->source_phase == EXEC_SOURCE_STOPPING)) {
            session->source_phase = EXEC_SOURCE_EXITED;
            if (session->output_end == EXEC_OUTPUT_OPEN)
                session->output.drain_deadline_ms =
                    rex_port_now_ms(state->daemon->core->port) + REVERSE_OUTPUT_DRAIN_MS;
        }
        break;
    case REX_EVENT_ERROR:
        session->output_end = EXEC_OUTPUT_FAILED;
        session->output.drain_deadline_ms = 0U;
        break;
    default:
        break;
    }
    publish_terminal(state, session);
    REX_UNUSED(err);
    return REX_OK;
}

static rex_result process_port_events(rex_core *core, reverse_context *state, rex_error *err)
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
    reverse_context *state,
    rex_u64 now,
    rex_error *err
)
{
    exec_session *session = state->broker->sessions;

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

static void begin_bounded_abandon(
    reverse_context *state,
    exec_session *session,
    rex_u64 now
)
{
    session->retire.phase = EXEC_RETIRE_ABANDONING;
    session->detached_since_ms = 0U;
    session->retire.deadline_ms = now
        + (rex_u64)state->daemon->core->config.abandon_timeout_ms;
    session->output.drain_deadline_ms = 0U;
    release_output(session);
    if (session->output.paused) {
        session->output.paused = 0;
        if (session->proc != NULL)
            rex_proc_set_output_paused(session->proc, REX_FALSE);
    }
    log_session_event(state, REX_LOG_INFO, "session retention expired", session);
    if (session->proc != NULL)
        rex_proc_kill(session->proc);
}

static void expire_retention(reverse_context *state, rex_u64 now)
{
    exec_session *session = state->broker->sessions;
    rex_u64 ttl_ms =
        (rex_u64)state->daemon->core->config.broker_disconnect_ttl_seconds * 1000U;

    while (session != NULL) {
        exec_session *next = session->next;

        if (session_retiring(session) || session->detached_since_ms == 0U
            || now - session->detached_since_ms < ttl_ms) {
            session = next;
            continue;
        }
        if (session->retire.phase == EXEC_RETIRE_NONE
            && (session->source_phase == EXEC_SOURCE_RUNNING
                || session->source_phase == EXEC_SOURCE_STOPPING)) {
            begin_bounded_abandon(state, session, now);
        } else {
            log_session_event(state, REX_LOG_INFO, "session retention retired", session);
            remove_session(state, session, EXEC_DISPOSE_RETIRED);
        }
        session = next;
    }
}

static rex_result expire_output_drains(
    reverse_context *state,
    rex_u64 now
)
{
    exec_session *session;

    for (session = state->broker->sessions; session != NULL; session = session->next) {
        if (session->retire.phase != EXEC_RETIRE_NONE
            || session->source_phase != EXEC_SOURCE_EXITED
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
    reverse_context *state,
    rex_u64 now,
    rex_error *err
)
{
    unsigned index;

    if (state->link->state != REVERSE_DONE && state->link->handshake_deadline_ms != 0U
        && now >= state->link->handshake_deadline_ms) {
        rex_error_set(err, REX_ERR_TIMEOUT, "reverse handshake timed out");
        return REX_ERR_TIMEOUT;
    }
    for (index = 0U; index < REVERSE_MAX_STREAMS; ++index) {
        exec_stream *stream = &state->link->streams[index];
        rex_result result;

        if (stream->id == 0U || stream->deadline_ms == 0U || now < stream->deadline_ms)
            continue;
        if (stream->role == REVERSE_STREAM_REPLY) {
            result = rex_yamux_reset_stream(state->link->mux, stream->id, err);
            clear_stream(stream);
        } else if (stream->role == REVERSE_STREAM_EXEC && stream->session != NULL
            && !stream->session->attachment.takeover) {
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
    for (index = 0U; index < REVERSE_MAX_TRANSFERS; ++index) {
        rex_transfer *transfer = state->link->transfers[index].transfer;

        if (transfer == NULL)
            continue;
        if (rex_transfer_expire(transfer, now, err) != REX_OK)
            return REX_ERR_INTERNAL;
    }
    {
        rex_result result = expire_retires(state, now, err);
        if (result != REX_OK)
            return result;
    }
    expire_retention(state, now);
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
    reverse_context *state,
    rex_yamux_event *event,
    rex_error *err
)
{
    exec_stream *stream;
    rex_result result = REX_OK;

    if (event->type == REX_YAMUX_EV_STREAM_OPENED) {
        if (state->link->control_id == 0U && state->link->state == REVERSE_WAIT_HELLO) {
            state->link->control_id = event->stream_id;
        } else if (link_is_candidate(state)) {
            result = rex_yamux_reset_stream(state->link->mux, event->stream_id, err);
            if (result == REX_ERR_INVALID)
                result = REX_OK;
        } else if (open_stream(state, event->stream_id) == NULL) {
            result = rex_yamux_reset_stream(state->link->mux, event->stream_id, err);
        }
        return result;
    }
    if (event->type == REX_YAMUX_EV_STREAM_DATA) {
        if (event->stream_id != state->link->control_id && link_is_candidate(state)) {
            result = rex_yamux_reset_stream(state->link->mux, event->stream_id, err);
            if (result == REX_ERR_INVALID)
                result = REX_OK;
            return result;
        }
        if (event->stream_id == state->link->control_id) {
            result = append_input(
                core,
                &state->link->control_input,
                event->data,
                event->len,
                err
            );
            if (result == REX_OK && event->len != 0U)
                result = rex_yamux_consume_stream(
                    state->link->mux,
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
            result = rex_yamux_reset_stream(state->link->mux, event->stream_id, err);
            if (result == REX_ERR_INVALID)
                result = REX_OK;
            return result;
        }
        if (stream->role == REVERSE_STREAM_REPLY
            || stream->role == REVERSE_STREAM_RELEASE_WAIT)
            return rex_yamux_consume_stream(state->link->mux, stream->id, event->len, err);
        result = append_input(
            core,
            &stream->input,
            event->data,
            event->len,
            err
        );
        if (result == REX_OK && event->len != 0U)
            result = rex_yamux_consume_stream(
                state->link->mux,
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
        if (event->stream_id == state->link->control_id) {
            if (state->link->state != REVERSE_DONE) {
                rex_error_set(err, REX_ERR_INVALID, "control stream closed before activation");
                return REX_ERR_INVALID;
            }
            state->link->control_id = 0U;
            return REX_OK;
        }
        stream = find_stream(state, event->stream_id);
        if (stream != NULL) {
            if (event->type == REX_YAMUX_EV_STREAM_RESET) {
                if (stream->role == REVERSE_STREAM_TRANSFER) {
                    transfer_abort_by_pointer(state, stream->transfer);
                    return REX_OK;
                }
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
        rex_error_set(err, REX_ERR_INVALID, rex_yamux_last_error(state->link->mux));
        return REX_ERR_INVALID;
    }
    return REX_OK;
}

static rex_result process_yamux_events(
    rex_core *core,
    reverse_context *state,
    unsigned *processed,
    rex_error *err
)
{
    rex_yamux_event event;
    unsigned count = 0U;

    while (count < REVERSE_EVENT_BUDGET && rex_yamux_next_event(state->link->mux, &event)) {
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

static rex_result flush_tx(
    reverse_context *state,
    rex_bool *made_progress,
    rex_error *err
)
{
    *made_progress = REX_FALSE;
    while (state->link->tx_offset < state->link->tx.len) {
        rex_size sent = 0U;
        rex_result result;

        if (state->link->tx.data == NULL) {
            rex_log_line line;
            rex_log_begin(&line, REX_LOG_ERROR, "reverse", "tx buffer is null");
            rex_log_uint(&line, "len", state->link->tx.len);
            rex_log_uint(&line, "offset", state->link->tx_offset);
            rex_log_flush(state->daemon->core->port, &line);
            state->link->tx_offset = 0U;
            rex_buf_clear(&state->link->tx);
            return REX_ERR_INTERNAL;
        }
        result = rex_net_send_partial(
            state->link->net,
            state->link->tx.data + state->link->tx_offset,
            state->link->tx.len - state->link->tx_offset,
            &sent,
            err
        );
        if (result == REX_ERR_AGAIN)
            return REX_OK;
        if (result != REX_OK) {
            rex_log_line line;
            rex_log_begin(&line, REX_LOG_ERROR, "reverse", "tx send failed");
            rex_log_uint(&line, "len", state->link->tx.len);
            rex_log_uint(&line, "offset", state->link->tx_offset);
            rex_log_uint(&line, "cap", state->link->tx.cap);
            rex_log_str(&line, "message", (err != NULL) ? err->message : "");
            rex_log_flush(state->daemon->core->port, &line);
            return result;
        }
        state->link->tx_offset += sent;
        if (sent != 0U)
            *made_progress = REX_TRUE;
    }
    if (state->link->tx_offset == state->link->tx.len) {
        rex_buf_clear(&state->link->tx);
        state->link->tx_offset = 0U;
    }
    return REX_OK;
}

static rex_result fill_tx(
    reverse_context *state,
    rex_bool *made_progress,
    rex_error *err
)
{
    rex_yamux_frame frame;

    *made_progress = REX_FALSE;
    /* tx.len is the append end and tx_offset the unsent start. Compact
       only after half the capacity is consumed; if the tail is short and
       the prefix is small, leave the frame queued for flush_tx to drain. */
    while (state->link->tx.len - state->link->tx_offset < REVERSE_TX_LIMIT) {
        rex_size tail = state->link->tx.cap - state->link->tx.len;
        rex_size frame_size;
        rex_result result;

        if (tail < (rex_size)REVERSE_TX_MAX_FRAME
            && state->link->tx_offset != 0U) {
            if (state->link->tx_offset >= state->link->tx.cap / 2U) {
                rex_buf_consume(&state->link->tx, state->link->tx_offset);
                state->link->tx_offset = 0U;
            } else {
                break;
            }
        }
        if (!rex_yamux_next_frame(state->link->mux, &frame)) {
            if (rex_yamux_failed(state->link->mux)) {
                rex_error_set(err, REX_ERR_CLOSED,
                    rex_yamux_last_error(state->link->mux));
                return REX_ERR_CLOSED;
            }
            break;
        }
        frame_size = (rex_size)REX_YAMUX_HEADER_LEN + frame.body_len;
        result = rex_buf_reserve(&state->link->tx, state->link->tx.len + frame_size, err);
        if (result == REX_OK)
            result = rex_buf_append(
                &state->link->tx,
                frame.header,
                REX_YAMUX_HEADER_LEN,
                err
            );
        if (result == REX_OK)
            result = rex_buf_append(&state->link->tx, frame.body, frame.body_len, err);
        rex_yamux_frame_release(&frame);
        if (result != REX_OK)
            return result;
        *made_progress = REX_TRUE;
    }
    return REX_OK;
}

static rex_result pump_transport(
    reverse_context *state,
    rex_bool *made_progress,
    rex_error *err
)
{
    rex_bool step_progress;
    rex_result result;

    /* Accepted bytes or dequeued frames warrant another turn. Merely having
       pending output does not: a blocked socket must still reach the wait. */
    *made_progress = REX_FALSE;
    result = flush_tx(state, &step_progress, err);
    if (result != REX_OK)
        return result;
    *made_progress |= step_progress;
    result = flush_control_reply(state, err);
    if (result != REX_OK)
        return result;
    result = process_control(state->daemon->core, state, err);
    if (result != REX_OK)
        return result;
    result = fill_tx(state, &step_progress, err);
    if (result != REX_OK)
        return result;
    *made_progress |= step_progress;
    result = flush_tx(state, &step_progress, err);
    if (result == REX_OK)
        *made_progress |= step_progress;
    return result;
}

static rex_result poll_net(
    reverse_context *state,
    rex_bool *got_input,
    rex_bool *peer_closed,
    rex_error *err
)
{
    rex_u8 buffer[16384];
    rex_size total = 0U;

    *got_input = REX_FALSE;
    *peer_closed = REX_FALSE;
    while (total < REVERSE_INPUT_BUDGET
        && !rex_yamux_input_blocked(state->link->mux)) {
        rex_size got = 0U;
        rex_result result = rex_net_recv(
            state->link->net,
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
        result = rex_yamux_input(state->link->mux, buffer, got, err);
        if (result != REX_OK)
            return result;
        *got_input = REX_TRUE;
        total += got;
        if (got < sizeof(buffer))
            break;
    }
    return REX_OK;
}

static rex_u32 wait_timeout_ms(reverse_context *state)
{
    if (state->link->tx.len > state->link->tx_offset)
        return REVERSE_WAIT_BUSY;
    if (state->link->state != REVERSE_DONE)
        return REVERSE_WAIT_ACTIVE;
    if (state->broker->sessions != NULL)
        return REVERSE_WAIT_ACTIVE;
    if (state->link->transfer_count != 0U)
        return REVERSE_WAIT_ACTIVE;
    return REVERSE_WAIT_IDLE;
}

static void drain_transport(reverse_context *state, rex_u32 timeout_ms)
{
    rex_u64 deadline = rex_port_now_ms(state->daemon->core->port) + timeout_ms;
    rex_error drain_error;

    rex_error_clear(&drain_error);
    while (rex_port_now_ms(state->daemon->core->port) < deadline) {
        rex_event event;
        rex_bool progress;
        rex_result result = pump_transport(state, &progress, &drain_error);
        if (result != REX_OK)
            break;
        if (state->link->tx.len == state->link->tx_offset)
            break;
        memset(&event, 0, sizeof(event));
        if (rex_port_wait_event(state->daemon->core->port, &event, 1U) && event.block != NULL)
            rex_block_release(&state->daemon->core->blocks, event.block);
    }
}

static void shutdown_sessions(reverse_context *state)
{
    exec_session *session = state->broker->sessions;

    {
        rex_log_line line;
        rex_log_begin(&line, REX_LOG_INFO, "reverse", "shutdown sessions start");
        rex_log_flush(state->daemon->core->port, &line);
    }
    while (session != NULL) {
        exec_session *next = session->next;
        log_session_event(state, REX_LOG_DEBUG, "shutdown release start", session);
        release_output(session);
        if (session->proc != NULL)
            rex_proc_release(session->proc);
        log_session_event(state, REX_LOG_DEBUG, "shutdown release done", session);
        free(session);
        session = next;
    }
    state->broker->sessions = NULL;
}

static void link_init(link_state *link)
{
    unsigned index;

    memset(link, 0, sizeof(*link));
    rex_buf_init(&link->control_input);
    rex_buf_init(&link->control_reply);
    rex_buf_init(&link->tx);
    rex_arena_init(&link->arena);
    for (index = 0U; index < REVERSE_MAX_STREAMS; ++index)
        rex_buf_init(&link->streams[index].input);
}

static void link_close(link_state *link)
{
    if (link->mux != NULL) {
        rex_yamux_destroy(link->mux);
        link->mux = NULL;
    }
    if (link->net != NULL) {
        rex_net_close(link->net);
        link->net = NULL;
    }
}

static void link_invalidate(link_state *link)
{
    unsigned index;

    transfer_abort_slots(link);
    for (index = 0U; index < REVERSE_MAX_STREAMS; ++index)
        clear_stream(&link->streams[index]);
    rex_arena_reset(&link->arena);
    rex_buf_free(&link->control_input);
    rex_buf_init(&link->control_input);
    rex_buf_free(&link->control_reply);
    rex_buf_init(&link->control_reply);
    link->control_reply_kind = 0;
    rex_buf_free(&link->tx);
    rex_buf_init(&link->tx);
    link->state = REVERSE_WAIT_HELLO;
    link->control_id = 0U;
    link->tx_offset = 0U;
    link->handshake_deadline_ms = 0U;
    link->connection[0] = '\0';
    link->broker_id[0] = '\0';
}

static void link_teardown(link_state *link)
{
    link_close(link);
    link_invalidate(link);
}

static void detach_sessions(reverse_context *state, rex_u64 now)
{
    exec_session *session;

    for (session = state->broker->sessions; session != NULL; session = session->next) {
        reset_session_attachment(session, 0U);
        if (!session_retiring(session) && session->detached_since_ms == 0U)
            session->detached_since_ms = now;
        log_session_event(state, REX_LOG_DEBUG, "session detached", session);
    }
}

static rex_result wait_backoff(
    rex_core *core,
    reverse_context *state,
    rex_u32 delay_ms,
    rex_error *err
)
{
    rex_u64 deadline = rex_port_now_ms(core->port) + (rex_u64)delay_ms;

    while (!core->stop_requested && !rex_port_stop_requested(core->port)) {
        rex_u64 now = rex_port_now_ms(core->port);
        rex_u32 wait_ms;
        rex_event event;
        rex_result result;

        if (now >= deadline)
            return REX_OK;
        result = process_port_events(core, state, err);
        if (result != REX_OK)
            return result;
        result = expire_timers(state, now, err);
        if (result != REX_OK)
            return result;
        wait_ms = (deadline - now > REVERSE_WAIT_IDLE)
            ? REVERSE_WAIT_IDLE
            : (rex_u32)(deadline - now);
        memset(&event, 0, sizeof(event));
        if (rex_port_wait_event(core->port, &event, wait_ms)) {
            result = handle_port_event(core, state, &event, err);
            if (result != REX_OK)
                return result;
        }
    }
    return REX_OK;
}

static rex_result connect_link(
    rex_core *core,
    reverse_context *state,
    rex_error *err
)
{
    rex_result result;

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
        REVERSE_CONNECT_TIMEOUT_MS,
        &state->link->net,
        err
    );
    if (result != REX_OK)
        return result;
    {
        rex_log_line line;
        rex_log_begin(&line, REX_LOG_INFO, "reverse", "connected");
        rex_log_flush(core->port, &line);
    }
    result = send_registration(core, state, err);
    if (result != REX_OK)
        return result;
    result = recv_registration_ack(state, err);
    if (result != REX_OK)
        return result;
    {
        rex_log_line line;
        rex_log_begin(&line, REX_LOG_INFO, "reverse", "registered");
        rex_log_str(&line, "target", core->config.target);
        rex_log_str(&line, "instance", state->daemon->instance);
        rex_log_flush(core->port, &line);
    }
    state->link->handshake_deadline_ms = rex_port_now_ms(core->port)
        + REVERSE_HANDSHAKE_TIMEOUT_MS;
    result = rex_net_set_nonblocking(state->link->net, err);
    if (result != REX_OK)
        return result;
    state->link->mux = rex_yamux_create(REX_YAMUX_MODE_SERVER, NULL, err);
    if (state->link->mux == NULL) {
        rex_error_set(err, REX_ERR_NOMEM, "yamux allocation failed");
        return REX_ERR_NOMEM;
    }
    return REX_OK;
}

static rex_result run_link_loop(
    rex_core *core,
    reverse_context *state,
    rex_error *err
)
{
    rex_result result = REX_OK;

    for (;;) {
        rex_bool got_input = REX_FALSE;
        rex_bool peer_closed = REX_FALSE;
        rex_bool made_progress = REX_FALSE;
        rex_bool step_progress;
        unsigned processed = 0U;
        rex_event event;

        if (core->stop_requested || rex_port_stop_requested(core->port))
            return REX_OK;
        result = process_port_events(core, state, err);
        if (result != REX_OK)
            return result;
        result = expire_timers(state, rex_port_now_ms(core->port), err);
        if (result != REX_OK)
            return result;
        result = flush_replies(state, err);
        if (result != REX_OK)
            return result;
        result = flush_sessions(state, &step_progress, err);
        if (result != REX_OK)
            return result;
        made_progress |= step_progress;
        result = flush_transfers(state, &step_progress, err);
        if (result != REX_OK)
            return result;
        made_progress |= step_progress;
        result = pump_transport(state, &step_progress, err);
        if (result != REX_OK)
            return result;
        made_progress |= step_progress;
        result = process_yamux_events(core, state, &processed, err);
        if (result != REX_OK)
            return result;
        if (processed != 0U)
            made_progress = REX_TRUE;
        if (processed == REVERSE_EVENT_BUDGET)
            continue;
        result = poll_net(state, &got_input, &peer_closed, err);
        if (result != REX_OK)
            return result;
        if (peer_closed)
            return REX_OK;
        if (got_input)
            continue;
        result = pump_transport(state, &step_progress, err);
        if (result != REX_OK)
            return result;
        made_progress |= step_progress;
        if (made_progress)
            continue;
        memset(&event, 0, sizeof(event));
        if (rex_port_wait_event(core->port, &event, wait_timeout_ms(state))) {
            result = handle_port_event(core, state, &event, err);
            if (result != REX_OK)
                return result;
        }
    }
}

static rex_u32 next_backoff(rex_u32 backoff)
{
    if (backoff >= REVERSE_RECONNECT_MAX_MS / 2U)
        return REVERSE_RECONNECT_MAX_MS;
    return backoff * 2U;
}

static rex_result run_reverse(rex_core *core, rex_error *err)
{
    reverse_context state;
    daemon_state daemon;
    link_state link;
    rex_result result = REX_OK;
    rex_u32 backoff = REVERSE_RECONNECT_MIN_MS;

    if (core->config.reverse_broker_host[0] == '\0'
        || core->config.reverse_broker_port == 0U) {
        rex_error_set(err, REX_ERR_INVALID, "reverse broker address is required");
        return REX_ERR_INVALID;
    }
    memset(&daemon, 0, sizeof(daemon));
    state.daemon = &daemon;
    state.broker = &daemon.broker;
    state.link = &link;
    daemon.broker.max_open_sessions = core->config.max_open_sessions;
    daemon.core = core;
    daemon.send_capacity = REVERSE_OUTPUT_QUANTUM;
    daemon.send_buffer = (char *)malloc(daemon.send_capacity);
    if (daemon.send_buffer == NULL) {
        rex_error_set(err, REX_ERR_NOMEM, "exec send buffer allocation failed");
        return REX_ERR_NOMEM;
    }
    fill_hostname(&daemon);
    make_instance(&daemon);
    link_init(&link);

    for (;;) {
        if (core->stop_requested || rex_port_stop_requested(core->port)) {
            core->stop_reason = REX_STOP_SIGNAL;
            break;
        }
        make_connection(&daemon, &link);
        result = connect_link(core, &state, err);
        if (result != REX_OK) {
            rex_log_line line;
            rex_log_begin(&line, REX_LOG_WARN, "reverse", "link attempt failed");
            rex_log_result(&line, result);
            rex_log_str(&line, "message", (err != NULL) ? err->message : "");
            rex_log_uint(&line, "backoff_ms", backoff);
            rex_log_flush(core->port, &line);
            link_teardown(&link);
            daemon.broker.active_link = NULL;
            result = wait_backoff(core, &state, backoff, err);
            if (result != REX_OK)
                break;
            if (core->stop_requested || rex_port_stop_requested(core->port)) {
                core->stop_reason = REX_STOP_SIGNAL;
                break;
            }
            backoff = next_backoff(backoff);
            continue;
        }
        daemon.broker.active_link = &link;
        result = run_link_loop(core, &state, err);
        if (link.state == REVERSE_DONE)
            backoff = REVERSE_RECONNECT_MIN_MS;
        if (core->stop_requested || rex_port_stop_requested(core->port)) {
            core->stop_reason = REX_STOP_SIGNAL;
            break;
        }
        {
            rex_log_line line;
            rex_log_begin(&line, REX_LOG_INFO, "reverse", "link lost");
            rex_log_str(&line, "message", (err != NULL) ? err->message : "");
            rex_log_flush(core->port, &line);
        }
        detach_sessions(&state, rex_port_now_ms(core->port));
        link_teardown(&link);
        daemon.broker.active_link = NULL;
        result = wait_backoff(core, &state, backoff, err);
        if (result != REX_OK)
            break;
        backoff = next_backoff(backoff);
    }

    if (result != REX_OK && core->stop_reason == REX_STOP_NONE) {
        rex_log_line line;
        core->stop_reason = REX_STOP_ERROR;
        rex_log_begin(&line, REX_LOG_ERROR, "reverse", "loop failed");
        rex_log_result(&line, result);
        rex_log_str(&line, "message", (err != NULL) ? err->message : "");
        rex_log_flush(core->port, &line);
    }
    if (core->stop_reason == REX_STOP_NONE)
        core->stop_reason = REX_STOP_SHUTDOWN;

    if (link.mux != NULL)
        drain_transport(&state, 200U);
    shutdown_sessions(&state);
    link_teardown(&link);
    free(daemon.send_buffer);
    return result;
}

static void drop_active_link(reverse_context *state)
{
    link_state *active = state->broker->active_link;

    if (active == NULL)
        return;
    detach_sessions(state, rex_port_now_ms(state->daemon->core->port));
    link_teardown(active);
    state->broker->active_link = NULL;
}

static void drop_candidate_link(reverse_context *state)
{
    link_state *candidate = state->broker->candidate_link;

    if (candidate == NULL)
        return;
    link_teardown(candidate);
    state->broker->candidate_link = NULL;
}

static void direct_process_link(
    rex_core *core,
    reverse_context *state,
    link_state *link,
    rex_bool *made_progress,
    rex_bool *lost
)
{
    rex_bool got_input = REX_FALSE;
    rex_bool peer_closed = REX_FALSE;
    rex_bool step_progress;
    unsigned processed = 0U;
    rex_error link_error;
    rex_result result;

    *made_progress = REX_FALSE;
    *lost = REX_FALSE;
    rex_error_clear(&link_error);
    state->link = link;
    result = pump_transport(state, &step_progress, &link_error);
    if (result != REX_OK)
        goto failed;
    *made_progress |= step_progress;
    result = process_yamux_events(core, state, &processed, &link_error);
    if (result != REX_OK)
        goto failed;
    if (processed != 0U)
        *made_progress = REX_TRUE;
    if (processed == REVERSE_EVENT_BUDGET) {
        *made_progress = REX_TRUE;
        return;
    }
    result = poll_net(state, &got_input, &peer_closed, &link_error);
    if (result != REX_OK)
        goto failed;
    if (peer_closed) {
        *lost = REX_TRUE;
        return;
    }
    if (got_input) {
        *made_progress = REX_TRUE;
        return;
    }
    result = pump_transport(state, &step_progress, &link_error);
    if (result != REX_OK)
        goto failed;
    *made_progress |= step_progress;
    return;

failed:
    {
        rex_log_line line;
        rex_log_begin(&line, REX_LOG_WARN, "direct", "link transport failed");
        rex_log_str(&line, "connection", link->connection);
        rex_log_result(&line, result);
        rex_log_str(&line, "message", link_error.message);
        rex_log_flush(core->port, &line);
    }
    *lost = REX_TRUE;
}

static rex_result run_direct(rex_core *core, rex_error *err)
{
    reverse_context state;
    daemon_state daemon;
    link_state links[2];
    link_state idle;
    rex_net *listener = NULL;
    rex_u16 bound_port = 0U;
    rex_result result = REX_OK;

    if (core->config.listen_host[0] == '\0' || core->config.listen_port == 0U) {
        rex_error_set(err, REX_ERR_INVALID, "listen_host and listen_port are required");
        return REX_ERR_INVALID;
    }
    memset(&daemon, 0, sizeof(daemon));
    state.daemon = &daemon;
    state.broker = &daemon.broker;
    state.link = &idle;
    daemon.broker.max_open_sessions = core->config.max_open_sessions;
    daemon.core = core;
    daemon.send_capacity = REVERSE_OUTPUT_QUANTUM;
    daemon.send_buffer = (char *)malloc(daemon.send_capacity);
    if (daemon.send_buffer == NULL) {
        rex_error_set(err, REX_ERR_NOMEM, "exec send buffer allocation failed");
        return REX_ERR_NOMEM;
    }
    fill_hostname(&daemon);
    make_instance(&daemon);
    link_init(&links[0]);
    link_init(&links[1]);
    link_init(&idle);

    result = rex_net_listen(
        core->config.listen_host,
        core->config.listen_port,
        &listener,
        &bound_port,
        err
    );
    if (result != REX_OK) {
        rex_log_line line;
        rex_log_begin(&line, REX_LOG_ERROR, "direct", "listen failed");
        rex_log_str(&line, "host", core->config.listen_host);
        rex_log_uint(&line, "port", core->config.listen_port);
        rex_log_str(&line, "message", (err != NULL) ? err->message : "");
        rex_log_flush(core->port, &line);
        goto done;
    }
    {
        rex_log_line line;
        rex_log_begin(&line, REX_LOG_INFO, "direct", "listening");
        rex_log_str(&line, "host", core->config.listen_host);
        rex_log_uint(&line, "port", bound_port);
        rex_log_flush(core->port, &line);
    }

    for (;;) {
        rex_bool made_progress = REX_FALSE;
        rex_bool step_progress;
        rex_bool lost = REX_FALSE;
        rex_u64 now;

        if (core->stop_requested || rex_port_stop_requested(core->port)) {
            core->stop_reason = REX_STOP_SIGNAL;
            break;
        }
        now = rex_port_now_ms(core->port);

        {
            unsigned accepted = 0U;

            while (accepted < 4U) {
                rex_net *net = NULL;
                link_state *slot;

                result = rex_net_accept(listener, 0U, &net, err);
                if (result == REX_ERR_TIMEOUT) {
                    result = REX_OK;
                    break;
                }
                if (result != REX_OK) {
                    rex_log_line line;
                    rex_log_begin(&line, REX_LOG_ERROR, "direct", "accept failed");
                    rex_log_str(&line, "message", (err != NULL) ? err->message : "");
                    rex_log_flush(core->port, &line);
                    break;
                }
                ++accepted;
                if (daemon.broker.candidate_link != NULL) {
                    rex_log_line line;
                    rex_log_begin(&line, REX_LOG_WARN, "direct", "extra connection closed");
                    rex_log_flush(core->port, &line);
                    rex_net_close(net);
                    continue;
                }
                slot = (daemon.broker.active_link == &links[0])
                    ? &links[1]
                    : &links[0];
                link_init(slot);
                make_connection(&daemon, slot);
                slot->net = net;
                slot->handshake_deadline_ms = now + REVERSE_HANDSHAKE_TIMEOUT_MS;
                state.link = slot;
                result = rex_net_set_nonblocking(slot->net, err);
                if (result == REX_OK)
                    slot->mux = rex_yamux_create(REX_YAMUX_MODE_SERVER, NULL, err);
                if (result != REX_OK || slot->mux == NULL) {
                    rex_log_line line;
                    rex_log_begin(&line, REX_LOG_WARN, "direct", "candidate setup failed");
                    rex_log_str(
                        &line,
                        "message",
                        (err != NULL) ? err->message : ""
                    );
                    rex_log_flush(core->port, &line);
                    link_teardown(slot);
                    result = REX_OK;
                } else {
                    rex_log_line line;

                    daemon.broker.candidate_link = slot;
                    rex_log_begin(&line, REX_LOG_INFO, "direct", "candidate accepted");
                    rex_log_str(&line, "connection", slot->connection);
                    rex_log_flush(core->port, &line);
                }
            }
        }
        if (result != REX_OK)
            break;

        state.link = (daemon.broker.active_link != NULL)
            ? daemon.broker.active_link
            : &idle;
        result = process_port_events(core, &state, err);
        if (result != REX_OK)
            break;
        result = expire_timers(&state, rex_port_now_ms(core->port), err);
        if (result != REX_OK)
            break;
        result = flush_replies(&state, err);
        if (result != REX_OK)
            break;
        result = flush_sessions(&state, &step_progress, err);
        if (result != REX_OK)
            break;
        made_progress |= step_progress;
        result = flush_transfers(&state, &step_progress, err);
        if (result != REX_OK)
            break;
        made_progress |= step_progress;

        if (daemon.broker.candidate_link != NULL
            && daemon.broker.candidate_link->handshake_deadline_ms != 0U
            && rex_port_now_ms(core->port)
                >= daemon.broker.candidate_link->handshake_deadline_ms) {
            rex_log_line line;
            rex_log_begin(&line, REX_LOG_WARN, "direct", "candidate timed out");
            rex_log_str(
                &line,
                "connection",
                daemon.broker.candidate_link->connection
            );
            rex_log_flush(core->port, &line);
            drop_candidate_link(&state);
        }

        if (daemon.broker.active_link != NULL) {
            link_state *active = daemon.broker.active_link;
            direct_process_link(core, &state, active, &step_progress, &lost);
            made_progress |= step_progress;
            if (lost) {
                rex_log_line line;
                rex_log_begin(&line, REX_LOG_INFO, "direct", "active link lost");
                rex_log_str(&line, "connection", active->connection);
                rex_log_flush(core->port, &line);
                if (daemon.broker.active_link == active)
                    drop_active_link(&state);
                else
                    link_teardown(active);
            }
        }

        if (daemon.broker.candidate_link != NULL) {
            link_state *candidate = daemon.broker.candidate_link;
            direct_process_link(core, &state, candidate, &step_progress, &lost);
            made_progress |= step_progress;
            if (lost) {
                rex_log_line line;
                rex_log_begin(&line, REX_LOG_INFO, "direct", "candidate link lost");
                rex_log_str(&line, "connection", candidate->connection);
                rex_log_flush(core->port, &line);
                if (daemon.broker.candidate_link == candidate)
                    drop_candidate_link(&state);
                else
                    link_teardown(candidate);
            }
        }

        if (made_progress)
            continue;
        {
            rex_event event;

            state.link = (daemon.broker.active_link != NULL)
                ? daemon.broker.active_link
                : &idle;
            memset(&event, 0, sizeof(event));
            if (rex_port_wait_event(core->port, &event, REVERSE_WAIT_ACTIVE)) {
                result = handle_port_event(core, &state, &event, err);
                if (result != REX_OK)
                    break;
            }
        }
    }

    if (result != REX_OK && core->stop_reason == REX_STOP_NONE) {
        rex_log_line line;
        core->stop_reason = REX_STOP_ERROR;
        rex_log_begin(&line, REX_LOG_ERROR, "direct", "loop failed");
        rex_log_result(&line, result);
        rex_log_str(&line, "message", (err != NULL) ? err->message : "");
        rex_log_flush(core->port, &line);
    }
    if (core->stop_reason == REX_STOP_NONE)
        core->stop_reason = REX_STOP_SHUTDOWN;

done:
    if (listener != NULL)
        rex_net_close(listener);
    if (daemon.broker.active_link != NULL && daemon.broker.active_link->mux != NULL) {
        state.link = daemon.broker.active_link;
        drain_transport(&state, 200U);
    }
    shutdown_sessions(&state);
    link_teardown(&links[0]);
    link_teardown(&links[1]);
    link_teardown(&idle);
    free(daemon.send_buffer);
    return result;
}

rex_result rex_reverse_run(rex_core *core, rex_error *err)
{
    if (core == NULL || core->port == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid reverse core");
        return REX_ERR_INVALID;
    }
    if (core->config.daemon_id[0] == '\0' || core->config.target[0] == '\0') {
        rex_error_set(err, REX_ERR_INVALID, "target and daemon_id are required");
        return REX_ERR_INVALID;
    }
    if (core->config.connection_mode == REX_CONNECTION_DIRECT)
        return run_direct(core, err);
    return run_reverse(core, err);
}
