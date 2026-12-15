#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rex/rex_buf.h"
#include "rex/rex_random.h"
#include "rex/rex_text.h"
#include "rex/rex_time_raw.h"
#include "reverse_internal.h"
#include "reverse_exec_internal.h"
#include "reverse_link_internal.h"

static int exec_str_equal(rex_str value, const char *expected)
{
    rex_size length = strlen(expected);
    return value.len == length && (length == 0U || memcmp(value.data, expected, length) == 0);
}

void log_session_event(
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
    rex_log_uint(&line, "stream", session->state.attachment.stream_id);
    rex_log_flush(&line);
}

exec_session *find_session_by_token(exec_broker_state *broker, rex_u64 token)
{
    exec_session *session;

    for (session = broker->sessions; session != NULL; session = session->next) {
        if (session->token == token && token != 0U)
            return session;
    }
    return NULL;
}

exec_session *find_session_by_id(exec_broker_state *broker, rex_str id)
{
    exec_session *session;

    for (session = broker->sessions; session != NULL; session = session->next) {
        if (exec_str_equal(id, session->id))
            return session;
    }
    return NULL;
}

int session_owned_by_link(const link_state *link, const exec_session *session)
{
    return strcmp(session->owner_broker_id, link->broker_id) == 0;
}

exec_session *find_owned_session(exec_broker_state *broker, const link_state *link, rex_str id)
{
    exec_session *session = find_session_by_id(broker, id);

    return (session != NULL && session_owned_by_link(link, session)) ? session : NULL;
}

static unsigned session_count(exec_broker_state *broker)
{
    unsigned count = 0U;
    exec_session *session;

    for (session = broker->sessions; session != NULL; session = session->next)
        ++count;
    return count;
}

rex_result reverse_exec_runtime_init(daemon_state *daemon, rex_core *core, rex_error *err)
{
    daemon->core = core;
    daemon->exec.max_open_sessions = core->config.max_open_sessions;
    daemon->exec.output_capacity = REVERSE_OUTPUT_QUANTUM;
    daemon->exec.output_buffer = (char *)malloc(daemon->exec.output_capacity);
    if (daemon->exec.output_buffer == NULL) {
        rex_error_set(err, REX_ERR_NOMEM, "exec send buffer allocation failed");
        return REX_ERR_NOMEM;
    }
    return REX_OK;
}

int reverse_exec_has_sessions(const daemon_state *daemon)
{
    return daemon->exec.sessions != NULL;
}

int reverse_exec_has_output(const daemon_state *daemon)
{
    const exec_session *session;

    for (session = daemon->exec.sessions; session != NULL; session = session->next) {
        rex_source_view view = session_source(session);

        if (session->state.retire.phase == EXEC_RETIRE_NONE
            && session->state.attachment.stream_id != 0U && session->state.attachment.takeover
            && (session->state.attachment.sent_offset < view.next_offset
                || (reverse_exec_state_has_terminal(&session->state)
                    && !session->state.attachment.terminal_sent)))
            return 1;
    }
    return 0;
}

void release_output(exec_session *session)
{
    rex_source_discard(session->source);
    session->state.attachment.sent_offset = 0U;
}

rex_source_view session_source(const exec_session *session)
{
    rex_source_view view;

    rex_source_read(session->source, 0U, NULL, 0U, &view);
    return view;
}

