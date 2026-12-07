#ifndef REX_REVERSE_INTERNAL_H
#define REX_REVERSE_INTERNAL_H

#include "rex/rex_block.h"
#include "rex/rex_envelope.h"
#include "rex/rex_net.h"
#include "rex/rex_reverse.h"
#include "rex/rex_runtime.h"
#include "rex/rex_transfer.h"
#include "rex/rex_yamux.h"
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
#define REVERSE_MIN_REPLAY_BYTES 4U
#define REVERSE_HANDSHAKE_TIMEOUT_MS 10000U
#define REVERSE_CONNECT_TIMEOUT_MS 5000U
#define REVERSE_RECONNECT_MIN_MS 250U
#define REVERSE_RECONNECT_MAX_MS 10000U
#define REVERSE_OUTPUT_DRAIN_MS 3000U

typedef struct exec_session exec_session;
typedef struct link_state link_state;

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
    exec_attachment attachment;
    rex_time detached_since;
    rex_time drain_deadline;
    exec_source_phase source_phase;
    rex_wire_SourceTerminal terminal;
    exec_retire retire;
} reverse_exec_state;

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
    exec_session *next;
    rex_u64 token;
    rex_proc *proc;
    rex_time started;
    char owner_broker_id[64];
    char id[32];
    rex_source *source;
    reverse_exec_state state;
};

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

rex_view view_of(const void *data, rex_size len);
rex_str str_of(const char *value);
exec_stream *find_stream(link_state *link, rex_u32 id);
void clear_stream(exec_stream *stream);
void log_session_event(
    daemon_state *daemon,
    rex_log_level level,
    const char *event,
    const exec_session *session
);
rex_source_view session_source(const exec_session *session);
void release_output(exec_session *session);
void remove_session(daemon_state *daemon, exec_session *session, exec_disposition disposition);
void abandon_session(daemon_state *daemon, exec_session *session);
void detach_session(daemon_state *daemon, exec_session *session);
exec_session *create_session(daemon_state *daemon, rex_u32 stream_id, rex_error *err);
exec_session *find_session_by_token(broker_state *broker, rex_u64 token);
exec_session *find_session_by_id(broker_state *broker, rex_str id);
exec_session *find_owned_session(broker_state *broker, const link_state *link, rex_str id);
int session_owned_by_link(const link_state *link, const exec_session *session);
rex_result
send_exec_opened(daemon_state *daemon, link_state *link, exec_session *session, rex_error *err);
rex_result reverse_exec_handle_open(
    daemon_state *daemon,
    link_state *link,
    exec_stream *stream,
    rex_view body,
    rex_error *err
);
rex_result reverse_exec_handle_release(
    daemon_state *daemon,
    link_state *link,
    exec_stream *stream,
    rex_view body,
    rex_error *err
);
rex_result reverse_exec_handle_stop(
    daemon_state *daemon,
    link_state *link,
    exec_stream *stream,
    rex_view body,
    rex_error *err
);
rex_result reverse_exec_handle_write_start(
    daemon_state *daemon,
    link_state *link,
    exec_stream *stream,
    rex_view body,
    rex_error *err
);
rex_result reverse_exec_send_control_reply(
    daemon_state *daemon,
    link_state *link,
    exec_stream *stream,
    rex_message_kind kind,
    rex_error *err
);
rex_result reverse_exec_process_stream_closed(
    daemon_state *daemon,
    link_state *link,
    exec_stream *stream,
    rex_error *err
);
rex_result finish_session_retire(
    daemon_state *daemon,
    exec_session *session,
    const char *reason,
    rex_error *err
);
void begin_bounded_abandon(
    daemon_state *daemon,
    exec_session *session,
    rex_time now,
    const char *reason,
    rex_log_level level
);
rex_result expire_retires(daemon_state *daemon, rex_time now, rex_error *err);
void shutdown_sessions(daemon_state *daemon);
void detach_sessions(daemon_state *daemon, rex_time now);
void reattach_owned_sessions(daemon_state *daemon, link_state *link);
rex_result finish_reply_body(
    daemon_state *daemon,
    link_state *link,
    exec_stream *stream,
    rex_message_kind kind,
    const rex_buf *body,
    rex_error *err
);
rex_result send_message(
    link_state *link,
    rex_u32 stream_id,
    rex_message_kind kind,
    rex_buf *body,
    rex_error *err
);
rex_result finish_stream_error(
    daemon_state *daemon,
    link_state *link,
    exec_stream *stream,
    const char *kind,
    const char *code,
    const char *message,
    rex_error *err
);

/* Exec session lifecycle stays owned by the daemon's single event loop. */
rex_result reverse_exec_handle_port_event(daemon_state *daemon, rex_event *event, rex_error *err);
rex_result reverse_exec_process_port_events(daemon_state *daemon, rex_error *err);
rex_result reverse_exec_expire_sessions(daemon_state *daemon, rex_time now, rex_error *err);
rex_result
reverse_exec_flush_sessions(daemon_state *daemon, rex_bool *made_progress, rex_error *err);

/* Pure exec lifecycle transitions; storage remains embedded in each session. */
int reverse_exec_state_has_terminal(const reverse_exec_state *state);
int reverse_exec_state_is_retiring(const reverse_exec_state *state);
void reverse_exec_state_init(reverse_exec_state *state, rex_u32 stream_id);
void reverse_exec_state_reset_attachment(reverse_exec_state *state, rex_u32 stream_id);
void reverse_exec_state_takeover(reverse_exec_state *state, rex_u32 stream_id, rex_u64 from_offset);
void reverse_exec_state_mark_takeover(reverse_exec_state *state);
void reverse_exec_state_mark_detached(reverse_exec_state *state, rex_time now);
void reverse_exec_state_mark_reattached(reverse_exec_state *state);
void reverse_exec_state_mark_stopping(reverse_exec_state *state);
void reverse_exec_state_begin_retire(
    reverse_exec_state *state,
    rex_time now,
    rex_u32 timeout_ms,
    int process_running
);
void reverse_exec_state_mark_exited(reverse_exec_state *state, rex_time now, int capture_open);
void reverse_exec_state_capture_closed(reverse_exec_state *state);
void reverse_exec_state_mark_terminal(reverse_exec_state *state);

/* Link-owned transfer slots are a separate state machine. */
void reverse_transfer_abort_slots(link_state *link);
rex_result reverse_transfer_abort_stream(link_state *link, rex_u32 stream_id, rex_error *err);
rex_result reverse_transfer_stream_failed(
    daemon_state *daemon,
    link_state *link,
    rex_u32 stream_id,
    rex_error *err
);
rex_result reverse_transfer_send_link(
    void *ctx,
    rex_u32 stream_id,
    rex_message_kind kind,
    const void *data,
    rex_size len,
    rex_error *err
);
rex_u32 reverse_transfer_window_link(void *ctx, rex_u32 stream_id);
rex_result reverse_transfer_open(
    daemon_state *daemon,
    link_state *link,
    exec_stream *stream,
    rex_view body,
    int importing,
    rex_error *err
);
rex_result reverse_transfer_flush(
    daemon_state *daemon,
    link_state *link,
    rex_bool *made_progress,
    rex_error *err
);

/* Link-owned handshake, liveness, stream and socket state stays in reverse.c. */
rex_result send_terminal(link_state *link, exec_session *session, rex_error *err);

#endif
