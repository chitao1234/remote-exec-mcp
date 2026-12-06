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
#include "rex/rex_runtime.h"
#include "rex/rex_time_raw.h"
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
#define REVERSE_TX_BATCH_BYTES (64U * 1024U)
#define REVERSE_INPUT_BUDGET 65536U
#define REVERSE_INPUT_SLACK (2U * REX_YAMUX_MAX_FRAME_DATA)
#define REVERSE_EVENT_BUDGET 256U
#define REVERSE_WAIT_ACTIVE 5U
#define REVERSE_WAIT_BUSY 1U
#define REVERSE_WAIT_IDLE 10U
#define REVERSE_PORT_BUDGET 64U
#define REVERSE_OUTPUT_QUANTUM (64U * 1024U)
/* Retained text must fit its largest UTF-8 code point atomically. */
#define REVERSE_MIN_REPLAY_BYTES 4U
#define REVERSE_HANDSHAKE_TIMEOUT_MS 10000U
#define REVERSE_CONNECT_TIMEOUT_MS 5000U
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
    EXEC_RETIRE_ABANDONING
} exec_retirement_phase;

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
    exec_retirement_phase phase;
    rex_time deadline;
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
    rex_time deadline;
    exec_session *session;
    rex_transfer *transfer;
} exec_stream;

struct exec_session {
    struct exec_session *next;
    exec_attachment attachment;
    rex_u64 token;
    rex_proc *proc;
    rex_time started;
    rex_time detached_since;
    char owner_broker_id[64];
    char id[32];
    rex_source *source;
    rex_time drain_deadline;
    exec_source_phase source_phase;
    rex_wire_SourceTerminal terminal;
    exec_retire retire;
};

static int session_has_terminal(const exec_session *session)
{
    return session->source_phase == EXEC_SOURCE_TERMINAL;
}

static int session_retiring(const exec_session *session)
{
    return session->retire.phase == EXEC_RETIRE_ABANDONING;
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
    rex_u16 protocol_minor;
    rex_buf tx;
    rex_size tx_offset;
    rex_time handshake_deadline;
    rex_time next_ping;
    rex_time ping_deadline;
    rex_u32 ping_value;
    rex_u32 missed_pongs;
    rex_bool ping_pending;
    rex_bool ping_queued;
    exec_stream streams[REVERSE_MAX_STREAMS];
    struct {
        rex_transfer *transfer;
        rex_u32 stream_id;
    } transfers[REVERSE_MAX_TRANSFERS];
    unsigned transfer_count;
};