void remove_session(daemon_state *daemon, exec_session *session, exec_disposition disposition)
{
    exec_session **entry = &daemon->exec.sessions;

    reverse_link_clear_session_streams(daemon->links.active, session);
    while (*entry != NULL) {
        if (*entry == session) {
            *entry = session->next;
            break;
        }
        entry = &(*entry)->next;
    }
    if (daemon->exec.flush_cursor == session)
        daemon->exec.flush_cursor = session->next;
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

void abandon_session(daemon_state *daemon, exec_session *session)
{
    rex_time now;

    /* Losing an attachment must not replace accepted retirement work or its
       deadline; release waiters still depend on that cleanup completing. */
    if (session == NULL || reverse_exec_state_is_retiring(&session->state))
        return;
    now = rex_time_now();
    reverse_exec_state_reset_attachment(&session->state, 0U);
    begin_bounded_abandon(daemon, session, now, "session abandoned", REX_LOG_DEBUG);
}

void detach_session(daemon_state *daemon, exec_session *session)
{
    if (session == NULL || reverse_exec_state_is_retiring(&session->state))
        return;
    reverse_exec_state_mark_detached(&session->state, rex_time_now());
    log_session_event(daemon, REX_LOG_DEBUG, "session detached", session);
}

exec_session *create_session(daemon_state *daemon, rex_u32 stream_id, rex_error *err)
{
    static const char hex[] = "0123456789abcdef";
    rex_core *core = daemon->core;
    exec_session *session;
    rex_u8 random[24];
    rex_time now;
    rex_text text;
    rex_result result;
    rex_u64 token;
    rex_size index;

    if (session_count(&daemon->exec) >= daemon->exec.max_open_sessions) {
        rex_error_set(err, REX_ERR_CLOSED, "exec session limit reached");
        return NULL;
    }
    session = (exec_session *)calloc(1U, sizeof(*session));
    if (session == NULL) {
        rex_error_set(err, REX_ERR_NOMEM, "exec session allocation failed");
        return NULL;
    }
    result = rex_random_bytes(random, sizeof(random), err);
    if (result != REX_OK) {
        free(session);
        return NULL;
    }
    token = 0U;
    for (index = 16U; index < 24U; ++index)
        token = (token << 8U) | (rex_u64)random[index];
    if (token == 0U)
        token = 1U;
    rex_text_init(&text, session->id, sizeof(session->id));
    if (!rex_text_append(&text, "sess_")) {
        rex_error_set(err, REX_ERR_INTERNAL, "exec session ID formatting failed");
        free(session);
        return NULL;
    }
    for (index = 0U; index < 16U; ++index) {
        rex_u8 value = random[index];

        if (!rex_text_append_char(&text, hex[value >> 4U])
            || !rex_text_append_char(&text, hex[value & 0x0FU])) {
            rex_error_set(err, REX_ERR_INTERNAL, "exec session ID formatting failed");
            free(session);
            return NULL;
        }
    }
    now = rex_time_now();
    reverse_exec_state_init(&session->state, stream_id);
    session->token = token;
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
    session->next = daemon->exec.sessions;
    daemon->exec.sessions = session;
    log_session_event(daemon, REX_LOG_DEBUG, "session created", session);
    return session;
}

rex_result
send_exec_opened(daemon_state *daemon, link_state *link, exec_session *session, rex_error *err)
{
    rex_wire_ExecControlResponse response;
    rex_buf body;
    rex_result result;

    memset(&response, 0, sizeof(response));
    response.daemon_session_id = str_of(session->id);
    response.daemon_instance_id = str_of(daemon->instance_text);
    rex_buf_init(&body);
    result = rex_wire_ExecControlResponse_write(&body, &response, link->protocol_minor, err);
    if (result == REX_OK)
        result = reverse_link_send_message(
            link,
            session->state.attachment.stream_id,
            REX_MSG_EXEC_OPENED,
            &body,
            err
        );
    rex_buf_free(&body);
    return result;
}

static rex_result send_exec_response(
    daemon_state *daemon,
    link_state *link,
    exec_stream *stream,
    rex_message_kind kind,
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
    response.daemon_instance_id = str_of(daemon->instance_text);
    rex_buf_init(&body);
    result = rex_wire_ExecControlResponse_write(&body, &response, link->protocol_minor, err);
    if (result == REX_OK)
        result = finish_reply_body(daemon, link, stream, kind, &body, err);
    rex_buf_free(&body);
    return result;
}

rex_result reverse_exec_handle_open(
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

        session = find_owned_session(&daemon->exec, link, attach->daemon_session_id);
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
        if (reverse_exec_state_is_retiring(&session->state)) {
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
        previous = (session->state.attachment.stream_id != 0U
                    && session->state.attachment.stream_id != stream->id)
                       ? find_stream(link, session->state.attachment.stream_id)
                       : NULL;
        if (previous != NULL) {
            reverse_link_reset_stream(link, previous, "reverse");
        }
        if (from_offset > view.next_offset)
            from_offset = view.next_offset;
        rex_arena_reset(&link->arena);
        reverse_exec_state_begin_resume(&session->state, stream->id, from_offset);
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
        reverse_link_attach_exec(
            stream,
            session,
            rex_time_add(
                rex_time_now(),
                rex_duration_ms((rex_u64)(core->config.request_timeout_ms))
            )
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
    rex_strlcpy(session->owner_broker_id, link->broker_id, sizeof(session->owner_broker_id));
    reverse_link_attach_exec(
        stream,
        session,
        rex_time_add(rex_time_now(), rex_duration_ms((rex_u64)(core->config.request_timeout_ms)))
    );
    /* ExecOpened follows the start fact, not the fork. */
    return REX_OK;
}

rex_result reverse_exec_send_control_reply(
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

rex_result finish_session_retire(
    daemon_state *daemon,
    exec_session *session,
    const char *reason,
    rex_error *err
)
{
    link_state *link = daemon->links.active;
    exec_stream *waiters[REVERSE_MAX_STREAMS];
    unsigned count;
    unsigned index;
    rex_result result = REX_OK;

    /* Detach link-owned waiters before session removal clears its other streams. */
    reverse_link_detach_release_waiters(link, session, waiters, REVERSE_MAX_STREAMS, &count);
    log_session_event(daemon, REX_LOG_DEBUG, reason, session);
    remove_session(daemon, session, EXEC_DISPOSE_RETIRED);
    for (index = 0U; index < count; ++index) {
        result = reverse_exec_send_control_reply(
            daemon,
            link,
            waiters[index],
            REX_MSG_EXEC_RELEASED,
            err
        );
        if (result != REX_OK)
            return result;
    }
    return REX_OK;
}

void reverse_exec_stream_takeover(exec_stream *stream)
{
    if (stream != NULL && stream->role == REVERSE_STREAM_EXEC && stream->session != NULL)
        reverse_exec_state_mark_in_place(&stream->session->state);
}

void reverse_exec_stream_reset(daemon_state *daemon, exec_stream *stream)
{
    exec_session *session;

    if (stream == NULL || stream->role != REVERSE_STREAM_EXEC || stream->session == NULL)
        return;
    session = stream->session;
    if (session->state.attachment.stream_id != stream->id)
        return;
    if (session->state.attachment.takeover)
        detach_session(daemon, session);
    else
        abandon_session(daemon, session);
}

int reverse_exec_stream_timeout(daemon_state *daemon, exec_stream *stream)
{
    exec_session *session;

    if (stream == NULL || stream->role != REVERSE_STREAM_EXEC || stream->session == NULL
        || stream->session->state.attachment.takeover)
        return 0;
    session = stream->session;
    abandon_session(daemon, session);
    return 1;
}

rex_result reverse_exec_handle_release(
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
    session = find_session_by_id(&daemon->exec, release.daemon_session_id);
    if (session == NULL) {
        reverse_link_begin_request(stream);
        rex_arena_reset(&link->arena);
        return reverse_exec_send_control_reply(daemon, link, stream, REX_MSG_EXEC_RELEASED, err);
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
    reverse_link_begin_request(stream);
    if (release.mode.kind == REX_WIRE_EXEC_RELEASE_MODE_KIND_COMMITTED) {
        if (reverse_exec_state_is_retiring(&session->state)) {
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
        if (!reverse_exec_state_has_terminal(&session->state)
            || session->state.terminal.outcome.kind != REX_WIRE_SOURCE_OUTCOME_KIND_EXITED
            || session->state.terminal.final_offset != release.mode.value.as_committed) {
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
        return reverse_exec_send_control_reply(daemon, link, stream, REX_MSG_EXEC_RELEASED, err);
    }
    reverse_link_wait_release(stream, session);
    if (reverse_exec_state_is_retiring(&session->state)) {
        rex_arena_reset(&link->arena);
        return REX_OK;
    }
    finish_now =
        (session->state.source_phase == EXEC_SOURCE_TERMINAL
         || session->state.source_phase == EXEC_SOURCE_EXITED);
    reverse_exec_state_begin_retire(
        &session->state,
        rex_time_now(),
        daemon->core->config.abandon_timeout_ms,
        !finish_now
    );
    release_output(session);
    log_session_event(daemon, REX_LOG_DEBUG, "session abandon", session);
    if (finish_now) {
        rex_arena_reset(&link->arena);
        return finish_session_retire(daemon, session, "session abandoned", err);
    }
    if (session->proc != NULL)
        rex_proc_kill(session->proc);
    rex_arena_reset(&link->arena);
    return REX_OK;
}

rex_result reverse_exec_handle_stop(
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
    session = find_owned_session(&daemon->exec, link, stop.daemon_session_id);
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
    reverse_link_begin_request(stream);
    if (reverse_exec_state_is_retiring(&session->state)) {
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
    reverse_exec_state_mark_stopping(&session->state);
    if (session->proc != NULL && session->state.source_phase == EXEC_SOURCE_STOPPING)
        rex_proc_kill(session->proc);
    rex_arena_reset(&link->arena);
    return reverse_exec_send_control_reply(daemon, link, stream, REX_MSG_EXEC_STOPPED, err);
}

rex_result reverse_exec_handle_interrupt(
    daemon_state *daemon,
    link_state *link,
    exec_stream *stream,
    rex_view body,
    rex_error *err
)
{
    rex_wire_ExecInterruptRequest request;
    exec_session *session;
    rex_result result;

    rex_arena_reset(&link->arena);
    memset(&request, 0, sizeof(request));
    result = rex_wire_ExecInterruptRequest_decode(
        body,
        &request,
        &link->arena,
        link->protocol_minor,
        err
    );
    if (result != REX_OK) {
        rex_arena_reset(&link->arena);
        return finish_stream_error(
            daemon,
            link,
            stream,
            "invalid_input",
            "bad_request",
            "invalid ExecInterruptRequest body",
            err
        );
    }
    session = find_owned_session(&daemon->exec, link, request.daemon_session_id);
    if (session == NULL || session->proc == NULL
        || reverse_exec_state_is_retiring(&session->state)) {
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
    if (session->state.source_phase == EXEC_SOURCE_STOPPING) {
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
    if (session->state.source_phase == EXEC_SOURCE_EXITED
        || session->state.source_phase == EXEC_SOURCE_TERMINAL) {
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
    rex_proc_interrupt(session->proc);
    rex_arena_reset(&link->arena);
    return send_exec_response(
        daemon,
        link,
        stream,
        REX_MSG_EXEC_INTERRUPT_RESPONSE,
        session->id,
        err
    );
}

rex_result reverse_exec_handle_write_start(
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
    session = find_owned_session(&daemon->exec, link, start.daemon_session_id);
    if (session == NULL || session->proc == NULL
        || reverse_exec_state_is_retiring(&session->state)) {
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
        if (session->state.source_phase == EXEC_SOURCE_STOPPING) {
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
        if (session->state.source_phase == EXEC_SOURCE_EXITED
            || session->state.source_phase == EXEC_SOURCE_TERMINAL) {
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
    reverse_link_begin_input(
        stream,
        session,
        rex_time_add(
            rex_time_now(),
            rex_duration_ms((rex_u64)(daemon->core->config.request_timeout_ms))
        ),
        start.content_bytes
    );
    if (start.content_bytes != 0U && start.content_bytes != 1U && start.content_bytes != 2U
        && start.content_bytes != 6U) {
        reverse_link_reject_input(stream);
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
finish_input_stream(daemon_state *daemon, link_state *link, exec_stream *stream, rex_error *err)
{
    rex_result result;
    exec_session *session = stream->session;

    if (session == NULL || session->proc == NULL
        || reverse_exec_state_is_retiring(&session->state)) {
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
    if (session->state.source_phase == EXEC_SOURCE_STOPPING && stream->content_bytes != 0U) {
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
    result =
        send_exec_response(daemon, link, stream, REX_MSG_EXEC_WRITE_RESPONSE, session->id, err);
    return result;
}

rex_result reverse_exec_process_stream_closed(
    daemon_state *daemon,
    link_state *link,
    exec_stream *stream,
    rex_error *err
)
{
    if (stream->role == REVERSE_STREAM_REPLY || stream->role == REVERSE_STREAM_RELEASE_WAIT)
        return REX_OK;
    if (stream->role == REVERSE_STREAM_INPUT)
        return finish_input_stream(daemon, link, stream, err);
    if (stream->role == REVERSE_STREAM_EXEC && stream->session != NULL
        && stream->session->state.attachment.stream_id == stream->id)
        detach_session(daemon, stream->session);
    reverse_link_clear_stream(link, stream);
    return REX_OK;
}

void reverse_exec_publish_terminal(
    daemon_state *daemon,
    exec_session *session,
    const rex_source_view *view
)
{
    rex_wire_SourceTerminal *terminal = &session->state.terminal;
    rex_wire_ProcessExit process_exit;

    REX_UNUSED(daemon);
    if (session->state.retire.phase != EXEC_RETIRE_NONE
        || session->state.source_phase != EXEC_SOURCE_EXITED || view->capture == REX_CAPTURE_OPEN)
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
    reverse_exec_state_mark_terminal(&session->state);
}

rex_result send_terminal(link_state *link, exec_session *session, rex_error *err)
{
    rex_buf body;
    rex_result result;

    if (!reverse_exec_state_has_terminal(&session->state)
        || session->state.attachment.terminal_sent)
        return REX_OK;
    if (link == NULL || session->state.attachment.stream_id == 0U)
        return REX_OK;
    if (!reverse_link_stream_is_open(link, session->state.attachment.stream_id))
        return REX_OK;
    rex_buf_init(&body);
    result =
        rex_wire_SourceTerminal_write(&body, &session->state.terminal, link->protocol_minor, err);
    if (result == REX_OK)
        result = reverse_link_send_message(
            link,
            session->state.attachment.stream_id,
            REX_MSG_EXEC_TERMINAL,
            &body,
            err
        );
    rex_buf_free(&body);
    if (result == REX_ERR_AGAIN)
        return REX_OK;
    if (result == REX_OK) {
        session->state.attachment.terminal_sent = 1;
        result = reverse_link_finish_stream(link, session->state.attachment.stream_id, err);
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
    if (session->state.retire.phase != EXEC_RETIRE_NONE || link == NULL
        || session->state.attachment.stream_id == 0U)
        return REX_OK;
    if (!reverse_link_has_mux(link))
        return REX_OK;
    view = session_source(session);
    if (view.start != REX_START_OK)
        return REX_OK;
    if (!session->state.attachment.opened) {
        result = send_exec_opened(daemon, link, session, err);
        if (result == REX_ERR_AGAIN)
            return REX_OK;
        if (result != REX_OK)
            return result;
        session->state.attachment.opened = 1;
        *made_progress = REX_TRUE;
    }
    if (!session->state.attachment.takeover)
        return REX_OK;
    view = session_source(session);
    if (!session->state.attachment.replay_sent) {
        rex_wire_ReplayInfo replay;
        rex_buf body;

        memset(&replay, 0, sizeof(replay));
        replay.earliest_offset = view.earliest_offset;
        replay.total_bytes = view.next_offset;
        rex_buf_init(&body);
        result = rex_wire_ReplayInfo_write(&body, &replay, link->protocol_minor, err);
        if (result == REX_OK)
            result = reverse_link_send_message(
                link,
                session->state.attachment.stream_id,
                REX_MSG_REPLAY_INFO,
                &body,
                err
            );
        rex_buf_free(&body);
        if (result == REX_ERR_AGAIN)
            return REX_OK;
        if (result != REX_OK)
            return result;
        session->state.attachment.replay_sent = 1;
        *made_progress = REX_TRUE;
    }
    while (budget != 0U) {
        rex_size chunk;
        rex_size copied;
        rex_u64 from_offset;
        rex_u32 window;
        rex_wire_ExecOutputChunk text;
        rex_buf body;

        if (!reverse_link_stream_is_open(link, session->state.attachment.stream_id)) {
            detach_session(daemon, session);
            return REX_OK;
        }
        window = reverse_link_output_capacity(link, session->state.attachment.stream_id);
        chunk = window > REVERSE_OUTPUT_WINDOW_MARGIN ? window - REVERSE_OUTPUT_WINDOW_MARGIN : 0U;
        if (chunk > budget)
            chunk = budget;
        if (chunk > daemon->exec.output_capacity)
            chunk = daemon->exec.output_capacity;
        from_offset = session->state.attachment.sent_offset;
        for (;;) {
            copied = rex_source_read(
                session->source,
                from_offset,
                daemon->exec.output_buffer,
                chunk,
                &view
            );
            if (from_offset < view.earliest_offset) {
                from_offset = view.earliest_offset;
                continue;
            }
            /* Ring eviction can leave continuation bytes at its oldest
               offset. Include them in the explicit replay gap. */
            if (from_offset == view.earliest_offset && copied != 0U
                && (((rex_u8)daemon->exec.output_buffer[0] & 0xC0U) == 0x80U)) {
                rex_size skip = 0U;

                while (skip < copied && ((rex_u8)daemon->exec.output_buffer[skip] & 0xC0U) == 0x80U)
                    ++skip;
                from_offset += skip;
                continue;
            }
            break;
        }
        if (session->state.attachment.sent_offset < from_offset) {
            rex_wire_GapInfo gap;

            memset(&gap, 0, sizeof(gap));
            gap.from_offset = session->state.attachment.sent_offset;
            gap.to_offset = from_offset;
            gap.reason = REX_WIRE_GAP_REASON_REPLAY_OVERFLOW;
            rex_buf_init(&body);
            result = rex_wire_GapInfo_write(&body, &gap, link->protocol_minor, err);
            if (result == REX_OK)
                result = reverse_link_send_message(
                    link,
                    session->state.attachment.stream_id,
                    REX_MSG_EXEC_GAP,
                    &body,
                    err
                );
            rex_buf_free(&body);
            if (result == REX_ERR_AGAIN)
                return REX_OK;
            if (result != REX_OK)
                return result;
            session->state.attachment.sent_offset = gap.to_offset;
            *made_progress = REX_TRUE;
            continue;
        }
        copied = output_text_prefix((const rex_u8 *)daemon->exec.output_buffer, copied);
        if (copied == 0U)
            break;
        memset(&text, 0, sizeof(text));
        text.from_offset = session->state.attachment.sent_offset;
        text.text.data = daemon->exec.output_buffer;
        text.text.len = copied;
        result = reverse_link_begin_message(
            &body,
            rex_wire_ExecOutputChunk_size(&text, link->protocol_minor),
            err
        );
        if (result == REX_OK)
            result = rex_wire_ExecOutputChunk_write(&body, &text, link->protocol_minor, err);
        if (result == REX_OK)
            result = reverse_link_send_message(
                link,
                session->state.attachment.stream_id,
                REX_MSG_EXEC_OUTPUT_CHUNK,
                &body,
                err
            );
        rex_buf_free(&body);
        if (result == REX_ERR_AGAIN)
            return REX_OK;
        if (result != REX_OK)
            return result;
        session->state.attachment.sent_offset += copied;
        result = rex_source_submit(session->source, session->state.attachment.sent_offset);
        if (result != REX_OK)
            return result;
        budget -= copied;
        *made_progress = REX_TRUE;
    }
    if (session->state.attachment.sent_offset == view.next_offset) {
        int delivered = session->state.attachment.terminal_sent;

        result = send_terminal(link, session, err);
        if (result != REX_OK)
            return result;
        if (!delivered && session->state.attachment.terminal_sent)
            *made_progress = REX_TRUE;
    }
    return result;
}

static rex_result
fail_started_session(daemon_state *daemon, link_state *link, exec_session *session, rex_error *err)
{
    rex_source_view view = session_source(session);
    const char *kind;
    const char *code;
    char message[160];
    rex_result result;

    if (view.start_result == REX_ERR_TIMEOUT) {
        kind = "timeout";
        code = "request_timeout";
        rex_strlcpy(message, "shell start timed out", sizeof(message));
    } else if (view.start_result == REX_ERR_INVALID) {
        kind = "invalid_input";
        code = "bad_request";
        if (view.start_native != 0UL)
            rex_strlcpy(message, strerror((int)view.start_native), sizeof(message));
        else
            rex_strlcpy(message, "unable to start the shell", sizeof(message));
    } else {
        kind = "internal";
        code = "internal_error";
        rex_strlcpy(message, "unable to start the command", sizeof(message));
    }
    result = reverse_link_finish_stream_error(
        daemon,
        link,
        session->state.attachment.stream_id,
        kind,
        code,
        message,
        err
    );
    return result == REX_ERR_AGAIN ? REX_OK : result;
}

rex_result
reverse_exec_flush_sessions(daemon_state *daemon, rex_bool *made_progress, rex_error *err)
{
    link_state *link = daemon->links.active;
    exec_session *start;
    exec_session *session;
    rex_result result;

    *made_progress = REX_FALSE;
    start = (daemon->exec.flush_cursor != NULL) ? daemon->exec.flush_cursor : daemon->exec.sessions;
    if (start == NULL)
        return REX_OK;
    session = start;
    for (;;) {
        rex_bool one = REX_FALSE;
        rex_bool removed = REX_FALSE;

        if (session == NULL)
            break;
        if (link != NULL && !session->state.attachment.opened
            && session->state.attachment.stream_id != 0U) {
            rex_source_view view = session_source(session);

            if (view.start == REX_START_FAILED) {
                if (reverse_link_stream_is_open(link, session->state.attachment.stream_id)) {
                    result = fail_started_session(daemon, link, session, err);
                    if (result != REX_OK)
                        return result;
                }
                remove_session(daemon, session, EXEC_DISPOSE_TERMINATE);
                *made_progress = REX_TRUE;
                removed = REX_TRUE;
            }
        }
        if (removed) {
            start = daemon->exec.sessions;
            session = start;
            continue;
        }
        result = send_session_output(daemon, link, session, &one, err);
        if (result != REX_OK)
            return result;
        if (one)
            *made_progress = REX_TRUE;
        session = (session->next != NULL) ? session->next : daemon->exec.sessions;
        if (session == NULL || session == start)
            break;
    }
    daemon->exec.flush_cursor =
        (start != NULL && start->next != NULL) ? start->next : daemon->exec.sessions;
    return REX_OK;
}

rex_result reverse_exec_handle_port_event(daemon_state *daemon, rex_event *event, rex_error *err)
{
    exec_session *session = find_session_by_token(&daemon->exec, event->token);
    rex_source_view view;

    if (session == NULL || session->source != event->source)
        return REX_OK;
    view = session_source(session);
    if (view.process != REX_PROCESS_RUNNING) {
        if (reverse_exec_state_is_retiring(&session->state))
            return finish_session_retire(daemon, session, "session abandoned", err);
        if (session->state.retire.phase == EXEC_RETIRE_NONE
            && (session->state.source_phase == EXEC_SOURCE_RUNNING
                || session->state.source_phase == EXEC_SOURCE_STOPPING)) {
            reverse_exec_state_mark_exited(
                &session->state,
                rex_time_now(),
                view.capture == REX_CAPTURE_OPEN
            );
        }
    }
    if (view.capture != REX_CAPTURE_OPEN)
        reverse_exec_state_capture_closed(&session->state);
    reverse_exec_publish_terminal(daemon, session, &view);
    return REX_OK;
}

static rex_result reap_retiring_sessions(daemon_state *daemon, rex_error *err)
{
    exec_session *session = daemon->exec.sessions;

    while (session != NULL) {
        exec_session *next = session->next;

        if (reverse_exec_state_is_retiring(&session->state)) {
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

rex_result reverse_exec_process_port_events(daemon_state *daemon, rex_error *err)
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
        result = reverse_exec_handle_port_event(daemon, &event, err);
        memset(&event, 0, sizeof(event));
        ++count;
        if (result != REX_OK)
            return result;
    }
    return reap_retiring_sessions(daemon, err);
}

rex_result expire_retires(daemon_state *daemon, rex_time now, rex_error *err)
{
    exec_session *session = daemon->exec.sessions;

    while (session != NULL) {
        exec_session *next = session->next;

        if (reverse_exec_state_is_retiring(&session->state)
            && !rex_time_is_unset(session->state.retire.deadline)
            && rex_time_reached(now, session->state.retire.deadline)) {
            rex_result result =
                finish_session_retire(daemon, session, "session abandon timeout", err);
            if (result != REX_OK)
                return result;
        }
        session = next;
    }
    return REX_OK;
}

void begin_bounded_abandon(
    daemon_state *daemon,
    exec_session *session,
    rex_time now,
    const char *reason,
    rex_log_level level
)
{
    rex_source_view view = session_source(session);

    reverse_exec_state_begin_retire(
        &session->state,
        now,
        daemon->core->config.abandon_timeout_ms,
        view.process == REX_PROCESS_RUNNING
    );
    release_output(session);
    log_session_event(daemon, level, reason, session);
    if (session->proc != NULL && view.process == REX_PROCESS_RUNNING)
        rex_proc_kill(session->proc);
}

static void expire_retention(daemon_state *daemon, rex_time now)
{
    exec_session *session = daemon->exec.sessions;
    rex_u64 ttl_ms = (rex_u64)daemon->core->config.broker_disconnect_ttl_seconds * 1000U;

    while (session != NULL) {
        exec_session *next = session->next;

        if (reverse_exec_state_is_retiring(&session->state)
            || rex_time_is_unset(session->state.detached_since)
            || rex_duration_value(rex_time_since(session->state.detached_since, now)) < ttl_ms) {
            session = next;
            continue;
        }
        if (session->state.retire.phase == EXEC_RETIRE_NONE
            && (session->state.source_phase == EXEC_SOURCE_RUNNING
                || session->state.source_phase == EXEC_SOURCE_STOPPING)) {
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

    for (session = daemon->exec.sessions; session != NULL; session = session->next) {
        if (session->state.retire.phase != EXEC_RETIRE_NONE
            || session->state.source_phase != EXEC_SOURCE_EXITED
            || rex_time_is_unset(session->state.drain_deadline)
            || rex_time_before(now, session->state.drain_deadline))
            continue;
        reverse_exec_state_capture_closed(&session->state);
        if (session->proc != NULL && session_source(session).capture == REX_CAPTURE_OPEN)
            rex_proc_finish_output(session->proc);
        log_session_event(daemon, REX_LOG_DEBUG, "session output drained", session);
    }
    return REX_OK;
}

rex_result reverse_exec_expire_sessions(daemon_state *daemon, rex_time now, rex_error *err)
{
    {
        rex_result result = expire_retires(daemon, now, err);
        if (result != REX_OK)
            return result;
    }
    expire_retention(daemon, now);
    return expire_output_drains(daemon, now);
}

void shutdown_sessions(daemon_state *daemon)
{
    exec_session *session = daemon->exec.sessions;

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
    daemon->exec.sessions = NULL;
    daemon->exec.flush_cursor = NULL;
}

void reverse_exec_runtime_shutdown(daemon_state *daemon)
{
    shutdown_sessions(daemon);
    free(daemon->exec.output_buffer);
    daemon->exec.output_buffer = NULL;
    daemon->exec.output_capacity = 0U;
}

void detach_sessions(daemon_state *daemon, rex_time now)
{
    exec_session *session;

    for (session = daemon->exec.sessions; session != NULL; session = session->next) {
        reverse_exec_state_mark_detached(&session->state, now);
        log_session_event(daemon, REX_LOG_DEBUG, "session detached", session);
    }
}

/* A broker reconnect re-adopts its live sessions even when they are not
   resumed immediately, so retention counts from the latest disconnect. */
void reattach_owned_sessions(daemon_state *daemon, link_state *link)
{
    exec_session *session;

    if (link == NULL || link->broker_id[0] == '\0')
        return;
    for (session = daemon->exec.sessions; session != NULL; session = session->next) {
        if (reverse_exec_state_is_retiring(&session->state) || session->owner_broker_id[0] == '\0'
            || !session_owned_by_link(link, session))
            continue;
        if (rex_time_is_unset(session->state.detached_since))
            continue;
        reverse_exec_state_mark_reattached(&session->state);
        log_session_event(daemon, REX_LOG_DEBUG, "session reattached", session);
    }
}

/* Exec lifecycle transitions are kept beside their session owner. */

int reverse_exec_state_has_terminal(const reverse_exec_state *state)
{
    return state->source_phase == EXEC_SOURCE_TERMINAL;
}

int reverse_exec_state_is_retiring(const reverse_exec_state *state)
{
    return state->retire.phase == EXEC_RETIRE_ABANDONING;
}

void reverse_exec_state_init(reverse_exec_state *state, rex_u32 stream_id)
{
    memset(state, 0, sizeof(*state));
    state->attachment.stream_id = stream_id;
    state->source_phase = EXEC_SOURCE_RUNNING;
    state->retire.phase = EXEC_RETIRE_NONE;
}

void reverse_exec_state_reset_attachment(reverse_exec_state *state, rex_u32 stream_id)
{
    state->attachment.stream_id = stream_id;
    state->attachment.opened = 0;
    state->attachment.takeover = 0;
    state->attachment.replay_sent = 0;
    state->attachment.terminal_sent = 0;
    /* Keep sent_offset on detach: source backpressure follows the last reader. */
}

void reverse_exec_state_begin_resume(
    reverse_exec_state *state,
    rex_u32 stream_id,
    rex_u64 from_offset
)
{
    reverse_exec_state_reset_attachment(state, stream_id);
    state->attachment.takeover = 1;
    state->detached_since = rex_time_from_ms(0U);
    state->attachment.sent_offset = from_offset;
}

void reverse_exec_state_mark_in_place(reverse_exec_state *state)
{
    state->attachment.takeover = 1;
    state->detached_since = rex_time_from_ms(0U);
}

void reverse_exec_state_mark_detached(reverse_exec_state *state, rex_time now)
{
    if (reverse_exec_state_is_retiring(state))
        return;
    reverse_exec_state_reset_attachment(state, 0U);
    if (rex_time_is_unset(state->detached_since))
        state->detached_since = now;
}

void reverse_exec_state_mark_reattached(reverse_exec_state *state)
{
    if (!rex_time_is_unset(state->detached_since))
        state->detached_since = rex_time_from_ms(0U);
}

void reverse_exec_state_mark_stopping(reverse_exec_state *state)
{
    if (state->source_phase == EXEC_SOURCE_RUNNING)
        state->source_phase = EXEC_SOURCE_STOPPING;
}

void reverse_exec_state_begin_retire(
    reverse_exec_state *state,
    rex_time now,
    rex_u32 timeout_ms,
    int process_running
)
{
    state->retire.phase = EXEC_RETIRE_ABANDONING;
    state->detached_since = rex_time_from_ms(0U);
    state->retire.deadline = rex_time_add(now, rex_duration_ms(timeout_ms));
    if (!process_running)
        state->retire.deadline = now;
    state->drain_deadline = rex_time_from_ms(0U);
}

void reverse_exec_state_mark_exited(reverse_exec_state *state, rex_time now, int capture_open)
{
    if (reverse_exec_state_is_retiring(state))
        return;
    if (state->source_phase != EXEC_SOURCE_RUNNING && state->source_phase != EXEC_SOURCE_STOPPING)
        return;
    state->source_phase = EXEC_SOURCE_EXITED;
    state->drain_deadline = capture_open
                                ? rex_time_add(now, rex_duration_ms(REVERSE_OUTPUT_DRAIN_MS))
                                : rex_time_from_ms(0U);
}

void reverse_exec_state_capture_closed(reverse_exec_state *state)
{
    state->drain_deadline = rex_time_from_ms(0U);
}

void reverse_exec_state_mark_terminal(reverse_exec_state *state)
{
    state->attachment.terminal_sent = 0;
    state->drain_deadline = rex_time_from_ms(0U);
    state->source_phase = EXEC_SOURCE_TERMINAL;
}
