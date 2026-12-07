#ifndef REX_REVERSE_LINK_INTERNAL_H
#define REX_REVERSE_LINK_INTERNAL_H

#include "reverse_internal.h"

/* Dispatch an already decoded mux event on the link owner. */
rex_result reverse_link_handle_event(daemon_state *, link_state *, rex_yamux_event *, rex_error *);
#if defined(REX_RUNTIME_TEST)
int reverse_test_broker_allowed(const rex_config *, rex_str);
#endif
rex_result reverse_link_pump(daemon_state *, link_state *, rex_bool *, rex_error *);
rex_view view_of(const void *data, rex_size len);
rex_str str_of(const char *value);
exec_stream *find_stream(link_state *link, rex_u32 id);
void clear_stream(exec_stream *stream);
void reverse_link_clear_session_streams(link_state *link, exec_session *session);
void reverse_link_clear_transfer_stream(link_state *link, rex_u32 stream_id);
int reverse_link_has_pending_replies(const link_state *link);
void reverse_link_detach_release_waiters(
    link_state *link,
    exec_session *session,
    exec_stream **waiters,
    unsigned capacity,
    unsigned *count
);

rex_result finish_reply_body(
    daemon_state *daemon,
    link_state *link,
    exec_stream *stream,
    rex_message_kind kind,
    rex_buf *body,
    rex_error *err
);
/* Message send takes the buffer on success; failures retain the body. */
rex_result reverse_link_begin_message(rex_buf *body, rex_size size, rex_error *err);
rex_u32 reverse_link_output_capacity(const link_state *link, rex_u32 stream_id);
rex_result reverse_link_send_message(
    link_state *link,
    rex_u32 stream_id,
    rex_message_kind kind,
    rex_buf *body,
    rex_error *err
);
rex_result reverse_link_send_payload(
    link_state *link,
    rex_u32 stream_id,
    rex_message_kind kind,
    const void *data,
    rex_size len,
    rex_error *err
);
int reverse_link_has_mux(const link_state *link);
int reverse_link_stream_is_open(const link_state *link, rex_u32 stream_id);
rex_u32 reverse_link_stream_send_window(const link_state *link, rex_u32 stream_id);
rex_bool reverse_link_is_ready(const link_state *link);
const char *reverse_link_connection(const link_state *link);
rex_u32 reverse_link_wait_timeout_ms(daemon_state *daemon, link_state *link);
int reverse_link_needs_socket_input(daemon_state *daemon, link_state *link);
rex_result reverse_link_reset_stream_id(link_state *link, rex_u32 stream_id, rex_error *err);
/* Borrowed for the current event-loop turn; callers may consume but not retain it. */
rex_buf *reverse_link_stream_input(link_state *link, rex_u32 stream_id);
rex_result finish_stream_error(
    daemon_state *daemon,
    link_state *link,
    exec_stream *stream,
    const char *kind,
    const char *code,
    const char *message,
    rex_error *err
);
rex_result reverse_link_finish_stream_error(
    daemon_state *daemon,
    link_state *link,
    rex_u32 stream_id,
    const char *kind,
    const char *code,
    const char *message,
    rex_error *err
);

void reverse_link_make_connection(daemon_state *daemon, link_state *link);
void reverse_link_init(link_state *link);
void reverse_link_teardown(link_state *link);
void reverse_link_disconnect(daemon_state *daemon, link_state *link);
void reverse_link_set_active(daemon_state *daemon, link_state *link);
void reverse_link_expire_candidate(daemon_state *daemon, rex_time now);
void reverse_link_reset_stream(link_state *link, exec_stream *stream, const char *component);
void reverse_link_clear_stream(link_state *link, exec_stream *stream);
rex_result reverse_link_finish_stream(link_state *link, rex_u32 stream_id, rex_error *err);
void reverse_link_attach_exec(exec_stream *stream, exec_session *session, rex_time deadline);
void reverse_link_begin_request(exec_stream *stream);
void reverse_link_wait_release(exec_stream *stream, exec_session *session);
void reverse_link_begin_input(
    exec_stream *stream,
    exec_session *session,
    rex_time deadline,
    rex_u64 content_bytes
);
void reverse_link_reject_input(exec_stream *stream);
rex_result reverse_link_attach_transfer(
    link_state *link,
    rex_u32 stream_id,
    rex_time deadline,
    rex_error *err
);
rex_bool reverse_link_setup_candidate(
    daemon_state *daemon,
    link_state *slot,
    rex_net *net,
    rex_time now,
    rex_error *err
);
rex_result reverse_link_connect(daemon_state *daemon, link_state *link, rex_error *err);
rex_result reverse_link_send_registration(
    daemon_state *daemon,
    link_state *link,
    rex_time deadline,
    rex_error *err
);
rex_result reverse_link_recv_registration_ack(
    daemon_state *daemon,
    link_state *link,
    rex_time deadline,
    rex_error *err
);
rex_result reverse_link_flush_replies(link_state *link, rex_error *err);
rex_result reverse_link_flush_control_reply(daemon_state *daemon, link_state *link, rex_error *err);
rex_result reverse_link_process_control(daemon_state *daemon, link_state *link, rex_error *err);
rex_result
reverse_link_expire_timers(daemon_state *daemon, link_state *link, rex_time now, rex_error *err);
rex_result reverse_link_process_yamux_events(
    daemon_state *daemon,
    link_state *link,
    unsigned *processed,
    rex_error *err
);

/* Exec output sends its terminal message through the active yamux stream. */
rex_result send_terminal(link_state *link, exec_session *session, rex_error *err);

#endif