static const char *active_connection_id(const broker_state *broker)
{
    return (broker->active_link != NULL) ? broker->active_link->connection : "";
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

static void log_session_event(
    daemon_state *daemon,
    rex_log_level level,
    const char *event,
    const exec_session *session
)
{
    rex_log_line line;

    REX_UNUSED(daemon);
    if (session == NULL)
        return;
    rex_log_begin(&line, level, "exec", event);
    rex_log_str(&line, "session", session->id);
    rex_log_uint(&line, "stream", session->attachment.stream_id);
    rex_log_flush(&line);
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
    return value.len == length && (length == 0U || memcmp(value.data, expected, length) == 0);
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
    seed = (unsigned long)rex_time_ms(rex_time_now()) + counter;
    snprintf(daemon->instance, sizeof(daemon->instance), "c89-inst-%07lu", seed % 10000000UL);
    for (index = 0U; index < 16U; ++index)
        daemon->instance_id.value[index] = (rex_u8)daemon->instance[index];
}

static void make_connection(daemon_state *daemon, link_state *link)
{
    static unsigned long counter;
    unsigned long seed;

    REX_UNUSED(daemon);
    ++counter;
    seed = (unsigned long)rex_time_ms(rex_time_now()) + counter;
    snprintf(
        link->connection,
        sizeof(link->connection),
        "c89-conn-%07lu",
        (seed ^ 0x5A5AUL) % 10000000UL
    );
}

static exec_stream *find_stream(link_state *link, rex_u32 id)
{
    unsigned index;

    if (link == NULL || id == 0U)
        return NULL;
    for (index = 0U; index < REVERSE_MAX_STREAMS; ++index) {
        if (link->streams[index].id == id)
            return &link->streams[index];
    }
    return NULL;
}

static exec_stream *open_stream(link_state *link, rex_u32 id)
{
    unsigned index;

    for (index = 0U; index < REVERSE_MAX_STREAMS; ++index) {
        exec_stream *stream = &link->streams[index];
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
    stream->deadline = rex_time_from_ms(0U);
    stream->session = NULL;
    stream->transfer = NULL;
}

static exec_session *find_session_by_token(broker_state *broker, rex_u64 token)
{
    exec_session *session;

    for (session = broker->sessions; session != NULL; session = session->next) {
        if (session->token == token && token != 0U)
            return session;
    }
    return NULL;
}

static exec_session *find_session_by_id(broker_state *broker, rex_str id)
{
    exec_session *session;

    for (session = broker->sessions; session != NULL; session = session->next) {
        if (str_equal(id, session->id))
            return session;
    }
    return NULL;
}

static int broker_allowed(const rex_config *config, rex_str broker_id)
{
    const char *list = config->allowed_brokers;

    if (config->expected_broker_id[0] != '\0' && !str_equal(broker_id, config->expected_broker_id))
        return 0;
    if (!config->allowed_brokers_set)
        return 1;
    if (list[0] == '\0')
        return 0;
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

static int session_owned_by_link(const link_state *link, const exec_session *session)
{
    return strcmp(session->owner_broker_id, link->broker_id) == 0;
}

static exec_session *find_owned_session(broker_state *broker, const link_state *link, rex_str id)
{
    exec_session *session = find_session_by_id(broker, id);

    return (session != NULL && session_owned_by_link(link, session)) ? session : NULL;
}

static unsigned session_count(broker_state *broker)
{
    unsigned count = 0U;
    exec_session *session;

    for (session = broker->sessions; session != NULL; session = session->next)
        ++count;
    return count;
}

static void release_output(exec_session *session)
{
    rex_source_discard(session->source);
    session->attachment.sent_offset = 0U;
}

static rex_source_view session_source(const exec_session *session)
{
    rex_source_view view;

    rex_source_read(session->source, 0U, NULL, 0U, &view);
    return view;
}

static void
remove_session(daemon_state *daemon, exec_session *session, exec_disposition disposition)
{
    exec_session **entry = &daemon->broker.sessions;
    link_state *link = daemon->broker.active_link;
    unsigned index;

    while (*entry != NULL) {
        if (*entry == session) {
            *entry = session->next;
            break;
        }
        entry = &(*entry)->next;
    }
    /* Only the active link can hold session references. Candidates accept
       control traffic until activation tears down the previous attachment. */
    for (index = 0U; link != NULL && index < REVERSE_MAX_STREAMS; ++index) {
        exec_stream *stream = &link->streams[index];
        if (stream->id != 0U && stream->session == session) {
            if (link->mux != NULL) {
                rex_result reset = rex_yamux_reset_stream(link->mux, stream->id, NULL);

                if (reset != REX_OK && reset != REX_ERR_CLOSED) {
                    rex_log_line line;

                    rex_log_begin(&line, REX_LOG_WARN, "reverse", "stream reset failed");
                    rex_log_uint(&line, "stream", stream->id);
                    rex_log_result(&line, reset);
                    rex_log_flush(&line);
                }
            }
            clear_stream(stream);
        }
    }
    if (daemon->broker.flush_cursor == session)
        daemon->broker.flush_cursor = session->next;
    log_session_event(daemon, REX_LOG_DEBUG, "session removed", session);
    release_output(session);
    if (session->proc != NULL) {
        if (disposition == EXEC_DISPOSE_TERMINATE
            || session_source(session).process == REX_PROCESS_WAIT_FAILED)
            rex_proc_release(session->proc);
        else
            rex_proc_release_retired(session->proc);
    }
    rex_source_release(session->source);
    free(session);
}

static void begin_bounded_abandon(
    daemon_state *daemon,
    exec_session *session,
    rex_time now,
    const char *reason,
    rex_log_level level
);

static void abandon_session(daemon_state *daemon, exec_session *session)
{
    rex_time now;

    /* Losing an attachment must not replace accepted retirement work or its
       deadline; release waiters still depend on that cleanup completing. */
    if (session == NULL || session_retiring(session))
        return;
    now = rex_time_now();
    reset_session_attachment(session, 0U);
    begin_bounded_abandon(daemon, session, now, "session abandoned", REX_LOG_DEBUG);
}

/* A lost output stream detaches only its delivery owner. The source and
   process stay alive so a later Resume can continue the same session. */
static void detach_session(daemon_state *daemon, exec_session *session)
{
    if (session == NULL || session_retiring(session))
        return;
    reset_session_attachment(session, 0U);
    if (rex_time_is_unset(session->detached_since))
        session->detached_since = rex_time_now();
    log_session_event(daemon, REX_LOG_DEBUG, "session detached", session);
}

static exec_session *create_session(daemon_state *daemon, rex_u32 stream_id, rex_error *err)
{
    rex_core *core = daemon->core;
    exec_session *session;
    rex_time now;
    unsigned long counter;

    if (session_count(&daemon->broker) >= daemon->broker.max_open_sessions) {
        rex_error_set(err, REX_ERR_CLOSED, "exec session limit reached");
        return NULL;
    }
    session = (exec_session *)calloc(1U, sizeof(*session));
    if (session == NULL) {
        rex_error_set(err, REX_ERR_NOMEM, "exec session allocation failed");
        return NULL;
    }
    counter = ++daemon->session_counter;
    now = rex_time_now();
    session->attachment.stream_id = stream_id;
    session->token = rex_time_ms(now) * 1000U + (counter % 1000U);
    if (session->token == 0U)
        session->token = 1U;
    if (rex_source_open(
            &session->source,
            core->loop,
            session->token,
            core->config.replay_window_bytes < REVERSE_MIN_REPLAY_BYTES
                ? REVERSE_MIN_REPLAY_BYTES
                : core->config.replay_window_bytes,
            err
        )
        != REX_OK) {
        free(session);
        return NULL;
    }
    session->started = now;
    session->source_phase = EXEC_SOURCE_RUNNING;
    session->retire.phase = EXEC_RETIRE_NONE;
    snprintf(
        session->id,
        sizeof(session->id),
        "c89s%07lu%08lu",
        (unsigned long)(rex_time_ms(now) % 10000000U),
        counter
    );
    session->next = daemon->broker.sessions;
    daemon->broker.sessions = session;
    log_session_event(daemon, REX_LOG_DEBUG, "session created", session);
    return session;
}

static rex_result write_envelope_stream(
    link_state *link,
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
            link->mux,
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
    link_state *link,
    rex_u32 stream_id,
    rex_message_kind kind,
    rex_buf *body,
    rex_error *err
)
{
    return write_envelope_stream(link, stream_id, kind, body, err);
}

/* A reply owns its encoded bytes until mux accepts them. Requests have
   already executed; retry delivery, never the operation that produced it. */
static rex_result flush_reply(link_state *link, exec_stream *stream, rex_error *err)
{
    rex_size accepted = 0U;
    rex_result result;

    if (!rex_yamux_has_stream(link->mux, stream->id)) {
        clear_stream(stream);
        return REX_OK;
    }
    result = rex_yamux_write_stream(
        link->mux,
        stream->id,
        stream->input.data,
        stream->input.len,
        &accepted,
        err
    );
    if (result == REX_ERR_AGAIN)
        return REX_OK;
    if (result != REX_OK)
        return result;
    if (accepted != stream->input.len) {
        rex_error_set(err, REX_ERR_IO, "yamux accepted a partial reply");
        return REX_ERR_IO;
    }
    result = rex_yamux_finish_stream(link->mux, stream->id, err);
    clear_stream(stream);
    return result;
}

static rex_result finish_reply_body(
    daemon_state *daemon,
    link_state *link,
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
    stream->deadline = rex_time_add(
        rex_time_now(),
        rex_duration_ms((rex_u64)(daemon->core->config.request_timeout_ms))
    );
    return flush_reply(link, stream, err);
}

static rex_result flush_replies(link_state *link, rex_error *err)
{
    unsigned index;

    if (link == NULL)
        return REX_OK;
    for (index = 0U; index < REVERSE_MAX_STREAMS; ++index) {
        exec_stream *stream = &link->streams[index];
        if (stream->id != 0U && stream->role == REVERSE_STREAM_REPLY) {
            rex_result result = flush_reply(link, stream, err);
            if (result != REX_OK)
                return result;
        }
    }
    return REX_OK;
}

static rex_result finish_stream_error(
    daemon_state *daemon,
    link_state *link,
    exec_stream *stream,
    const char *kind,
    const char *code,
    const char *message,
    rex_error *err
)
{
    rex_wire_ErrorReply error;
    rex_buf body;
    rex_result result;
    const rex_error_spec *spec = rex_error_spec_by_wire(code);

    memset(&error, 0, sizeof(error));
    /* The generated spec is the authority for known wire codes. The caller
       kind is only a fallback for codes the contract does not define. */
    error.kind = str_of(spec != NULL ? rex_error_kind_name(spec->kind) : kind);
    error.code = str_of(code);
    error.message = str_of(message);
    error.retryable = spec != NULL ? spec->retryable : REX_FALSE;
    rex_buf_init(&body);
    result = rex_wire_ErrorReply_write(&body, &error, link->protocol_minor, err);
    if (result == REX_OK)
        result = finish_reply_body(daemon, link, stream, REX_MSG_ERROR, &body, err);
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

static rex_result
transfer_finish_slot(link_state *link, unsigned slot, int finish_stream, rex_error *err)
{
    rex_transfer *transfer = link->transfers[slot].transfer;
    rex_u32 stream_id = link->transfers[slot].stream_id;
    rex_result result = REX_OK;

    if (transfer == NULL)
        return REX_OK;
    if (finish_stream && link->mux != NULL && stream_id != 0U)
        result = rex_yamux_finish_stream(link->mux, stream_id, err);
    {
        exec_stream *stream = find_stream(link, stream_id);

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

static rex_result transfer_abort_stream(link_state *link, rex_u32 stream_id, rex_error *err)
{
    unsigned index;

    for (index = 0U; index < REVERSE_MAX_TRANSFERS; ++index) {
        if (link->transfers[index].transfer != NULL
            && link->transfers[index].stream_id == stream_id)
            return transfer_finish_slot(link, index, 0, err);
    }
    /* Never free a borrowed stream pointer without its owning slot. The
       link owner still tears down every registered transfer on hard errors. */
    rex_error_set(err, REX_ERR_INTERNAL, "transfer stream has no owning slot");
    return REX_ERR_INTERNAL;
}

static rex_result
transfer_stream_failed(daemon_state *daemon, link_state *link, rex_u32 stream_id, rex_error *err)
{
    rex_log_line line;
    rex_result result;

    REX_UNUSED(daemon);
    rex_log_begin(&line, REX_LOG_WARN, "transfer", "stream failed");
    rex_log_uint(&line, "stream", stream_id);
    rex_log_str(&line, "message", err != NULL ? err->message : "");
    rex_log_flush(&line);
    /* An operation/encoding/send failure ends this transfer. If even RST
       cannot be queued, leave connection teardown to the link owner. */
    result = rex_yamux_reset_stream(link->mux, stream_id, err);
    {
        rex_result cleanup = transfer_abort_stream(link, stream_id, err);
        if (cleanup != REX_OK)
            return cleanup;
    }
    return result;
}

static rex_result
flush_transfers(daemon_state *daemon, link_state *link, rex_bool *made_progress, rex_error *err)
{
    unsigned index;
    rex_time now = rex_time_now();

    *made_progress = REX_FALSE;
    if (link == NULL)
        return REX_OK;
    for (index = 0U; index < REVERSE_MAX_TRANSFERS; ++index) {
        rex_transfer *transfer = link->transfers[index].transfer;
        rex_u32 transfer_stream = link->transfers[index].stream_id;
        rex_result result;

        if (transfer == NULL)
            continue;
        /* Input removes a reset mux stream before its RESET event is
           dispatched. Do not send pending transfer frames in that gap. */
        if (!rex_yamux_has_stream(link->mux, link->transfers[index].stream_id)) {
            result = transfer_finish_slot(link, index, 0, NULL);
            if (result != REX_OK) {
                rex_log_line line;

                rex_log_begin(&line, REX_LOG_WARN, "transfer", "slot cleanup failed");
                rex_log_uint(&line, "stream", transfer_stream);
                rex_log_result(&line, result);
                rex_log_flush(&line);
            }
            *made_progress = REX_TRUE;
            continue;
        }
        {
            exec_stream *stream = find_stream(link, link->transfers[index].stream_id);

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
                    result =
                        transfer_stream_failed(daemon, link, link->transfers[index].stream_id, err);
                    if (result != REX_OK)
                        return result;
                    *made_progress = REX_TRUE;
                    continue;
                }
                if (stream->input.len < before)
                    *made_progress = REX_TRUE;
            }
        }
        result = rex_transfer_flush(transfer, REVERSE_TRANSFER_FLUSH_BYTES, now, err);
        if (result != REX_OK) {
            result = transfer_stream_failed(daemon, link, link->transfers[index].stream_id, err);
            if (result != REX_OK)
                return result;
            *made_progress = REX_TRUE;
            continue;
        }
        if (rex_transfer_finished(transfer)) {
            result = transfer_finish_slot(link, index, 1, err);
            if (result != REX_OK)
                return result;
            *made_progress = REX_TRUE;
        }
    }
    return REX_OK;
}

static rex_result handle_transfer_open(
    daemon_state *daemon,
    link_state *link,
    exec_stream *stream,
    rex_view body,
    int importing,
    rex_error *err
)
{
    rex_core *core = daemon->core;
    rex_transfer_limits limits;
    rex_transfer_io io;
    rex_transfer *transfer = NULL;
    rex_result result;
    unsigned slot;
    unsigned index;

    if (link->transfer_count >= REVERSE_MAX_TRANSFERS)
        return finish_stream_error(
            daemon,
            link,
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
    memset(&io, 0, sizeof(io));
    io.ctx = link;
    io.send = transfer_send_link;
    io.window = transfer_window_link;
    rex_arena_reset(&link->arena);
    if (importing) {
        rex_wire_ImportOpen open;

        memset(&open, 0, sizeof(open));
        result = rex_wire_ImportOpen_decode(body, &open, &link->arena, link->protocol_minor, err);
        if (result == REX_OK)
            result = rex_transfer_import_open(
                &transfer,
                &io,
                stream->id,
                link->protocol_minor,
                core->config.daemon_id,
                daemon->instance,
                &open,
                &limits,
                err
            );
    } else {
        rex_wire_ExportOpen open;

        memset(&open, 0, sizeof(open));
        result = rex_wire_ExportOpen_decode(body, &open, &link->arena, link->protocol_minor, err);
        if (result == REX_OK)
            result = rex_transfer_export_open(
                &transfer,
                &io,
                stream->id,
                link->protocol_minor,
                core->config.daemon_id,
                daemon->instance,
                &open,
                &limits,
                err
            );
    }
    rex_arena_reset(&link->arena);
    if (result != REX_OK || transfer == NULL) {
        rex_log_line log;

        rex_log_begin(&log, REX_LOG_ERROR, "transfer", "open failed");
        rex_log_uint(&log, "stream", stream->id);
        rex_log_result(&log, result);
        rex_log_str(&log, "message", err != NULL ? err->message : "");
        rex_log_flush(&log);
        if (transfer != NULL)
            rex_transfer_free(transfer);
        if (result == REX_ERR_INVALID) {
            return finish_stream_error(
                daemon,
                link,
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
            daemon,
            link,
            stream,
            "internal",
            "internal_error",
            (err != NULL && err->message[0] != '\0') ? err->message
                                                     : "transfer initialization failed",
            err
        );
    }
    for (slot = 0U; slot < REVERSE_MAX_TRANSFERS; ++slot) {
        if (link->transfers[slot].transfer == NULL)
            break;
    }
    if (slot == REVERSE_MAX_TRANSFERS) {
        rex_transfer_free(transfer);
        return finish_stream_error(
            daemon,
            link,
            stream,
            "unavailable",
            "busy",
            "transfer capacity reached",
            err
        );
    }
    link->transfers[slot].transfer = transfer;
    link->transfers[slot].stream_id = stream->id;
    ++link->transfer_count;
    stream->role = REVERSE_STREAM_TRANSFER;
    stream->transfer = transfer;
    stream->deadline =
        rex_time_add(rex_time_now(), rex_duration_ms((rex_u64)(core->config.request_timeout_ms)));
    rex_transfer_touch(transfer, rex_time_now());
    for (index = 0U; index < REVERSE_MAX_STREAMS; ++index) {
        if (link->streams[index].id == stream->id) {
            link->streams[index].transfer = transfer;
            break;
        }
    }
    return REX_OK;
}

static rex_result
build_welcome(daemon_state *daemon, link_state *link, rex_buf *body, rex_error *err)
{
    rex_core *core = daemon->core;
    rex_wire_Welcome welcome;
    rex_buf tlv;
    rex_result result;
    rex_u8 major[2];

    memset(&welcome, 0, sizeof(welcome));
    welcome.protocol_minor = link->protocol_minor;
    welcome.daemon_id = str_of(core->config.daemon_id);
    welcome.instance_id = daemon->instance_id;
    welcome.connection_id = str_of(link->connection);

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
    welcome.metadata.daemon_instance_id.data = daemon->instance;
    welcome.metadata.daemon_instance_id.len = 16U;
    welcome.metadata.identity.daemon_version = str_of(REX_BUILD_VERSION);
    welcome.metadata.identity.hostname = str_of(daemon->hostname);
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
    result = rex_wire_Welcome_write(&tlv, &welcome, link->protocol_minor, err);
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

static rex_u32 remaining_timeout_ms(rex_time deadline)
{
    rex_u64 remaining = rex_duration_value(rex_time_remaining(rex_time_now(), deadline));

    if (remaining > REX_U64_C(0xFFFFFFFF))
        remaining = REX_U64_C(0xFFFFFFFF);
    return (rex_u32)remaining;
}

static rex_result
recv_exact(rex_net *net, void *data, rex_size len, rex_time deadline, rex_error *err)
{
    rex_u8 *bytes = (rex_u8 *)data;
    rex_size offset = 0U;

    while (offset < len) {
        rex_size got = 0U;
        rex_u32 remaining = remaining_timeout_ms(deadline);
        rex_result result;

        if (remaining == 0U) {
            rex_error_set(err, REX_ERR_TIMEOUT, "reverse registration timed out");
            return REX_ERR_TIMEOUT;
        }
        result = rex_net_recv(net, bytes + offset, len - offset, &got, remaining, err);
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

static rex_result
send_registration(daemon_state *daemon, link_state *link, rex_time deadline, rex_error *err)
{
    rex_core *core = daemon->core;
    rex_wire_ReverseRegistration registration;
    rex_buf tlv;
    rex_buf out;
    rex_u8 length[4];
    rex_u8 major[2];
    rex_size offset = 0U;
    rex_result result;

    memset(&registration, 0, sizeof(registration));
    registration.target = str_of(core->config.target);
    registration.daemon_instance_id.data = daemon->instance;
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
    while (result == REX_OK && offset < out.len) {
        rex_size sent = 0U;
        rex_u32 remaining = remaining_timeout_ms(deadline);

        if (remaining == 0U) {
            rex_error_set(err, REX_ERR_TIMEOUT, "reverse registration timed out");
            result = REX_ERR_TIMEOUT;
            break;
        }
        result = rex_net_send_partial(link->net, out.data + offset, out.len - offset, &sent, err);
        if (result == REX_ERR_AGAIN) {
            result = rex_net_wait_writable(link->net, remaining, err);
            if (result == REX_ERR_TIMEOUT) {
                rex_error_set(err, REX_ERR_TIMEOUT, "reverse registration timed out");
                break;
            }
            continue;
        }
        if (result != REX_OK)
            break;
        if (sent == 0U) {
            rex_error_set(err, REX_ERR_CLOSED, "reverse registration send closed");
            result = REX_ERR_CLOSED;
            break;
        }
        offset += sent;
    }
    rex_buf_free(&out);
    return result;
}

static rex_result
recv_registration_ack(daemon_state *daemon, link_state *link, rex_time deadline, rex_error *err)
{
    rex_u8 preface[10] = {0};
    rex_u8 length_bytes[4];
    rex_u8 *payload;
    rex_u32 length;
    rex_u16 major;
    rex_wire_ReverseRegistrationAck ack;
    rex_result result;

    REX_UNUSED(daemon);
    result = recv_exact(link->net, preface, sizeof(preface), deadline, err);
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
    result = recv_exact(link->net, length_bytes, sizeof(length_bytes), deadline, err);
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
    result = recv_exact(link->net, payload, (rex_size)length, deadline, err);
    if (result == REX_OK) {
        rex_arena_reset(&link->arena);
        memset(&ack, 0, sizeof(ack));
        result = rex_wire_ReverseRegistrationAck_decode(
            view_of(payload, (rex_size)length),
            &ack,
            &link->arena,
            0U,
            err
        );
        if (result == REX_OK && !ack.accepted) {
            rex_error_set(err, REX_ERR_INVALID, "reverse registration was rejected");
            result = REX_ERR_INVALID;
        }
        rex_arena_reset(&link->arena);
    }
    free(payload);
    return result;
}

static void link_teardown(link_state *link);
static void link_invalidate(link_state *link);
static void link_close(link_state *link);
static void detach_sessions(daemon_state *daemon, rex_time now);
static void reattach_owned_sessions(daemon_state *daemon, link_state *link);

static void disconnect_link(daemon_state *daemon, link_state *link)
{
    if (daemon->broker.active_link == link) {
        detach_sessions(daemon, rex_time_now());
        daemon->broker.active_link = NULL;
    }
    if (daemon->broker.candidate_link == link)
        daemon->broker.candidate_link = NULL;
    link_teardown(link);
}

static void expire_direct_candidate(daemon_state *daemon, rex_time now)
{
    link_state *candidate = daemon->broker.candidate_link;
    rex_log_line line;

    if (candidate == NULL || rex_time_is_unset(candidate->handshake_deadline)
        || !rex_time_reached(now, candidate->handshake_deadline))
        return;
    rex_log_begin(&line, REX_LOG_WARN, "direct", "candidate timed out");
    rex_log_str(&line, "connection", candidate->connection);
    rex_log_flush(&line);
    disconnect_link(daemon, candidate);
}

static int link_is_candidate(daemon_state *daemon, link_state *link)
{
    return daemon->core->config.connection_mode == REX_CONNECTION_DIRECT
           && daemon->broker.candidate_link == link;
}

static rex_result flush_control_reply(daemon_state *daemon, link_state *link, rex_error *err)
{
    link_state *previous = NULL;
    rex_result result;
    rex_size accepted = 0U;
    rex_message_kind kind = link->control_reply_kind;
    int direct = daemon->core->config.connection_mode == REX_CONNECTION_DIRECT;

    if (kind == 0)
        return REX_OK;
    /* A candidate may have waited while the old active connection changed. */
    if (kind == REX_MSG_ACTIVATED && direct) {
        if (daemon->broker.candidate_link != link
            || strcmp(link->observed_connection, active_connection_id(&daemon->broker)) != 0) {
            rex_error_set(err, REX_ERR_INVALID, "candidate activation became stale");
            return REX_ERR_INVALID;
        }
        previous = daemon->broker.active_link;
    }
    result = rex_yamux_write_stream(
        link->mux,
        link->control_id,
        link->control_reply.data,
        link->control_reply.len,
        &accepted,
        err
    );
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
            disconnect_link(daemon, previous);
        }
        if (direct) {
            daemon->broker.active_link = link;
            daemon->broker.candidate_link = NULL;
        }
        link->state = REVERSE_DONE;
        reattach_owned_sessions(daemon, link);
        link->next_ping = rex_time_add(
            rex_time_now(),
            rex_duration_ms(daemon->core->config.liveness_interval_ms)
        );
        link->ping_deadline = rex_time_from_ms(0U);
        link->ping_value = 0U;
        link->missed_pongs = 0U;
        link->ping_pending = REX_FALSE;
        link->ping_queued = REX_FALSE;
        {
            rex_log_line line;
            rex_log_begin(&line, REX_LOG_INFO, "reverse", "ready");
            rex_log_str(&line, "connection", link->connection);
            rex_log_flush(&line);
        }
    }
    return REX_OK;
}

static rex_result queue_control_reply(
    daemon_state *daemon,
    link_state *link,
    rex_message_kind kind,
    const rex_buf *body,
    rex_error *err
)
{
    rex_result result =
        rex_envelope_encode(&link->control_reply, kind, view_of(body->data, body->len), err);
    if (result != REX_OK)
        return result;
    link->control_reply_kind = kind;
    return flush_control_reply(daemon, link, err);
}

static rex_result
handle_hello(daemon_state *daemon, link_state *link, rex_view body, rex_error *err)
{
    rex_core *core = daemon->core;
    rex_wire_Hello hello;
    rex_buf welcome;
    rex_result result;
    rex_u16 major;
    rex_u16 min_minor;
    rex_u16 max_minor;

    if (body.len < 10U || memcmp(body.data, REX_PROTOCOL_MAGIC, 8U) != 0) {
        rex_error_set(err, REX_ERR_INVALID, "invalid hello preface");
        return REX_ERR_INVALID;
    }
    major = (rex_u16)body.data[8] | (rex_u16)((rex_u16)body.data[9] << 8U);
    if (major != REX_PROTOCOL_MAJOR) {
        rex_error_set(err, REX_ERR_INVALID, "unsupported protocol major");
        return REX_ERR_INVALID;
    }
    rex_arena_reset(&link->arena);
    memset(&hello, 0, sizeof(hello));
    result = rex_wire_Hello_decode(
        view_of(body.data + 10U, body.len - 10U),
        &hello,
        &link->arena,
        0U,
        err
    );
    if (result != REX_OK)
        return result;
    min_minor = REX_MAX(hello.min_minor, REX_PROTOCOL_MIN_MINOR);
    max_minor = REX_MIN(hello.max_minor, REX_PROTOCOL_MAX_MINOR);
    if (min_minor > max_minor) {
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
    if (hello.broker_id.len >= sizeof(link->broker_id)) {
        rex_error_set(err, REX_ERR_INVALID, "broker identity is too long");
        return REX_ERR_INVALID;
    }
    link->protocol_minor = max_minor;
    memcpy(link->broker_id, hello.broker_id.data, hello.broker_id.len);
    link->broker_id[hello.broker_id.len] = '\0';
    if (core->config.connection_mode == REX_CONNECTION_DIRECT) {
        snprintf(
            link->observed_connection,
            sizeof(link->observed_connection),
            "%s",
            active_connection_id(&daemon->broker)
        );
    }
    result = build_welcome(daemon, link, &welcome, err);
    if (result == REX_OK) {
        result = queue_control_reply(daemon, link, REX_MSG_WELCOME, &welcome, err);
        rex_buf_free(&welcome);
    }
    rex_arena_reset(&link->arena);
    return result;
}

static rex_result
handle_activate(daemon_state *daemon, link_state *link, rex_view body, rex_error *err)
{
    rex_core *core = daemon->core;
    rex_wire_Activate activate;
    rex_wire_Activated activated;
    rex_buf reply;
    rex_result result;
    int direct = core->config.connection_mode == REX_CONNECTION_DIRECT;

    rex_arena_reset(&link->arena);
    memset(&activate, 0, sizeof(activate));
    result = rex_wire_Activate_decode(body, &activate, &link->arena, link->protocol_minor, err);
    if (result != REX_OK)
        return result;
    if (!str_equal(activate.connection_id, link->connection)) {
        rex_error_set(err, REX_ERR_INVALID, "activation connection id mismatch");
        return REX_ERR_INVALID;
    }
    if (direct && daemon->broker.candidate_link != link) {
        rex_error_set(err, REX_ERR_INVALID, "activation is not for a candidate link");
        return REX_ERR_INVALID;
    }
    if (direct && strcmp(link->observed_connection, active_connection_id(&daemon->broker)) != 0) {
        rex_error_set(err, REX_ERR_INVALID, "candidate observed a stale active connection");
        return REX_ERR_INVALID;
    }
    memset(&activated, 0, sizeof(activated));
    activated.connection_id = str_of(link->connection);
    rex_buf_init(&reply);
    result = rex_wire_Activated_write(&reply, &activated, link->protocol_minor, err);
    if (result == REX_OK)
        result = queue_control_reply(daemon, link, REX_MSG_ACTIVATED, &reply, err);
    rex_buf_free(&reply);
    rex_arena_reset(&link->arena);
    return result;
}

static rex_result process_control(daemon_state *daemon, link_state *link, rex_error *err)
{
    rex_core *core = daemon->core;
    for (;;) {
        rex_message_kind kind;
        rex_view body;
        rex_size consumed;
        rex_envelope_status status;
        rex_result result;

        if (link->control_reply_kind != 0)
            return REX_OK;
        status = rex_envelope_decode_limited(
            view_of(link->control_input.data, link->control_input.len),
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
        if (kind == REX_MSG_HELLO && link->state == REVERSE_WAIT_HELLO) {
            result = handle_hello(daemon, link, body, err);
        } else if (kind == REX_MSG_ACTIVATE && link->state == REVERSE_WAIT_ACTIVATE) {
            result = handle_activate(daemon, link, body, err);
        } else if (kind == REX_MSG_ERROR) {
            rex_error_set(err, REX_ERR_INVALID, "peer rejected the handshake");
            result = REX_ERR_INVALID;
        } else {
            rex_error_set(err, REX_ERR_INVALID, "unexpected control message");
            result = REX_ERR_INVALID;
        }
        if (result != REX_OK)
            return result;
        rex_buf_consume(&link->control_input, consumed);
    }
}

static rex_result
send_exec_opened(daemon_state *daemon, link_state *link, exec_session *session, rex_error *err)
{
    rex_wire_ExecControlResponse response;
    rex_buf body;
    rex_result result;

    memset(&response, 0, sizeof(response));
    response.daemon_session_id = str_of(session->id);
    response.daemon_instance_id.data = daemon->instance;
    response.daemon_instance_id.len = 16U;
    rex_buf_init(&body);
    result = rex_wire_ExecControlResponse_write(&body, &response, link->protocol_minor, err);
    if (result == REX_OK)
        result = send_message(link, session->attachment.stream_id, REX_MSG_EXEC_OPENED, &body, err);
    rex_buf_free(&body);
    return result;
}

static rex_result send_exec_response(
    daemon_state *daemon,
    link_state *link,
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
    response.daemon_instance_id.data = daemon->instance;
    response.daemon_instance_id.len = 16U;
    rex_buf_init(&body);
    result = rex_wire_ExecControlResponse_write(&body, &response, link->protocol_minor, err);
    if (result == REX_OK)
        result = finish_reply_body(daemon, link, stream, REX_MSG_EXEC_WRITE_RESPONSE, &body, err);
    rex_buf_free(&body);
    return result;
}

static void fail_stream(link_state *link, exec_stream *stream)
{
    if (stream->id != 0U) {
        rex_result reset = rex_yamux_reset_stream(link->mux, stream->id, NULL);

        if (reset != REX_OK && reset != REX_ERR_CLOSED) {
            rex_log_line line;

            rex_log_begin(&line, REX_LOG_WARN, "reverse", "stream reset failed");
            rex_log_uint(&line, "stream", stream->id);
            rex_log_result(&line, reset);
            rex_log_flush(&line);
        }
    }
    clear_stream(stream);
}

static rex_result handle_exec_open(
    daemon_state *daemon,
    link_state *link,
    exec_stream *stream,
    rex_view body,
    rex_error *err
)
{
    rex_core *core = daemon->core;
    rex_wire_ExecOpen open;
    rex_wire_ExecStartRequest *request;
    rex_spawn_req spawn;
    exec_session *session;
    rex_proc *proc = NULL;
    rex_result result;

    rex_arena_reset(&link->arena);
    memset(&open, 0, sizeof(open));
    result = rex_wire_ExecOpen_decode(body, &open, &link->arena, link->protocol_minor, err);
    if (result != REX_OK) {
        rex_arena_reset(&link->arena);
        return finish_stream_error(
            daemon,
            link,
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
        rex_source_view view;
        exec_stream *previous;
        rex_u8 first;

        session = find_owned_session(&daemon->broker, link, attach->daemon_session_id);
        if (session == NULL) {
            rex_arena_reset(&link->arena);
            return finish_stream_error(
                daemon,
                link,
                stream,
                "not_found",
                "unknown_session",
                "Unknown daemon session",
                err
            );
        }
        if (session_retiring(session)) {
            rex_arena_reset(&link->arena);
            return finish_stream_error(
                daemon,
                link,
                stream,
                "conflict",
                "exec_session_closing",
                "exec session is closing",
                err
            );
        }
        from_offset = attach->from_offset;
        if (rex_source_read(session->source, from_offset, &first, 1U, &view) != 0U
            && (first & 0xC0U) == 0x80U) {
            rex_arena_reset(&link->arena);
            return finish_stream_error(
                daemon,
                link,
                stream,
                "invalid_input",
                "bad_request",
                "exec resume offset is inside a UTF-8 character",
                err
            );
        }
        previous =
            (session->attachment.stream_id != 0U && session->attachment.stream_id != stream->id)
                ? find_stream(link, session->attachment.stream_id)
                : NULL;
        if (previous != NULL) {
            rex_result reset = rex_yamux_reset_stream(link->mux, previous->id, NULL);

            if (reset != REX_OK && reset != REX_ERR_CLOSED) {
                rex_log_line line;

                rex_log_begin(&line, REX_LOG_WARN, "reverse", "stream reset failed");
                rex_log_uint(&line, "stream", previous->id);
                rex_log_result(&line, reset);
                rex_log_flush(&line);
            }
            clear_stream(previous);
        }
        if (from_offset > view.next_offset)
            from_offset = view.next_offset;
        rex_arena_reset(&link->arena);
        reset_session_attachment(session, stream->id);
        session->attachment.takeover = 1;
        session->detached_since = rex_time_from_ms(0U);
        session->attachment.sent_offset = from_offset;
        {
            rex_result submit = rex_source_submit(session->source, from_offset);

            if (submit != REX_OK) {
                rex_log_line line;

                rex_log_begin(&line, REX_LOG_WARN, "exec", "resume submit failed");
                rex_log_str(&line, "session", session->id);
                rex_log_uint(&line, "offset", (unsigned long)from_offset);
                rex_log_result(&line, submit);
                rex_log_flush(&line);
                return submit;
            }
        }
        stream->role = REVERSE_STREAM_EXEC;
        stream->session = session;
        stream->deadline = rex_time_add(
            rex_time_now(),
            rex_duration_ms((rex_u64)(core->config.request_timeout_ms))
        );
        log_session_event(daemon, REX_LOG_DEBUG, "session resumed", session);
        return REX_OK;
    }
    if (open.kind != REX_WIRE_EXEC_OPEN_KIND_START) {
        rex_arena_reset(&link->arena);
        return finish_stream_error(
            daemon,
            link,
            stream,
            "invalid_input",
            "bad_request",
            "unknown exec open kind",
            err
        );
    }
    request = &open.value.as_start;
    if (request->tty) {
        rex_arena_reset(&link->arena);
        return finish_stream_error(
            daemon,
            link,
            stream,
            "unsupported",
            "tty_unsupported",
            "PTY sessions are not supported",
            err
        );
    }
    session = create_session(daemon, stream->id, err);
    if (session == NULL) {
        rex_arena_reset(&link->arena);
        return finish_stream_error(
            daemon,
            link,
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
                      : (core->config.default_shell[0] != '\0' ? core->config.default_shell : NULL);
    spawn.login = request->has_login && request->login;
    spawn.workdir = request->has_workdir
                        ? request->workdir.data
                        : (core->config.workdir[0] != '\0' ? core->config.workdir : NULL);
    spawn.spawn_timeout_ms = core->config.spawn_timeout_ms;
    spawn.source = session->source;
    result = rex_spawn(core->spawner, &core->blocks, &spawn, session->token, &proc, err);
    rex_arena_reset(&link->arena);
    if (result != REX_OK) {
        int invalid = (result == REX_ERR_INVALID);
        int timed_out = (result == REX_ERR_TIMEOUT);
        remove_session(daemon, session, EXEC_DISPOSE_TERMINATE);
        if (result == REX_ERR_INTERRUPTED)
            return REX_ERR_INTERRUPTED;
        return finish_stream_error(
            daemon,
            link,
            stream,
            invalid ? "invalid_input" : (timed_out ? "timeout" : "internal"),
            invalid ? "bad_request" : (timed_out ? "request_timeout" : "internal_error"),
            err->message,
            err
        );
    }
    session->proc = proc;
    snprintf(session->owner_broker_id, sizeof(session->owner_broker_id), "%s", link->broker_id);
    stream->deadline =
        rex_time_add(rex_time_now(), rex_duration_ms((rex_u64)(core->config.request_timeout_ms)));
    stream->role = REVERSE_STREAM_EXEC;
    stream->session = session;
    result = send_exec_opened(daemon, link, session, err);
    if (result == REX_ERR_AGAIN)
        return REX_OK;
    if (result != REX_OK) {
        remove_session(daemon, session, EXEC_DISPOSE_TERMINATE);
        fail_stream(link, stream);
        return result;
    }
    session->attachment.opened = 1;
    return REX_OK;
}

static rex_result send_exec_control_reply(
    daemon_state *daemon,
    link_state *link,
    exec_stream *stream,
    rex_message_kind kind,
    rex_error *err
)
{
    rex_buf reply;
    rex_result result;

    rex_buf_init(&reply);
    result = finish_reply_body(daemon, link, stream, kind, &reply, err);
    rex_buf_free(&reply);
    return result;
}

static rex_result finish_session_retire(
    daemon_state *daemon,
    exec_session *session,
    const char *reason,
    rex_error *err
)
{
    link_state *link = daemon->broker.active_link;
    exec_stream *waiters[REVERSE_MAX_STREAMS];
    unsigned count = 0U;
    unsigned index;
    rex_result result = REX_OK;

    /* The active link owns requests; the session owns accepted cleanup.
       Unlink its waiters before remove_session resets the source streams.
       These fixed-table slots stay valid throughout this synchronous turn. */
    for (index = 0U; link != NULL && index < REVERSE_MAX_STREAMS; ++index) {
        exec_stream *stream = &link->streams[index];

        if (stream->id != 0U && stream->role == REVERSE_STREAM_RELEASE_WAIT
            && stream->session == session) {
            stream->session = NULL;
            waiters[count++] = stream;
        }
    }
    log_session_event(daemon, REX_LOG_DEBUG, reason, session);
    remove_session(daemon, session, EXEC_DISPOSE_RETIRED);
    for (index = 0U; index < count; ++index) {
        result = send_exec_control_reply(daemon, link, waiters[index], REX_MSG_EXEC_RELEASED, err);
        if (result != REX_OK)
            return result;
    }
    return REX_OK;
}

static rex_result handle_exec_release(
    daemon_state *daemon,
    link_state *link,
    exec_stream *stream,
    rex_view body,
    rex_error *err
)
{
    rex_wire_ExecRelease release;
    exec_session *session;
    rex_result result;
    int finish_now;

    rex_arena_reset(&link->arena);
    memset(&release, 0, sizeof(release));
    result = rex_wire_ExecRelease_decode(body, &release, &link->arena, link->protocol_minor, err);
    if (result != REX_OK) {
        rex_arena_reset(&link->arena);
        return finish_stream_error(
            daemon,
            link,
            stream,
            "invalid_input",
            "bad_request",
            "invalid exec control body",
            err
        );
    }
    if (release.mode.kind != REX_WIRE_EXEC_RELEASE_MODE_KIND_COMMITTED
        && release.mode.kind != REX_WIRE_EXEC_RELEASE_MODE_KIND_ABANDON) {
        rex_arena_reset(&link->arena);
        return finish_stream_error(
            daemon,
            link,
            stream,
            "invalid_input",
            "bad_request",
            "unknown exec release mode",
            err
        );
    }
    session = find_session_by_id(&daemon->broker, release.daemon_session_id);
    if (session == NULL) {
        stream->role = REVERSE_STREAM_REQUEST;
        rex_arena_reset(&link->arena);
        return send_exec_control_reply(daemon, link, stream, REX_MSG_EXEC_RELEASED, err);
    }
    if (!session_owned_by_link(link, session)) {
        rex_arena_reset(&link->arena);
        return finish_stream_error(
            daemon,
            link,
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
            rex_arena_reset(&link->arena);
            return finish_stream_error(
                daemon,
                link,
                stream,
                "not_found",
                "unknown_session",
                "Unknown daemon session",
                err
            );
        }
        if (!session_has_terminal(session)
            || session->terminal.outcome.kind != REX_WIRE_SOURCE_OUTCOME_KIND_EXITED
            || session->terminal.final_offset != release.mode.value.as_committed) {
            rex_arena_reset(&link->arena);
            return finish_stream_error(
                daemon,
                link,
                stream,
                "invalid_input",
                "bad_request",
                "release does not match committed source terminal",
                err
            );
        }
        log_session_event(daemon, REX_LOG_DEBUG, "session release", session);
        remove_session(daemon, session, EXEC_DISPOSE_RETIRED);
        rex_arena_reset(&link->arena);
        return send_exec_control_reply(daemon, link, stream, REX_MSG_EXEC_RELEASED, err);
    }
    stream->role = REVERSE_STREAM_RELEASE_WAIT;
    stream->session = session;
    if (session_retiring(session)) {
        rex_arena_reset(&link->arena);
        return REX_OK;
    }
    finish_now =
        (session->source_phase == EXEC_SOURCE_TERMINAL
         || session->source_phase == EXEC_SOURCE_EXITED);
    session->retire.phase = EXEC_RETIRE_ABANDONING;
    session->retire.deadline = rex_time_from_ms(0U);
    session->drain_deadline = rex_time_from_ms(0U);
    release_output(session);
    log_session_event(daemon, REX_LOG_DEBUG, "session abandon", session);
    if (finish_now) {
        rex_arena_reset(&link->arena);
        return finish_session_retire(daemon, session, "session abandoned", err);
    }
    if (session->proc != NULL)
        rex_proc_kill(session->proc);
    session->retire.deadline =
        rex_time_add(rex_time_now(), rex_duration_ms(daemon->core->config.abandon_timeout_ms));
    rex_arena_reset(&link->arena);
    return REX_OK;
}

static rex_result handle_exec_stop(
    daemon_state *daemon,
    link_state *link,
    exec_stream *stream,
    rex_view body,
    rex_error *err
)
{
    rex_wire_ExecStop stop;
    exec_session *session;
    rex_result result;

    rex_arena_reset(&link->arena);
    memset(&stop, 0, sizeof(stop));
    result = rex_wire_ExecStop_decode(body, &stop, &link->arena, link->protocol_minor, err);
    if (result != REX_OK) {
        rex_arena_reset(&link->arena);
        return finish_stream_error(
            daemon,
            link,
            stream,
            "invalid_input",
            "bad_request",
            "invalid exec control body",
            err
        );
    }
    session = find_owned_session(&daemon->broker, link, stop.daemon_session_id);
    if (session == NULL) {
        rex_arena_reset(&link->arena);
        return finish_stream_error(
            daemon,
            link,
            stream,
            "not_found",
            "unknown_session",
            "Unknown daemon session",
            err
        );
    }
    stream->role = REVERSE_STREAM_REQUEST;
    if (session_retiring(session)) {
        rex_arena_reset(&link->arena);
        return finish_stream_error(
            daemon,
            link,
            stream,
            "not_found",
            "unknown_session",
            "Unknown daemon session",
            err
        );
    }
    log_session_event(daemon, REX_LOG_DEBUG, "session stop", session);
    if (session->source_phase == EXEC_SOURCE_RUNNING)
        session->source_phase = EXEC_SOURCE_STOPPING;
    if (session->proc != NULL && session->source_phase == EXEC_SOURCE_STOPPING)
        rex_proc_kill(session->proc);
    rex_arena_reset(&link->arena);
    return send_exec_control_reply(daemon, link, stream, REX_MSG_EXEC_STOPPED, err);
}

static rex_result handle_exec_write_start(
    daemon_state *daemon,
    link_state *link,
    exec_stream *stream,
    rex_view body,
    rex_error *err
)
{
    rex_wire_ExecWriteStart start;
    exec_session *session;
    rex_result result;

    rex_arena_reset(&link->arena);
    memset(&start, 0, sizeof(start));
    result = rex_wire_ExecWriteStart_decode(body, &start, &link->arena, link->protocol_minor, err);
    if (result != REX_OK) {
        rex_arena_reset(&link->arena);
        return finish_stream_error(
            daemon,
            link,
            stream,
            "invalid_input",
            "bad_request",
            "invalid ExecWriteStart body",
            err
        );
    }
    session = find_owned_session(&daemon->broker, link, start.daemon_session_id);
    if (session == NULL || session->proc == NULL || session_retiring(session)) {
        rex_arena_reset(&link->arena);
        return finish_stream_error(
            daemon,
            link,
            stream,
            "not_found",
            "unknown_session",
            "Unknown daemon session",
            err
        );
    }
    if (start.content_bytes != 0U || start.has_pty_size) {
        if (session->source_phase == EXEC_SOURCE_STOPPING) {
            rex_arena_reset(&link->arena);
            return finish_stream_error(
                daemon,
                link,
                stream,
                "conflict",
                "exec_session_closing",
                "exec session is closing",
                err
            );
        }
        if (session->source_phase == EXEC_SOURCE_EXITED
            || session->source_phase == EXEC_SOURCE_TERMINAL) {
            rex_arena_reset(&link->arena);
            return finish_stream_error(
                daemon,
                link,
                stream,
                "conflict",
                "exec_session_exited",
                "exec session has exited",
                err
            );
        }
    }
    if (start.has_pty_size) {
        rex_arena_reset(&link->arena);
        return finish_stream_error(
            daemon,
            link,
            stream,
            "unsupported",
            "tty_unsupported",
            "PTY resize requires a tty session",
            err
        );
    }
    stream->role = REVERSE_STREAM_INPUT;
    stream->session = session;
    stream->deadline = rex_time_add(
        rex_time_now(),
        rex_duration_ms((rex_u64)(daemon->core->config.request_timeout_ms))
    );
    stream->content_bytes = start.content_bytes;
    stream->received = 0U;
    stream->interrupt_len = 0U;
    stream->input_rejected = 0;
    if (start.content_bytes != 0U && start.content_bytes != 1U && start.content_bytes != 2U
        && start.content_bytes != 6U) {
        stream->input_rejected = 1;
    }
    rex_arena_reset(&link->arena);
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
    return strcmp(lower, "^c") == 0 || strcmp(lower, "ctrl+c") == 0 || strcmp(lower, "ctrl-c") == 0;
}

static rex_result
process_stream_input(daemon_state *daemon, link_state *link, exec_stream *stream, rex_error *err)
{
    rex_core *core = daemon->core;
    rex_result result = REX_OK;

    for (;;) {
        if (stream->id == 0U || stream->role == REVERSE_STREAM_REPLY)
            return REX_OK;
        if (stream->role == REVERSE_STREAM_TRANSFER) {
            rex_result result = rex_transfer_process(
                stream->transfer,
                &stream->input,
                REVERSE_TRANSFER_FRAMES_PER_TURN,
                rex_time_now(),
                err
            );

            if (result != REX_OK)
                return transfer_stream_failed(daemon, link, stream->id, err);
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
                    daemon,
                    link,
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
                    memcpy(stream->interrupt_data + stream->interrupt_len, body.data, body.len);
                    stream->interrupt_len += body.len;
                }
            }
            stream->received += (rex_u64)body.len;
            rex_buf_consume(&stream->input, consumed);
            continue;
        }
        if (stream->role == REVERSE_STREAM_REQUEST || stream->role == REVERSE_STREAM_RELEASE_WAIT)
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
                    daemon,
                    link,
                    stream,
                    "invalid_input",
                    "bad_request",
                    "invalid exec stream envelope",
                    err
                );
            }
            if (stream->role == REVERSE_STREAM_UNKNOWN) {
                if (kind == REX_MSG_EXEC_OPEN) {
                    result = handle_exec_open(daemon, link, stream, body, err);
                    if (result != REX_OK)
                        return result;
                } else if (kind == REX_MSG_EXEC_STOP) {
                    result = handle_exec_stop(daemon, link, stream, body, err);
                    if (result != REX_OK)
                        return result;
                } else if (kind == REX_MSG_EXEC_RELEASE) {
                    result = handle_exec_release(daemon, link, stream, body, err);
                    if (result != REX_OK)
                        return result;
                } else if (kind == REX_MSG_EXEC_WRITE_START) {
                    result = handle_exec_write_start(daemon, link, stream, body, err);
                    if (result != REX_OK)
                        return result;
                } else if (kind == REX_MSG_EXPORT_OPEN) {
                    result = handle_transfer_open(daemon, link, stream, body, 0, err);
                    if (result != REX_OK)
                        return result;
                } else if (kind == REX_MSG_IMPORT_OPEN) {
                    result = handle_transfer_open(daemon, link, stream, body, 1, err);
                    if (result != REX_OK)
                        return result;
                } else {
                    return finish_stream_error(
                        daemon,
                        link,
                        stream,
                        "invalid_input",
                        "bad_request",
                        "unexpected exec stream message",
                        err
                    );
                }
            } else if (stream->role == REVERSE_STREAM_EXEC) {
                if (kind == REX_MSG_EXEC_TAKEOVER) {
                    stream->deadline = rex_time_from_ms(0U);
                    if (stream->session != NULL)
                        stream->session->attachment.takeover = 1;
                } else if (kind != REX_MSG_EXEC_PROGRESS) {
                    return finish_stream_error(
                        daemon,
                        link,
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

static rex_result
finish_input_stream(daemon_state *daemon, link_state *link, exec_stream *stream, rex_error *err)
{
    rex_result result;
    exec_session *session = stream->session;

    if (session == NULL || session->proc == NULL || session_retiring(session)) {
        return finish_stream_error(
            daemon,
            link,
            stream,
            "not_found",
            "unknown_session",
            "Unknown daemon session",
            err
        );
    }
    if (session->source_phase == EXEC_SOURCE_STOPPING && stream->content_bytes != 0U) {
        return finish_stream_error(
            daemon,
            link,
            stream,
            "conflict",
            "exec_session_closing",
            "exec session is closing",
            err
        );
    }
    if (stream->received != stream->content_bytes) {
        return finish_stream_error(
            daemon,
            link,
            stream,
            "invalid_input",
            "bad_request",
            "exec input length does not match content_bytes",
            err
        );
    }
    if (stream->input_rejected) {
        return finish_stream_error(
            daemon,
            link,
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
                daemon,
                link,
                stream,
                "invalid_input",
                "invalid_non_pty_input",
                "non-PTY stdin only accepts an interrupt command",
                err
            );
        }
        rex_proc_interrupt(session->proc);
    }
    result = send_exec_response(daemon, link, stream, session->id, err);
    return result;
}

static rex_result
process_stream_closed(daemon_state *daemon, link_state *link, exec_stream *stream, rex_error *err)
{
    if (stream->role == REVERSE_STREAM_REPLY || stream->role == REVERSE_STREAM_RELEASE_WAIT)
        return REX_OK;
    if (stream->role == REVERSE_STREAM_INPUT)
        return finish_input_stream(daemon, link, stream, err);
    if (stream->role == REVERSE_STREAM_TRANSFER) {
        return transfer_abort_stream(link, stream->id, err);
    }
    if (stream->role == REVERSE_STREAM_EXEC && stream->session != NULL
        && stream->session->attachment.stream_id == stream->id)
        detach_session(daemon, stream->session);
    clear_stream(stream);
    return REX_OK;
}

static void
publish_terminal(daemon_state *daemon, exec_session *session, const rex_source_view *view)
{
    rex_wire_SourceTerminal *terminal = &session->terminal;
    rex_wire_ProcessExit process_exit;

    REX_UNUSED(daemon);
    if (session->retire.phase != EXEC_RETIRE_NONE || session->source_phase != EXEC_SOURCE_EXITED
        || view->capture == REX_CAPTURE_OPEN)
        return;
    memset(terminal, 0, sizeof(*terminal));
    terminal->final_offset = view->next_offset;
    terminal->wall_time_ms = rex_duration_value(rex_time_since(session->started, rex_time_now()));
    memset(&process_exit, 0, sizeof(process_exit));
    if (view->exit_signal != 0) {
        process_exit.kind = REX_WIRE_PROCESS_EXIT_KIND_SIGNAL;
        process_exit.value.as_signal = view->exit_signal;
    } else {
        process_exit.kind = REX_WIRE_PROCESS_EXIT_KIND_CODE;
        process_exit.value.as_code = view->exit_code;
    }
    if (view->capture != REX_CAPTURE_EOF || view->process == REX_PROCESS_WAIT_FAILED) {
        rex_wire_CaptureFailure *failure = &terminal->outcome.value.as_capture_failed;

        terminal->outcome.kind = REX_WIRE_SOURCE_OUTCOME_KIND_CAPTURE_FAILED;
        failure->error.kind = str_of("internal");
        failure->error.code = str_of("exec_session_lost");
        failure->error.message = str_of(
            view->error_stage == REX_SOURCE_ERROR_WAIT ? "exec process wait failed"
                                                       : "exec output capture failed"
        );
        failure->has_process_exit = view->process == REX_PROCESS_EXITED;
        if (failure->has_process_exit)
            failure->process_exit = process_exit;
        {
            rex_log_line line;
            rex_log_begin(&line, REX_LOG_ERROR, "exec", "source failed");
            rex_log_str(&line, "session", session->id);
            rex_log_result(&line, view->result);
            rex_log_uint(&line, "stage", (unsigned long)view->error_stage);
            rex_log_uint(&line, "native", view->native_error);
            rex_log_flush(&line);
        }
    } else {
        terminal->outcome.kind = REX_WIRE_SOURCE_OUTCOME_KIND_EXITED;
        terminal->outcome.value.as_exited = process_exit;
    }
    session->attachment.terminal_sent = 0;
    session->drain_deadline = rex_time_from_ms(0U);
    session->source_phase = EXEC_SOURCE_TERMINAL;
}

static rex_result send_terminal(link_state *link, exec_session *session, rex_error *err)
{
    rex_buf body;
    rex_result result;

    if (!session_has_terminal(session) || session->attachment.terminal_sent)
        return REX_OK;
    if (link == NULL || link->mux == NULL || session->attachment.stream_id == 0U)
        return REX_OK;
    if (!rex_yamux_has_stream(link->mux, session->attachment.stream_id))
        return REX_OK;
    rex_buf_init(&body);
    result = rex_wire_SourceTerminal_write(&body, &session->terminal, link->protocol_minor, err);
    if (result == REX_OK)
        result =
            send_message(link, session->attachment.stream_id, REX_MSG_EXEC_TERMINAL, &body, err);
    rex_buf_free(&body);
    if (result == REX_ERR_AGAIN)
        return REX_OK;
    if (result == REX_OK) {
        session->attachment.terminal_sent = 1;
        result = rex_yamux_finish_stream(link->mux, session->attachment.stream_id, err);
        if (result == REX_ERR_INVALID)
            result = REX_OK;
    }
    return result;
}

/* Source storage and transport capacity are byte counts. Only complete
   UTF-8 characters may cross the ExecOutputChunk string boundary. A reader
   may still be publishing the rest of the final character under backpressure. */
static rex_size output_text_prefix(const rex_u8 *data, rex_size len)
{
    rex_size start;
    rex_size width;
    rex_u8 lead;

    if (len == 0U || data[len - 1U] < 0x80U)
        return len;
    start = len - 1U;
    while (start != 0U && (data[start] & 0xC0U) == 0x80U)
        --start;
    lead = data[start];
    width = lead < 0xE0U ? 2U : (lead < 0xF0U ? 3U : 4U);
    return len - start < width ? start : len;
}

static rex_result send_session_output(
    daemon_state *daemon,
    link_state *link,
    exec_session *session,
    rex_bool *made_progress,
    rex_error *err
)
{
    rex_result result = REX_OK;
    rex_size budget = REVERSE_OUTPUT_QUANTUM;
    rex_source_view view;

    *made_progress = REX_FALSE;
    if (session->retire.phase != EXEC_RETIRE_NONE || link == NULL || link->mux == NULL
        || session->attachment.stream_id == 0U)
        return REX_OK;
    if (!session->attachment.opened) {
        result = send_exec_opened(daemon, link, session, err);
        if (result == REX_ERR_AGAIN)
            return REX_OK;
        if (result != REX_OK)
            return result;
        session->attachment.opened = 1;
        *made_progress = REX_TRUE;
    }
    if (!session->attachment.takeover)
        return REX_OK;
    view = session_source(session);
    if (!session->attachment.replay_sent) {
        rex_wire_ReplayInfo replay;
        rex_buf body;

        memset(&replay, 0, sizeof(replay));
        replay.earliest_offset = view.earliest_offset;
        replay.total_bytes = view.next_offset;
        rex_buf_init(&body);
        result = rex_wire_ReplayInfo_write(&body, &replay, link->protocol_minor, err);
        if (result == REX_OK)
            result =
                send_message(link, session->attachment.stream_id, REX_MSG_REPLAY_INFO, &body, err);
        rex_buf_free(&body);
        if (result == REX_ERR_AGAIN)
            return REX_OK;
        if (result != REX_OK)
            return result;
        session->attachment.replay_sent = 1;
        *made_progress = REX_TRUE;
    }
    while (budget != 0U) {
        rex_size chunk;
        rex_size copied;
        rex_u64 from_offset;
        rex_u32 window;
        rex_wire_ExecOutputChunk text;
        rex_buf body;

        if (!rex_yamux_has_stream(link->mux, session->attachment.stream_id)) {
            detach_session(daemon, session);
            return REX_OK;
        }
        window = rex_yamux_send_window(link->mux, session->attachment.stream_id);
        chunk = window > REVERSE_OUTPUT_WINDOW_MARGIN ? window - REVERSE_OUTPUT_WINDOW_MARGIN : 0U;
        if (chunk > budget)
            chunk = budget;
        if (chunk > daemon->send_capacity)
            chunk = daemon->send_capacity;
        from_offset = session->attachment.sent_offset;
        for (;;) {
            copied =
                rex_source_read(session->source, from_offset, daemon->send_buffer, chunk, &view);
            if (from_offset < view.earliest_offset) {
                from_offset = view.earliest_offset;
                continue;
            }
            /* Ring eviction can leave continuation bytes at its oldest
               offset. Include them in the explicit replay gap. */
            if (from_offset == view.earliest_offset && copied != 0U
                && (((rex_u8)daemon->send_buffer[0] & 0xC0U) == 0x80U)) {
                rex_size skip = 0U;

                while (skip < copied && ((rex_u8)daemon->send_buffer[skip] & 0xC0U) == 0x80U)
                    ++skip;
                from_offset += skip;
                continue;
            }
            break;
        }
        if (session->attachment.sent_offset < from_offset) {
            rex_wire_GapInfo gap;

            memset(&gap, 0, sizeof(gap));
            gap.from_offset = session->attachment.sent_offset;
            gap.to_offset = from_offset;
            gap.reason = REX_WIRE_GAP_REASON_REPLAY_OVERFLOW;
            rex_buf_init(&body);
            result = rex_wire_GapInfo_write(&body, &gap, link->protocol_minor, err);
            if (result == REX_OK)
                result =
                    send_message(link, session->attachment.stream_id, REX_MSG_EXEC_GAP, &body, err);
            rex_buf_free(&body);
            if (result == REX_ERR_AGAIN)
                return REX_OK;
            if (result != REX_OK)
                return result;
            session->attachment.sent_offset = gap.to_offset;
            *made_progress = REX_TRUE;
            continue;
        }
        copied = output_text_prefix((const rex_u8 *)daemon->send_buffer, copied);
        if (copied == 0U)
            break;
        memset(&text, 0, sizeof(text));
        text.from_offset = session->attachment.sent_offset;
        text.text.data = daemon->send_buffer;
        text.text.len = copied;
        rex_buf_init(&body);
        result = rex_wire_ExecOutputChunk_write(&body, &text, link->protocol_minor, err);
        if (result == REX_OK)
            result = send_message(
                link,
                session->attachment.stream_id,
                REX_MSG_EXEC_OUTPUT_CHUNK,
                &body,
                err
            );
        rex_buf_free(&body);
        if (result == REX_ERR_AGAIN)
            return REX_OK;
        if (result != REX_OK)
            return result;
        session->attachment.sent_offset += copied;
        result = rex_source_submit(session->source, session->attachment.sent_offset);
        if (result != REX_OK)
            return result;
        budget -= copied;
        *made_progress = REX_TRUE;
    }
    if (session->attachment.sent_offset == view.next_offset) {
        int delivered = session->attachment.terminal_sent;

        result = send_terminal(link, session, err);
        if (result != REX_OK)
            return result;
        if (!delivered && session->attachment.terminal_sent)
            *made_progress = REX_TRUE;
    }
    return result;
}

static rex_result flush_sessions(daemon_state *daemon, rex_bool *made_progress, rex_error *err)
{
    link_state *link = daemon->broker.active_link;
    exec_session *start;
    exec_session *session;
    rex_result result;

    *made_progress = REX_FALSE;
    start = (daemon->broker.flush_cursor != NULL) ? daemon->broker.flush_cursor
                                                  : daemon->broker.sessions;
    if (start == NULL)
        return REX_OK;
    session = start;
    do {
        rex_bool one = REX_FALSE;
        result = send_session_output(daemon, link, session, &one, err);
        if (result != REX_OK)
            return result;
        if (one)
            *made_progress = REX_TRUE;
        session = (session->next != NULL) ? session->next : daemon->broker.sessions;
    } while (session != NULL && session != start);
    daemon->broker.flush_cursor = (start->next != NULL) ? start->next : daemon->broker.sessions;
    return REX_OK;
}

static rex_result handle_port_event(daemon_state *daemon, rex_event *event, rex_error *err)
{
    exec_session *session = find_session_by_token(&daemon->broker, event->token);
    rex_source_view view;

    if (session == NULL || session->source != event->source)
        return REX_OK;
    view = session_source(session);
    if (view.process != REX_PROCESS_RUNNING) {
        if (session_retiring(session))
            return finish_session_retire(daemon, session, "session abandoned", err);
        if (session->retire.phase == EXEC_RETIRE_NONE
            && (session->source_phase == EXEC_SOURCE_RUNNING
                || session->source_phase == EXEC_SOURCE_STOPPING)) {
            session->source_phase = EXEC_SOURCE_EXITED;
            if (view.capture == REX_CAPTURE_OPEN)
                session->drain_deadline =
                    rex_time_add(rex_time_now(), rex_duration_ms(REVERSE_OUTPUT_DRAIN_MS));
        }
    }
    if (view.capture != REX_CAPTURE_OPEN)
        session->drain_deadline = rex_time_from_ms(0U);
    publish_terminal(daemon, session, &view);
    return REX_OK;
}

static rex_result reap_retiring_sessions(daemon_state *daemon, rex_error *err)
{
    exec_session *session = daemon->broker.sessions;

    while (session != NULL) {
        exec_session *next = session->next;

        if (session_retiring(session)) {
            rex_source_view view = session_source(session);

            if (view.process != REX_PROCESS_RUNNING) {
                rex_result result =
                    finish_session_retire(daemon, session, "session abandoned", err);
                if (result != REX_OK)
                    return result;
            }
        }
        session = next;
    }
    return REX_OK;
}

static rex_result process_port_events(daemon_state *daemon, rex_error *err)
{
    rex_core *core = daemon->core;
    rex_event event;
    unsigned count = 0U;

    memset(&event, 0, sizeof(event));
    while (count < REVERSE_PORT_BUDGET) {
        rex_bool has_event = REX_FALSE;
        rex_result polled = rex_loop_poll_event(core->loop, &event, &has_event);
        rex_result result;

        if (polled != REX_OK)
            return polled;
        if (!has_event)
            break;
        result = handle_port_event(daemon, &event, err);
        memset(&event, 0, sizeof(event));
        ++count;
        if (result != REX_OK)
            return result;
    }
    return reap_retiring_sessions(daemon, err);
}

static rex_result expire_retires(daemon_state *daemon, rex_time now, rex_error *err)
{
    exec_session *session = daemon->broker.sessions;

    while (session != NULL) {
        exec_session *next = session->next;

        if (session_retiring(session) && !rex_time_is_unset(session->retire.deadline)
            && rex_time_reached(now, session->retire.deadline)) {
            rex_result result =
                finish_session_retire(daemon, session, "session abandon timeout", err);
            if (result != REX_OK)
                return result;
        }
        session = next;
    }
    return REX_OK;
}

static void begin_bounded_abandon(
    daemon_state *daemon,
    exec_session *session,
    rex_time now,
    const char *reason,
    rex_log_level level
)
{
    rex_source_view view = session_source(session);

    session->retire.phase = EXEC_RETIRE_ABANDONING;
    session->detached_since = rex_time_from_ms(0U);
    session->retire.deadline =
        rex_time_add(now, rex_duration_ms(daemon->core->config.abandon_timeout_ms));
    if (view.process != REX_PROCESS_RUNNING)
        session->retire.deadline = now;
    session->drain_deadline = rex_time_from_ms(0U);
    release_output(session);
    log_session_event(daemon, level, reason, session);
    if (session->proc != NULL && view.process == REX_PROCESS_RUNNING)
        rex_proc_kill(session->proc);
}

static void expire_retention(daemon_state *daemon, rex_time now)
{
    exec_session *session = daemon->broker.sessions;
    rex_u64 ttl_ms = (rex_u64)daemon->core->config.broker_disconnect_ttl_seconds * 1000U;

    while (session != NULL) {
        exec_session *next = session->next;

        if (session_retiring(session) || rex_time_is_unset(session->detached_since)
            || rex_duration_value(rex_time_since(session->detached_since, now)) < ttl_ms) {
            session = next;
            continue;
        }
        if (session->retire.phase == EXEC_RETIRE_NONE
            && (session->source_phase == EXEC_SOURCE_RUNNING
                || session->source_phase == EXEC_SOURCE_STOPPING)) {
            begin_bounded_abandon(daemon, session, now, "session retention expired", REX_LOG_INFO);
        } else {
            log_session_event(daemon, REX_LOG_INFO, "session retention retired", session);
            remove_session(daemon, session, EXEC_DISPOSE_RETIRED);
        }
        session = next;
    }
}

static rex_result expire_output_drains(daemon_state *daemon, rex_time now)
{
    exec_session *session;

    for (session = daemon->broker.sessions; session != NULL; session = session->next) {
        if (session->retire.phase != EXEC_RETIRE_NONE || session->source_phase != EXEC_SOURCE_EXITED
            || rex_time_is_unset(session->drain_deadline)
            || rex_time_before(now, session->drain_deadline))
            continue;
        session->drain_deadline = rex_time_from_ms(0U);
        if (session->proc != NULL && session_source(session).capture == REX_CAPTURE_OPEN)
            rex_proc_finish_output(session->proc);
        log_session_event(daemon, REX_LOG_DEBUG, "session output drained", session);
    }
    return REX_OK;
}

static rex_result
service_link_liveness(daemon_state *daemon, link_state *link, rex_time now, rex_error *err)
{
    rex_core *core = daemon->core;

    if (link->state != REVERSE_DONE || link->mux == NULL)
        return REX_OK;
    if (link->ping_pending) {
        if (rex_time_reached(now, link->ping_deadline)) {
            link->ping_pending = REX_FALSE;
            link->ping_queued = REX_FALSE;
            ++link->missed_pongs;
            {
                rex_log_line line;
                rex_log_begin(&line, REX_LOG_DEBUG, "reverse", "liveness probe missed");
                rex_log_uint(&line, "missed", link->missed_pongs);
                rex_log_flush(&line);
            }
            if (link->missed_pongs >= core->config.liveness_missed_pongs) {
                rex_error_set(err, REX_ERR_TIMEOUT, "reverse liveness probe failed");
                return REX_ERR_TIMEOUT;
            }
        } else if (!link->ping_queued) {
            rex_result result = rex_yamux_ping(link->mux, link->ping_value, err);

            if (result == REX_ERR_AGAIN)
                return REX_OK;
            if (result != REX_OK)
                return result;
            link->ping_queued = REX_TRUE;
            return REX_OK;
        } else {
            return REX_OK;
        }
    }
    if (!rex_time_is_unset(link->next_ping) && rex_time_reached(now, link->next_ping)) {
        rex_result result;

        ++link->ping_value;
        if (link->ping_value == 0U)
            ++link->ping_value;
        link->ping_pending = REX_TRUE;
        link->ping_queued = REX_FALSE;
        link->ping_deadline = rex_time_add(now, rex_duration_ms(core->config.liveness_timeout_ms));
        link->next_ping =
            rex_time_add(link->next_ping, rex_duration_ms(core->config.liveness_interval_ms));
        if (!rex_time_before(now, link->next_ping))
            link->next_ping = rex_time_add(now, rex_duration_ms(core->config.liveness_interval_ms));
        result = rex_yamux_ping(link->mux, link->ping_value, err);
        if (result == REX_ERR_AGAIN)
            return REX_OK;
        if (result != REX_OK)
            return result;
        link->ping_queued = REX_TRUE;
    }
    return REX_OK;
}

static rex_result
expire_link_timers(daemon_state *daemon, link_state *link, rex_time now, rex_error *err)
{
    unsigned index;

    if (link == NULL)
        return REX_OK;
    if (link->state != REVERSE_DONE && !rex_time_is_unset(link->handshake_deadline)
        && rex_time_reached(now, link->handshake_deadline)) {
        rex_error_set(err, REX_ERR_TIMEOUT, "reverse handshake timed out");
        return REX_ERR_TIMEOUT;
    }
    {
        rex_result result = service_link_liveness(daemon, link, now, err);
        if (result != REX_OK)
            return result;
    }
    for (index = 0U; index < REVERSE_MAX_STREAMS; ++index) {
        exec_stream *stream = &link->streams[index];
        rex_result result;

        if (stream->id == 0U || rex_time_is_unset(stream->deadline)
            || rex_time_before(now, stream->deadline))
            continue;
        if (stream->role == REVERSE_STREAM_REPLY) {
            result = rex_yamux_reset_stream(link->mux, stream->id, err);
            clear_stream(stream);
        } else if (stream->role == REVERSE_STREAM_EXEC && stream->session != NULL
                   && !stream->session->attachment.takeover) {
            abandon_session(daemon, stream->session);
            result = finish_stream_error(
                daemon,
                link,
                stream,
                "timeout",
                "request_timeout",
                "exec takeover timed out",
                err
            );
        } else if (stream->role == REVERSE_STREAM_INPUT) {
            result = finish_stream_error(
                daemon,
                link,
                stream,
                "timeout",
                "request_timeout",
                "exec input timed out",
                err
            );
        } else {
            stream->deadline = rex_time_from_ms(0U);
            result = REX_OK;
        }
        if (result != REX_OK)
            return result;
    }
    for (index = 0U; index < REVERSE_MAX_TRANSFERS; ++index) {
        rex_transfer *transfer = link->transfers[index].transfer;

        if (transfer == NULL)
            continue;
        if (rex_transfer_expire(transfer, now, err) != REX_OK)
            return REX_ERR_INTERNAL;
    }
    return REX_OK;
}

static rex_result expire_session_timers(daemon_state *daemon, rex_time now, rex_error *err)
{
    {
        rex_result result = expire_retires(daemon, now, err);
        if (result != REX_OK)
            return result;
    }
    expire_retention(daemon, now);
    return expire_output_drains(daemon, now);
}

static rex_result
append_input(rex_core *core, rex_buf *input, const void *data, rex_size len, rex_error *err)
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

static rex_result
handle_stream_event(daemon_state *daemon, link_state *link, rex_yamux_event *event, rex_error *err)
{
    rex_core *core = daemon->core;
    exec_stream *stream;
    rex_result result = REX_OK;

    if (event->type == REX_YAMUX_EV_PING) {
        /* yamux has already queued the matching ACK. */
        return REX_OK;
    }
    if (event->type == REX_YAMUX_EV_PING_ACK) {
        if (link->ping_pending && event->ping_value == link->ping_value) {
            link->ping_pending = REX_FALSE;
            link->ping_queued = REX_FALSE;
            link->missed_pongs = 0U;
        }
        return REX_OK;
    }
    if (event->type == REX_YAMUX_EV_STREAM_OPENED) {
        if (link->control_id == 0U && link->state == REVERSE_WAIT_HELLO) {
            link->control_id = event->stream_id;
        } else if (link_is_candidate(daemon, link)) {
            result = rex_yamux_reset_stream(link->mux, event->stream_id, err);
            if (result == REX_ERR_INVALID)
                result = REX_OK;
        } else if (open_stream(link, event->stream_id) == NULL) {
            result = rex_yamux_reset_stream(link->mux, event->stream_id, err);
        }
        return result;
    }
    if (event->type == REX_YAMUX_EV_STREAM_DATA) {
        if (event->stream_id != link->control_id && link_is_candidate(daemon, link)) {
            result = rex_yamux_reset_stream(link->mux, event->stream_id, err);
            if (result == REX_ERR_INVALID)
                result = REX_OK;
            return result;
        }
        if (event->stream_id == link->control_id) {
            result = append_input(core, &link->control_input, event->data, event->len, err);
            if (result == REX_OK && event->len != 0U)
                result = rex_yamux_consume_stream(link->mux, event->stream_id, event->len, err);
            if (result == REX_OK)
                result = process_control(daemon, link, err);
            return result;
        }
        stream = find_stream(link, event->stream_id);
        if (stream == NULL) {
            result = rex_yamux_reset_stream(link->mux, event->stream_id, err);
            if (result == REX_ERR_INVALID)
                result = REX_OK;
            return result;
        }
        if (stream->role == REVERSE_STREAM_REPLY || stream->role == REVERSE_STREAM_RELEASE_WAIT)
            return rex_yamux_consume_stream(link->mux, stream->id, event->len, err);
        result = append_input(core, &stream->input, event->data, event->len, err);
        if (result == REX_OK && event->len != 0U)
            result = rex_yamux_consume_stream(link->mux, event->stream_id, event->len, err);
        if (result == REX_OK)
            result = process_stream_input(daemon, link, stream, err);
        return result;
    }
    if (event->type == REX_YAMUX_EV_STREAM_CLOSED || event->type == REX_YAMUX_EV_STREAM_RESET) {
        if (event->stream_id == link->control_id) {
            if (link->state != REVERSE_DONE) {
                rex_error_set(err, REX_ERR_INVALID, "control stream closed before activation");
                return REX_ERR_INVALID;
            }
            link->control_id = 0U;
            return REX_OK;
        }
        stream = find_stream(link, event->stream_id);
        if (stream != NULL) {
            if (event->type == REX_YAMUX_EV_STREAM_RESET) {
                if (stream->role == REVERSE_STREAM_TRANSFER) {
                    return transfer_abort_stream(link, stream->id, err);
                }
                if (stream->role == REVERSE_STREAM_EXEC && stream->session != NULL
                    && stream->session->attachment.stream_id == stream->id) {
                    if (stream->session->attachment.takeover)
                        detach_session(daemon, stream->session);
                    else
                        abandon_session(daemon, stream->session);
                }
                clear_stream(stream);
                return REX_OK;
            }
            result = process_stream_closed(daemon, link, stream, err);
        }
        return result;
    }
    if (event->type == REX_YAMUX_EV_CONNECTION_CLOSED) {
        rex_error_set(err, REX_ERR_CLOSED, "yamux connection closed");
        return REX_ERR_CLOSED;
    }
    if (event->type == REX_YAMUX_EV_ERROR) {
        rex_error_set(err, REX_ERR_INVALID, rex_yamux_last_error(link->mux));
        return REX_ERR_INVALID;
    }
    return REX_OK;
}

static rex_result
process_yamux_events(daemon_state *daemon, link_state *link, unsigned *processed, rex_error *err)
{
    rex_yamux_event event;
    unsigned count = 0U;

    while (count < REVERSE_EVENT_BUDGET && rex_yamux_next_event(link->mux, &event)) {
        rex_result result = handle_stream_event(daemon, link, &event, err);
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

static rex_result
flush_tx(daemon_state *daemon, link_state *link, rex_bool *made_progress, rex_error *err)
{
    REX_UNUSED(daemon);
    *made_progress = REX_FALSE;
    while (link->tx_offset < link->tx.len) {
        rex_size sent = 0U;
        rex_result result;

        if (link->tx.data == NULL) {
            rex_log_line line;
            rex_log_begin(&line, REX_LOG_ERROR, "reverse", "tx buffer is null");
            rex_log_uint(&line, "len", link->tx.len);
            rex_log_uint(&line, "offset", link->tx_offset);
            rex_log_flush(&line);
            link->tx_offset = 0U;
            rex_buf_clear(&link->tx);
            return REX_ERR_INTERNAL;
        }
        result = rex_net_send_partial(
            link->net,
            link->tx.data + link->tx_offset,
            link->tx.len - link->tx_offset,
            &sent,
            err
        );
        if (result == REX_ERR_AGAIN)
            return REX_OK;
        if (result != REX_OK) {
            rex_log_line line;
            rex_log_begin(&line, REX_LOG_ERROR, "reverse", "tx send failed");
            rex_log_uint(&line, "len", link->tx.len);
            rex_log_uint(&line, "offset", link->tx_offset);
            rex_log_uint(&line, "cap", link->tx.cap);
            rex_log_str(&line, "message", (err != NULL) ? err->message : "");
            rex_log_flush(&line);
            return result;
        }
        result = rex_yamux_consume_output(link->mux, sent, err);
        if (result != REX_OK)
            return result;
        link->tx_offset += sent;
        if (sent != 0U)
            *made_progress = REX_TRUE;
    }
    if (link->tx_offset == link->tx.len) {
        rex_buf_clear(&link->tx);
        link->tx_offset = 0U;
    }
    return REX_OK;
}

static rex_result fill_tx(link_state *link, rex_bool *made_progress, rex_error *err)
{
    rex_size copied = 0U;
    rex_result result;

    *made_progress = REX_FALSE;
    if (link->tx_offset != link->tx.len)
        return REX_OK;
    result = rex_buf_reserve(&link->tx, REVERSE_TX_BATCH_BYTES, err);
    if (result != REX_OK)
        return result;
    /* This is a bounded serialization cache. The mux still owns every byte
       and keeps its capacity charged until flush_tx reports socket progress. */
    result = rex_yamux_copy_output(link->mux, link->tx.data, REVERSE_TX_BATCH_BYTES, &copied, err);
    if (result != REX_OK)
        return result;
    link->tx_offset = 0U;
    link->tx.len = copied;
    *made_progress = copied != 0U;
    return REX_OK;
}

static rex_result
pump_transport(daemon_state *daemon, link_state *link, rex_bool *made_progress, rex_error *err)
{
    rex_bool step_progress;
    rex_result result;

    /* Socket progress or a newly serialized batch warrants another turn.
       A blocked socket must still reach the wait without refilling its cache. */
    *made_progress = REX_FALSE;
    result = flush_tx(daemon, link, &step_progress, err);
    if (result != REX_OK)
        return result;
    *made_progress |= step_progress;
    result = flush_control_reply(daemon, link, err);
    if (result != REX_OK)
        return result;
    result = process_control(daemon, link, err);
    if (result != REX_OK)
        return result;
    result = fill_tx(link, &step_progress, err);
    if (result != REX_OK)
        return result;
    *made_progress |= step_progress;
    result = flush_tx(daemon, link, &step_progress, err);
    if (result == REX_OK)
        *made_progress |= step_progress;
    return result;
}

static rex_result poll_net(
    link_state *link,
    rex_u32 first_timeout_ms,
    rex_bool *got_input,
    rex_bool *peer_closed,
    rex_error *err
)
{
    rex_size total = 0U;

    *got_input = REX_FALSE;
    *peer_closed = REX_FALSE;
    while (total < REVERSE_INPUT_BUDGET && !rex_yamux_input_blocked(link->mux)) {
        rex_u8 *buffer = NULL;
        rex_size capacity = 0U;
        rex_size got = 0U;
        rex_result result = rex_yamux_input_reserve(link->mux, &buffer, &capacity, err);

        if (result == REX_ERR_AGAIN)
            break;
        if (result != REX_OK)
            return result;
        if (capacity == 0U)
            break;
        if (capacity > REVERSE_INPUT_BUDGET - total)
            capacity = REVERSE_INPUT_BUDGET - total;
        result = rex_net_recv(link->net, buffer, capacity, &got, first_timeout_ms, err);
        first_timeout_ms = 0U;
        if (result == REX_ERR_TIMEOUT)
            break;
        if (result != REX_OK)
            return result;
        if (got == 0U) {
            *peer_closed = REX_TRUE;
            break;
        }
        result = rex_yamux_input_commit(link->mux, got, err);
        if (result != REX_OK)
            return result;
        *got_input = REX_TRUE;
        total += got;
        if (got < capacity)
            break;
    }
    return REX_OK;
}

static rex_u32 wait_timeout_ms(daemon_state *daemon, link_state *link)
{
    if (link->tx.len > link->tx_offset)
        return REVERSE_WAIT_BUSY;
    if (link->state != REVERSE_DONE)
        return REVERSE_WAIT_ACTIVE;
    if (daemon->broker.sessions != NULL)
        return REVERSE_WAIT_ACTIVE;
    if (link->transfer_count != 0U)
        return REVERSE_WAIT_ACTIVE;
    return REVERSE_WAIT_IDLE;
}

/* At idle, wait for the owner that can make progress. Protocol credit
   arrives on the socket; source output arrives through the event loop. This is
   derived work, not another saved credit or wakeup state. */
static int link_needs_input(daemon_state *daemon, link_state *link)
{
    exec_session *session;
    unsigned index;

    if (link == NULL || link->mux == NULL || rex_yamux_input_blocked(link->mux))
        return 0;
    if (link->state != REVERSE_DONE || link->transfer_count != 0U
        || rex_yamux_output_bytes(link->mux) != 0U || link->tx.len != link->tx_offset)
        return 1;
    for (index = 0U; index < REVERSE_MAX_STREAMS; ++index) {
        if (link->streams[index].role == REVERSE_STREAM_REPLY)
            return 1;
    }
    if (daemon->broker.active_link != link)
        return 0;
    for (session = daemon->broker.sessions; session != NULL; session = session->next) {
        if (session->retire.phase == EXEC_RETIRE_NONE && session->attachment.stream_id != 0U
            && session->attachment.takeover
            && (session->attachment.sent_offset < session_source(session).next_offset
                || (session_has_terminal(session) && !session->attachment.terminal_sent)))
            return 1;
    }
    return 0;
}

static rex_result drain_transport(daemon_state *daemon, link_state *link, rex_u32 timeout_ms)
{
    rex_time deadline = rex_time_add(rex_time_now(), rex_duration_ms(timeout_ms));
    rex_error drain_error;

    rex_error_clear(&drain_error);
    while (rex_time_before(rex_time_now(), deadline)) {
        rex_event event;
        rex_bool progress;
        rex_result result = pump_transport(daemon, link, &progress, &drain_error);
        if (result != REX_OK)
            return result;
        if (!progress && link->tx.len == link->tx_offset)
            break;
        memset(&event, 0, sizeof(event));
        {
            rex_bool has_event = REX_FALSE;

            result = rex_loop_wait_event(daemon->core->loop, &event, 1U, &has_event);
            if (result != REX_OK)
                return result;
            if (has_event) {
                result = handle_port_event(daemon, &event, &drain_error);
                if (result != REX_OK)
                    return result;
            }
        }
    }
    return REX_OK;
}

static void shutdown_sessions(daemon_state *daemon)
{
    exec_session *session = daemon->broker.sessions;

    {
        rex_log_line line;
        rex_log_begin(&line, REX_LOG_INFO, "reverse", "shutdown sessions start");
        rex_log_flush(&line);
    }
    while (session != NULL) {
        exec_session *next = session->next;
        log_session_event(daemon, REX_LOG_DEBUG, "shutdown release start", session);
        release_output(session);
        if (session->proc != NULL)
            rex_proc_release(session->proc);
        log_session_event(daemon, REX_LOG_DEBUG, "shutdown release done", session);
        rex_source_release(session->source);
        free(session);
        session = next;
    }
    daemon->broker.sessions = NULL;
    daemon->broker.flush_cursor = NULL;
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
    link->protocol_minor = 0U;
    link->tx_offset = 0U;
    link->handshake_deadline = rex_time_from_ms(0U);
    link->next_ping = rex_time_from_ms(0U);
    link->ping_deadline = rex_time_from_ms(0U);
    link->ping_value = 0U;
    link->missed_pongs = 0U;
    link->ping_pending = REX_FALSE;
    link->ping_queued = REX_FALSE;
    link->connection[0] = '\0';
    link->broker_id[0] = '\0';
}

static void link_teardown(link_state *link)
{
    link_close(link);
    link_invalidate(link);
}

static rex_bool setup_direct_candidate(
    daemon_state *daemon,
    link_state *slot,
    rex_net *net,
    rex_time now,
    rex_error *err
)
{
    link_init(slot);
    make_connection(daemon, slot);
    slot->net = net;
    slot->handshake_deadline = rex_time_add(now, rex_duration_ms(REVERSE_HANDSHAKE_TIMEOUT_MS));
    slot->mux = rex_yamux_create(REX_YAMUX_MODE_SERVER, NULL, err);
    if (slot->mux == NULL) {
        rex_log_line line;

        rex_log_begin(&line, REX_LOG_WARN, "direct", "candidate setup failed");
        rex_log_str(&line, "message", (err != NULL) ? err->message : "");
        rex_log_flush(&line);
        link_teardown(slot);
        return REX_FALSE;
    }
    daemon->broker.candidate_link = slot;
    {
        rex_log_line line;

        rex_log_begin(&line, REX_LOG_INFO, "direct", "candidate accepted");
        rex_log_str(&line, "connection", slot->connection);
        rex_log_flush(&line);
    }
    return REX_TRUE;
}

static void detach_sessions(daemon_state *daemon, rex_time now)
{
    exec_session *session;

    for (session = daemon->broker.sessions; session != NULL; session = session->next) {
        reset_session_attachment(session, 0U);
        if (!session_retiring(session) && rex_time_is_unset(session->detached_since))
            session->detached_since = now;
        log_session_event(daemon, REX_LOG_DEBUG, "session detached", session);
    }
}

/* A broker reconnect re-adopts its live sessions even when they are not
   resumed immediately, so retention counts from the latest disconnect. */
static void reattach_owned_sessions(daemon_state *daemon, link_state *link)
{
    exec_session *session;

    if (link == NULL || link->broker_id[0] == '\0')
        return;
    for (session = daemon->broker.sessions; session != NULL; session = session->next) {
        if (session_retiring(session) || session->owner_broker_id[0] == '\0'
            || !session_owned_by_link(link, session))
            continue;
        if (rex_time_is_unset(session->detached_since))
            continue;
        session->detached_since = rex_time_from_ms(0U);
        log_session_event(daemon, REX_LOG_DEBUG, "session reattached", session);
    }
}

static rex_result wait_backoff(daemon_state *daemon, rex_u32 delay_ms, rex_error *err)
{
    rex_core *core = daemon->core;
    rex_time deadline = rex_time_add(rex_time_now(), rex_duration_ms(delay_ms));

    while (!rex_stop_requested()) {
        rex_time now = rex_time_now();
        rex_u32 wait_ms;
        rex_event event;
        rex_result result;

        if (rex_time_reached(now, deadline))
            return REX_OK;
        result = process_port_events(daemon, err);
        if (result != REX_OK)
            return result;
        result = expire_session_timers(daemon, now, err);
        if (result != REX_OK)
            return result;
        wait_ms = (rex_u32)REX_MIN(
            rex_duration_value(rex_time_remaining(now, deadline)),
            (rex_u64)REVERSE_WAIT_IDLE
        );
        memset(&event, 0, sizeof(event));
        {
            rex_bool has_event = REX_FALSE;
            rex_result got = rex_loop_wait_event(core->loop, &event, wait_ms, &has_event);

            if (got != REX_OK)
                return got;
            if (has_event) {
                result = handle_port_event(daemon, &event, err);
                if (result != REX_OK)
                    return result;
            }
        }
    }
    return REX_OK;
}

static rex_result connect_link(daemon_state *daemon, link_state *link, rex_error *err)
{
    rex_core *core = daemon->core;
    rex_time handshake_deadline;
    rex_result result;

    {
        rex_log_line line;
        rex_log_begin(&line, REX_LOG_INFO, "reverse", "connecting");
        rex_log_str(&line, "broker", core->config.reverse_broker_host);
        rex_log_uint(&line, "port", core->config.reverse_broker_port);
        rex_log_str(&line, "target", core->config.target);
        rex_log_flush(&line);
    }
    result = rex_net_connect(
        core->config.reverse_broker_host,
        core->config.reverse_broker_port,
        REVERSE_CONNECT_TIMEOUT_MS,
        &link->net,
        err
    );
    if (result != REX_OK)
        return result;
    {
        rex_log_line line;
        rex_log_begin(&line, REX_LOG_INFO, "reverse", "connected");
        rex_log_flush(&line);
    }
    handshake_deadline =
        rex_time_add(rex_time_now(), rex_duration_ms(REVERSE_HANDSHAKE_TIMEOUT_MS));
    link->handshake_deadline = handshake_deadline;
    result = send_registration(daemon, link, handshake_deadline, err);
    if (result != REX_OK)
        return result;
    result = recv_registration_ack(daemon, link, handshake_deadline, err);
    if (result != REX_OK)
        return result;
    {
        rex_log_line line;
        rex_log_begin(&line, REX_LOG_INFO, "reverse", "registered");
        rex_log_str(&line, "target", core->config.target);
        rex_log_str(&line, "instance", daemon->instance);
        rex_log_flush(&line);
    }
    link->mux = rex_yamux_create(REX_YAMUX_MODE_SERVER, NULL, err);
    if (link->mux == NULL) {
        rex_error_set(err, REX_ERR_NOMEM, "yamux allocation failed");
        return REX_ERR_NOMEM;
    }
    return REX_OK;
}

static rex_result run_link_loop(daemon_state *daemon, link_state *link, rex_error *err)
{
    rex_core *core = daemon->core;
    rex_result result = REX_OK;

    for (;;) {
        rex_bool got_input = REX_FALSE;
        rex_bool peer_closed = REX_FALSE;
        rex_bool made_progress = REX_FALSE;
        rex_bool step_progress;
        rex_time now;
        unsigned processed = 0U;
        rex_event event;

        if (rex_stop_requested())
            return REX_OK;
        result = process_port_events(daemon, err);
        if (result != REX_OK)
            return result;
        now = rex_time_now();
        result = expire_link_timers(daemon, link, now, err);
        if (result != REX_OK)
            return result;
        result = expire_session_timers(daemon, now, err);
        if (result != REX_OK)
            return result;
        result = flush_replies(link, err);
        if (result != REX_OK)
            return result;
        result = flush_sessions(daemon, &step_progress, err);
        if (result != REX_OK)
            return result;
        made_progress |= step_progress;
        result = flush_transfers(daemon, link, &step_progress, err);
        if (result != REX_OK)
            return result;
        made_progress |= step_progress;
        result = pump_transport(daemon, link, &step_progress, err);
        if (result != REX_OK)
            return result;
        made_progress |= step_progress;
        result = process_yamux_events(daemon, link, &processed, err);
        if (result != REX_OK)
            return result;
        if (processed != 0U)
            made_progress = REX_TRUE;
        if (processed == REVERSE_EVENT_BUDGET)
            continue;
        result = poll_net(link, 0U, &got_input, &peer_closed, err);
        if (result != REX_OK)
            return result;
        if (peer_closed)
            return REX_OK;
        if (got_input)
            continue;
        result = pump_transport(daemon, link, &step_progress, err);
        if (result != REX_OK)
            return result;
        made_progress |= step_progress;
        if (made_progress)
            continue;
        if (link_needs_input(daemon, link)) {
            result = poll_net(link, wait_timeout_ms(daemon, link), &got_input, &peer_closed, err);
            if (result != REX_OK || peer_closed)
                return result;
            continue;
        }
        memset(&event, 0, sizeof(event));
        {
            rex_bool has_event = REX_FALSE;
            rex_result got =
                rex_loop_wait_event(core->loop, &event, wait_timeout_ms(daemon, link), &has_event);

            if (got != REX_OK)
                return got;
            if (has_event) {
                result = handle_port_event(daemon, &event, err);
                if (result != REX_OK)
                    return result;
            }
        }
    }
}

static rex_u32 next_backoff(rex_u32 backoff)
{
    if (backoff >= REVERSE_RECONNECT_MAX_MS / 2U)
        return REVERSE_RECONNECT_MAX_MS;
    return backoff * 2U;
}

static rex_bool stop_result(rex_core *core, rex_result result)
{
    if (result == REX_ERR_INTERRUPTED) {
        core->stop_reason = REX_STOP_SIGNAL;
        return REX_TRUE;
    }
    return REX_FALSE;
}

static rex_result run_reverse(rex_core *core, rex_error *err)
{
    daemon_state daemon;
    link_state link;
    rex_result result = REX_OK;
    rex_u32 backoff = REVERSE_RECONNECT_MIN_MS;

    if (core->config.reverse_broker_host[0] == '\0' || core->config.reverse_broker_port == 0U) {
        rex_error_set(err, REX_ERR_INVALID, "reverse broker address is required");
        return REX_ERR_INVALID;
    }
    memset(&daemon, 0, sizeof(daemon));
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
        if (rex_stop_requested()) {
            core->stop_reason = REX_STOP_SIGNAL;
            break;
        }
        make_connection(&daemon, &link);
        result = connect_link(&daemon, &link, err);
        if (stop_result(core, result)) {
            result = REX_OK;
            break;
        }
        if (result != REX_OK) {
            rex_log_line line;
            rex_log_begin(&line, REX_LOG_WARN, "reverse", "link attempt failed");
            rex_log_result(&line, result);
            rex_log_str(&line, "message", (err != NULL) ? err->message : "");
            rex_log_uint(&line, "backoff_ms", backoff);
            rex_log_flush(&line);
            link_teardown(&link);
            daemon.broker.active_link = NULL;
            result = wait_backoff(&daemon, backoff, err);
            if (stop_result(core, result)) {
                result = REX_OK;
                break;
            }
            if (result != REX_OK)
                break;
            if (rex_stop_requested()) {
                core->stop_reason = REX_STOP_SIGNAL;
                break;
            }
            backoff = next_backoff(backoff);
            continue;
        }
        daemon.broker.active_link = &link;
        result = run_link_loop(&daemon, &link, err);
        if (stop_result(core, result)) {
            result = REX_OK;
            break;
        }
        if (link.state == REVERSE_DONE)
            backoff = REVERSE_RECONNECT_MIN_MS;
        if (rex_stop_requested()) {
            core->stop_reason = REX_STOP_SIGNAL;
            break;
        }
        {
            rex_log_line line;
            rex_log_begin(&line, REX_LOG_INFO, "reverse", "link lost");
            rex_log_str(
                &line,
                "message",
                result == REX_OK ? "peer closed connection" : ((err != NULL) ? err->message : "")
            );
            rex_log_flush(&line);
        }
        disconnect_link(&daemon, &link);
        result = wait_backoff(&daemon, backoff, err);
        if (stop_result(core, result)) {
            result = REX_OK;
            break;
        }
        if (result != REX_OK)
            break;
        backoff = next_backoff(backoff);
    }

    if (stop_result(core, result)) {
        result = REX_OK;
    }
    if (result != REX_OK && core->stop_reason == REX_STOP_NONE) {
        rex_log_line line;
        core->stop_reason = REX_STOP_ERROR;
        rex_log_begin(&line, REX_LOG_ERROR, "reverse", "loop failed");
        rex_log_result(&line, result);
        rex_log_str(&line, "message", (err != NULL) ? err->message : "");
        rex_log_flush(&line);
    }
    if (core->stop_reason == REX_STOP_NONE)
        core->stop_reason = REX_STOP_SHUTDOWN;

    if (link.mux != NULL) {
        rex_result drain = drain_transport(&daemon, &link, 200U);

        if (stop_result(core, drain)) {
            drain = REX_OK;
        }
        if (drain != REX_OK) {
            rex_log_line line;

            rex_log_begin(&line, REX_LOG_WARN, "reverse", "drain failed");
            rex_log_result(&line, drain);
            rex_log_flush(&line);
            if (result == REX_OK)
                result = drain;
        }
    }
    shutdown_sessions(&daemon);
    link_teardown(&link);
    free(daemon.send_buffer);
    return result;
}

static rex_result
direct_process_link(daemon_state *daemon, link_state *link, rex_bool *made_progress, rex_bool *lost)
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
    result = pump_transport(daemon, link, &step_progress, &link_error);
    if (result != REX_OK)
        goto failed;
    *made_progress |= step_progress;
    result = process_yamux_events(daemon, link, &processed, &link_error);
    if (result != REX_OK)
        goto failed;
    if (processed != 0U)
        *made_progress = REX_TRUE;
    if (processed == REVERSE_EVENT_BUDGET) {
        *made_progress = REX_TRUE;
        return REX_OK;
    }
    result = poll_net(link, 0U, &got_input, &peer_closed, &link_error);
    if (result != REX_OK)
        goto failed;
    if (peer_closed) {
        *lost = REX_TRUE;
        return REX_OK;
    }
    if (got_input) {
        *made_progress = REX_TRUE;
        return REX_OK;
    }
    result = pump_transport(daemon, link, &step_progress, &link_error);
    if (result != REX_OK)
        goto failed;
    *made_progress |= step_progress;
    return REX_OK;

failed: {
    rex_log_line line;

    if (result == REX_ERR_INTERRUPTED) {
        *lost = REX_FALSE;
        return REX_ERR_INTERRUPTED;
    }
    rex_log_begin(&line, REX_LOG_WARN, "direct", "link transport failed");
    rex_log_str(&line, "connection", link->connection);
    rex_log_result(&line, result);
    rex_log_str(&line, "message", link_error.message);
    rex_log_flush(&line);
}
    *lost = REX_TRUE;
    return result;
}

static rex_result process_direct_candidate(daemon_state *daemon, rex_bool *made_progress)
{
    link_state *candidate = daemon->broker.candidate_link;
    rex_bool lost = REX_FALSE;
    rex_result result;

    *made_progress = REX_FALSE;
    if (candidate == NULL)
        return REX_OK;
    result = direct_process_link(daemon, candidate, made_progress, &lost);
    if (result != REX_OK || !lost)
        return result;
    {
        rex_log_line line;
        rex_log_begin(&line, REX_LOG_INFO, "direct", "candidate link lost");
        rex_log_str(&line, "connection", candidate->connection);
        rex_log_flush(&line);
    }
    disconnect_link(daemon, candidate);
    return REX_OK;
}

static rex_result run_direct(rex_core *core, rex_error *err)
{
    daemon_state daemon;
    link_state links[2];
    rex_net *listener = NULL;
    rex_u16 bound_port = 0U;
    rex_result result = REX_OK;

    if (core->config.listen_host[0] == '\0' || core->config.listen_port == 0U) {
        rex_error_set(err, REX_ERR_INVALID, "listen_host and listen_port are required");
        return REX_ERR_INVALID;
    }
    memset(&daemon, 0, sizeof(daemon));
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
        rex_log_flush(&line);
        goto done;
    }
    {
        rex_log_line line;
        rex_log_begin(&line, REX_LOG_INFO, "direct", "listening");
        rex_log_str(&line, "host", core->config.listen_host);
        rex_log_uint(&line, "port", bound_port);
        rex_log_flush(&line);
    }

    for (;;) {
        rex_bool made_progress = REX_FALSE;
        rex_bool step_progress;
        rex_bool lost = REX_FALSE;
        rex_time now;

        if (rex_stop_requested()) {
            core->stop_reason = REX_STOP_SIGNAL;
            break;
        }
        now = rex_time_now();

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
                if (result == REX_ERR_INTERRUPTED)
                    break;
                if (result == REX_ERR_AGAIN) {
                    rex_log_line line;

                    rex_log_begin(&line, REX_LOG_WARN, "direct", "accepted connection discarded");
                    rex_log_str(&line, "message", (err != NULL) ? err->message : "");
                    rex_log_flush(&line);
                    ++accepted;
                    result = REX_OK;
                    continue;
                }
                if (result != REX_OK) {
                    rex_log_line line;
                    rex_log_begin(&line, REX_LOG_ERROR, "direct", "accept failed");
                    rex_log_str(&line, "message", (err != NULL) ? err->message : "");
                    rex_log_flush(&line);
                    break;
                }
                ++accepted;
                if (daemon.broker.candidate_link != NULL) {
                    rex_log_line line;
                    rex_log_begin(&line, REX_LOG_WARN, "direct", "extra connection closed");
                    rex_log_flush(&line);
                    rex_net_close(net);
                    continue;
                }
                slot = (daemon.broker.active_link == &links[0]) ? &links[1] : &links[0];
                if (!setup_direct_candidate(&daemon, slot, net, now, err))
                    result = REX_OK;
            }
        }
        if (result != REX_OK)
            break;

        result = process_port_events(&daemon, err);
        if (result != REX_OK)
            break;
        now = rex_time_now();
        result = expire_link_timers(&daemon, daemon.broker.active_link, now, err);
        if (result != REX_OK)
            break;
        result = expire_session_timers(&daemon, now, err);
        if (result != REX_OK)
            break;
        result = flush_replies(daemon.broker.active_link, err);
        if (result != REX_OK)
            break;
        result = flush_sessions(&daemon, &step_progress, err);
        if (result != REX_OK)
            break;
        made_progress |= step_progress;
        result = flush_transfers(&daemon, daemon.broker.active_link, &step_progress, err);
        if (result != REX_OK)
            break;
        made_progress |= step_progress;

        expire_direct_candidate(&daemon, rex_time_now());

        if (daemon.broker.active_link != NULL) {
            link_state *active = daemon.broker.active_link;
            result = direct_process_link(&daemon, active, &step_progress, &lost);
            if (stop_result(core, result)) {
                result = REX_OK;
                break;
            }
            made_progress |= step_progress;
            if (lost) {
                rex_log_line line;
                rex_log_begin(&line, REX_LOG_INFO, "direct", "active link lost");
                rex_log_str(&line, "connection", active->connection);
                rex_log_flush(&line);
                disconnect_link(&daemon, active);
            }
        }

        result = process_direct_candidate(&daemon, &step_progress);
        if (stop_result(core, result)) {
            result = REX_OK;
            break;
        }
        if (result != REX_OK)
            break;
        made_progress |= step_progress;

        if (made_progress)
            continue;
        {
            link_state *waiting = daemon.broker.active_link;

            if (!link_needs_input(&daemon, waiting))
                waiting = daemon.broker.candidate_link;
            if (link_needs_input(&daemon, waiting)) {
                rex_bool input;
                rex_bool closed;
                rex_error wait_error;

                rex_error_clear(&wait_error);
                result = poll_net(waiting, REVERSE_WAIT_ACTIVE, &input, &closed, &wait_error);
                if (result == REX_ERR_INTERRUPTED)
                    break;
                if (result != REX_OK || closed) {
                    rex_log_line line;
                    rex_log_begin(&line, REX_LOG_INFO, "direct", "link lost");
                    rex_log_str(&line, "connection", waiting->connection);
                    rex_log_str(
                        &line,
                        "message",
                        result == REX_OK ? "peer closed connection" : wait_error.message
                    );
                    rex_log_flush(&line);
                    disconnect_link(&daemon, waiting);
                }
                result = REX_OK;
                continue;
            }
        }
        {
            rex_event event;

            memset(&event, 0, sizeof(event));
            {
                rex_bool has_event = REX_FALSE;
                rex_result got =
                    rex_loop_wait_event(core->loop, &event, REVERSE_WAIT_ACTIVE, &has_event);

                if (got == REX_ERR_INTERRUPTED) {
                    result = REX_OK;
                    break;
                }
                if (got != REX_OK) {
                    result = got;
                    break;
                }
                if (has_event) {
                    result = handle_port_event(&daemon, &event, err);
                    if (result != REX_OK)
                        break;
                }
            }
        }
    }

    if (stop_result(core, result)) {
        result = REX_OK;
    }
    if (result != REX_OK && core->stop_reason == REX_STOP_NONE) {
        rex_log_line line;
        core->stop_reason = REX_STOP_ERROR;
        rex_log_begin(&line, REX_LOG_ERROR, "direct", "loop failed");
        rex_log_result(&line, result);
        rex_log_str(&line, "message", (err != NULL) ? err->message : "");
        rex_log_flush(&line);
    }
    if (core->stop_reason == REX_STOP_NONE)
        core->stop_reason = REX_STOP_SHUTDOWN;

done:
    if (listener != NULL)
        rex_net_close(listener);
    if (daemon.broker.active_link != NULL && daemon.broker.active_link->mux != NULL) {
        rex_result drain = drain_transport(&daemon, daemon.broker.active_link, 200U);

        if (stop_result(core, drain)) {
            drain = REX_OK;
        }
        if (drain != REX_OK) {
            rex_log_line line;

            rex_log_begin(&line, REX_LOG_WARN, "direct", "drain failed");
            rex_log_result(&line, drain);
            rex_log_flush(&line);
            if (result == REX_OK)
                result = drain;
        }
    }
    shutdown_sessions(&daemon);
    link_teardown(&links[0]);
    link_teardown(&links[1]);
    free(daemon.send_buffer);
    return result;
}

rex_result rex_reverse_run(rex_core *core, rex_error *err)
{
    if (core == NULL || core->loop == NULL || core->spawner == NULL) {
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
