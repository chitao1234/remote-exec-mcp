#ifndef REX_REVERSE_EXEC_INTERNAL_H
#define REX_REVERSE_EXEC_INTERNAL_H

#include "reverse_internal.h"

const char *reverse_host_arch(void);
const char *reverse_host_platform(void);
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
exec_session *find_session_by_token(exec_broker_state *broker, rex_u64 token);
exec_session *find_session_by_id(exec_broker_state *broker, rex_str id);
exec_session *find_owned_session(exec_broker_state *broker, const link_state *link, rex_str id);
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
rex_result reverse_exec_handle_interrupt(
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

rex_result reverse_exec_runtime_init(daemon_state *daemon, rex_core *core, rex_error *err);
void reverse_exec_runtime_shutdown(daemon_state *daemon);
int reverse_exec_has_sessions(const daemon_state *daemon);
int reverse_exec_has_output(const daemon_state *daemon);
void reverse_exec_stream_takeover(exec_stream *stream);
void reverse_exec_stream_reset(daemon_state *daemon, exec_stream *stream);
int reverse_exec_stream_timeout(daemon_state *daemon, exec_stream *stream);
rex_result reverse_exec_handle_port_event(daemon_state *daemon, rex_event *event, rex_error *err);
rex_result reverse_exec_process_port_events(daemon_state *daemon, rex_error *err);
rex_result reverse_exec_expire_sessions(daemon_state *daemon, rex_time now, rex_error *err);
rex_result
reverse_exec_flush_sessions(daemon_state *daemon, rex_bool *made_progress, rex_error *err);

int reverse_exec_state_has_terminal(const reverse_exec_state *state);
int reverse_exec_state_is_retiring(const reverse_exec_state *state);
void reverse_exec_state_init(reverse_exec_state *state, rex_u32 stream_id);
void reverse_exec_state_reset_attachment(reverse_exec_state *state, rex_u32 stream_id);
void reverse_exec_state_begin_resume(
    reverse_exec_state *state,
    rex_u32 stream_id,
    rex_u64 from_offset
);
void reverse_exec_state_mark_in_place(reverse_exec_state *state);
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

#endif
