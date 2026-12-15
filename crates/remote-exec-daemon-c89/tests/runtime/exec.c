#include "../support/runtime_fixture.h"

static void check_error_spec(
    runtime_fixture *fixture,
    rex_u32 id,
    const char *kind,
    const char *code,
    rex_bool retryable
);
static void set_session_owner(runtime_fixture *fixture, exec_session *session);
static void peer_stream_close(runtime_fixture *fixture, rex_u32 id, rex_u16 flags);

static void test_capture_event_order(void)
{
    runtime_fixture fixture;
    exec_session *session;
    rex_wire_SourceTerminal terminal;
    unsigned exit_first;
    unsigned failed;

    for (exit_first = 0U; exit_first < 2U; ++exit_first) {
        for (failed = 0U; failed < 2U; ++failed) {
            test_source_change end = failed ? TEST_CAPTURE_ERROR : TEST_CAPTURE_EOF;

            fixture_open(&fixture);
            session = fixture_session(&fixture);
            post_output(&fixture, session->token, "head");
            if (exit_first) {
                post_event(&fixture, session->token, TEST_PROCESS_EXIT, 7);
                CHECK(session->state.source_phase == EXEC_SOURCE_EXITED);
                CHECK(!rex_time_is_unset(session->state.drain_deadline));
                CHECK(!reverse_exec_state_has_terminal(&session->state));
                post_output(&fixture, session->token, "tail");
                post_event(&fixture, session->token, end, 0);
            } else {
                post_event(&fixture, session->token, end, 0);
                CHECK(session->state.source_phase == EXEC_SOURCE_RUNNING);
                CHECK(!reverse_exec_state_has_terminal(&session->state));
                post_event(&fixture, session->token, TEST_PROCESS_EXIT, 7);
            }
            CHECK(reverse_exec_state_has_terminal(&session->state));
            CHECK(session->state.terminal.final_offset == (exit_first ? 8U : 4U));
            CHECK(
                session->state.terminal.outcome.kind
                == (failed ? REX_WIRE_SOURCE_OUTCOME_KIND_CAPTURE_FAILED
                           : REX_WIRE_SOURCE_OUTCOME_KIND_EXITED)
            );
            CHECK(rex_time_is_unset(session->state.drain_deadline));
            terminal = session->state.terminal;
            post_event(&fixture, session->token, TEST_CAPTURE_ERROR, 0);
            post_event(&fixture, session->token, TEST_PROCESS_EXIT, 99);
            post_output(&fixture, session->token, "late");
            CHECK(memcmp(&terminal, &session->state.terminal, sizeof(terminal)) == 0);
            CHECK(session_source(session).next_offset == terminal.final_offset);
            fixture_close(&fixture);
        }
    }
}

static void test_abandoned_source_late_events(void)
{
    runtime_fixture fixture;
    exec_session *session;
    rex_u64 token;
    unsigned exited;

    for (exited = 0U; exited < 2U; ++exited) {
        fixture_open(&fixture);
        session = fixture_session(&fixture);
        token = session->token;
        post_output(&fixture, token, "saved");
        if (exited)
            post_event(&fixture, token, TEST_PROCESS_EXIT, 0);
        abandon_session(&fixture.daemon, session);
        CHECK(reverse_exec_state_is_retiring(&session->state));
        CHECK(find_session_by_token(&fixture.daemon.exec, token) == session);
        CHECK(session->state.source_phase == (exited ? EXEC_SOURCE_EXITED : EXEC_SOURCE_RUNNING));
        CHECK(session_source(session).capture == REX_CAPTURE_CANCELLED);
        CHECK(!reverse_exec_state_has_terminal(&session->state));
        CHECK(session_source(session).next_offset == 5U);
        if (exited) {
            CHECK(expire_retires(&fixture.daemon, session->state.retire.deadline, NULL) == REX_OK);
        } else {
            post_event(&fixture, token, TEST_CAPTURE_EOF, 0);
            post_event(&fixture, token, TEST_CAPTURE_ERROR, 0);
            post_output(&fixture, token, "discarded");
            CHECK(!reverse_exec_state_has_terminal(&session->state));
            CHECK(reverse_exec_state_is_retiring(&session->state));
            CHECK(session_source(session).next_offset == 5U);
            post_event(&fixture, token, TEST_PROCESS_EXIT, 0);
        }
        CHECK(fixture.daemon.exec.sessions == NULL);
        fixture_close(&fixture);
    }
}

static void test_cleanup_survives_detach(void)
{
    runtime_fixture fixture;
    exec_session *completed;
    exec_session *retiring;
    rex_wire_SourceTerminal terminal;
    rex_u64 token;
    rex_u64 deadline;
    unsigned exit_first;

    for (exit_first = 0U; exit_first < 2U; ++exit_first) {
        fixture_open(&fixture);
        completed = fixture_session(&fixture);
        post_output(&fixture, completed->token, "saved output");
        post_event(&fixture, completed->token, TEST_PROCESS_EXIT, 0);
        post_event(&fixture, completed->token, TEST_CAPTURE_EOF, 0);
        terminal = completed->state.terminal;
        completed->state.attachment.stream_id = 121U;
        completed->state.attachment.opened = 1;
        completed->state.attachment.takeover = 1;
        completed->state.attachment.replay_sent = 1;
        completed->state.attachment.sent_offset = session_source(completed).next_offset;
        completed->state.attachment.terminal_sent = 1;
        retiring = fixture_session(&fixture);
        token = retiring->token;
        begin_bounded_abandon(
            &fixture.daemon,
            retiring,
            rex_time_from_ms(100U),
            "test bounded abandon",
            REX_LOG_DEBUG
        );
        deadline = rex_time_ms(retiring->state.retire.deadline);
        detach_sessions(&fixture.daemon, rex_time_from_ms(101U));
        CHECK(rex_time_ms(retiring->state.retire.deadline) == deadline);
        CHECK(reverse_exec_state_is_retiring(&retiring->state));
        CHECK(!completed->state.attachment.terminal_sent);
        CHECK(completed->state.attachment.stream_id == 0U);
        CHECK(!completed->state.attachment.opened);
        CHECK(!completed->state.attachment.takeover);
        CHECK(!completed->state.attachment.replay_sent);
        CHECK(completed->state.attachment.sent_offset == session_source(completed).next_offset);
        CHECK(memcmp(&terminal, &completed->state.terminal, sizeof(terminal)) == 0);
        post_event(&fixture, token, TEST_CAPTURE_EOF, 0);
        post_event(&fixture, token, TEST_CAPTURE_ERROR, 0);
        CHECK(!reverse_exec_state_has_terminal(&retiring->state));
        if (exit_first) {
            post_event(&fixture, token, TEST_PROCESS_EXIT, 0);
        } else {
            CHECK(expire_retires(&fixture.daemon, rex_time_from_ms(deadline - 1U), NULL) == REX_OK);
            CHECK(find_session_by_token(&fixture.daemon.exec, token) == retiring);
            CHECK(expire_retires(&fixture.daemon, rex_time_from_ms(deadline), NULL) == REX_OK);
        }
        CHECK(find_session_by_token(&fixture.daemon.exec, token) == NULL);
        post_output(&fixture, token, "after removal");
        fixture_close(&fixture);
    }
}

static void check_error_spec(
    runtime_fixture *fixture,
    rex_u32 id,
    const char *kind,
    const char *code,
    rex_bool retryable
)
{
    rex_yamux_frame frame;
    int found = 0;

    while (rex_yamux_next_frame(fixture->link.mux, &frame)) {
        rex_yamux_header header;

        CHECK(
            rex_yamux_decode_header(
                frame.header,
                sizeof(frame.header),
                REX_YAMUX_MAX_FRAME_DATA,
                &header
            )
            == REX_YAMUX_HEADER_OK
        );
        if (header.stream_id == id && frame.body_len != 0U) {
            rex_message_kind message;
            rex_view body;
            rex_size consumed;
            rex_wire_ErrorReply error;
            rex_arena arena;

            CHECK(
                rex_envelope_decode(
                    view_of(frame.body, frame.body_len),
                    &message,
                    &body,
                    &consumed,
                    NULL
                )
                == REX_ENVELOPE_OK
            );
            CHECK(message == REX_MSG_ERROR);
            rex_arena_init(&arena);
            CHECK(rex_wire_ErrorReply_decode(body, &error, &arena, 0U, NULL) == REX_OK);
            if (!text_is(error.kind, kind) || !text_is(error.code, code))
                fprintf(
                    stderr,
                    "error spec mismatch: kind=[%.*s] code=[%.*s] want kind=[%s] code=[%s]\n",
                    (int)error.kind.len,
                    error.kind.data,
                    (int)error.code.len,
                    error.code.data,
                    kind,
                    code
                );
            CHECK(text_is(error.kind, kind));
            CHECK(text_is(error.code, code));
            CHECK(error.retryable == retryable);
            rex_arena_reset(&arena);
            ++found;
        }
        rex_yamux_frame_release(&frame);
    }
    CHECK(found == 1);
}

static void test_exec_error_spec(void)
{
    static const struct {
        const char *code;
        const char *kind;
        rex_bool retryable;
    } cases[] = {
        {"bad_request", "invalid_input", REX_FALSE},
        {"unknown_session", "not_found", REX_FALSE},
        {"request_timeout", "timeout", REX_TRUE},
        {"busy", "unavailable", REX_TRUE},
        {"exec_session_limit_exceeded", "resource_exhausted", REX_FALSE},
        {"tty_unsupported", "unsupported", REX_FALSE},
        {"unauthorized", "permission_denied", REX_FALSE},
        {"exec_session_closing", "conflict", REX_FALSE},
        {"exec_session_exited", "conflict", REX_FALSE},
        {"invalid_non_pty_input", "invalid_input", REX_FALSE},
        {"internal_error", "internal", REX_FALSE},
    };
    runtime_fixture fixture;
    rex_u32 unknown_id;
    exec_stream *stream;
    unsigned index;

    fixture_open(&fixture);
    fixture.link.state = REVERSE_DONE;

    for (index = 0U; index < sizeof(cases) / sizeof(cases[0]); ++index) {
        rex_u32 id;

        CHECK(rex_yamux_open_stream(fixture.link.mux, &id, NULL) == REX_OK);
        stream = open_stream(&fixture.link, id);
        CHECK(stream != NULL);
        /* A deliberately incorrect caller kind proves that the generated
           contract catalogue, rather than the fallback argument, is used. */
        CHECK(
            finish_stream_error(
                &fixture.daemon,
                &fixture.link,
                stream,
                "internal",
                cases[index].code,
                "catalogue mapping",
                NULL
            )
            == REX_OK
        );
        check_error_spec(
            &fixture,
            id,
            cases[index].kind,
            cases[index].code,
            cases[index].retryable
        );
    }

    CHECK(rex_yamux_open_stream(fixture.link.mux, &unknown_id, NULL) == REX_OK);
    stream = open_stream(&fixture.link, unknown_id);
    CHECK(stream != NULL);
    CHECK(
        finish_stream_error(
            &fixture.daemon,
            &fixture.link,
            stream,
            "unavailable",
            "c89_unknown_code",
            "unknown",
            NULL
        )
        == REX_OK
    );
    check_error_spec(&fixture, unknown_id, "unavailable", "c89_unknown_code", REX_FALSE);

    fixture_close(&fixture);
}

static void test_exec_control_rejections(void)
{
    runtime_fixture fixture;
    rex_wire_ExecOpen open;
    rex_wire_ExecStop stop;
    rex_wire_ExecWriteStart start;
    rex_buf body;
    rex_arena arena;
    exec_stream *stream;
    rex_u32 id;
    static const rex_u8 invalid[] = {0xFFU};

    fixture_open(&fixture);
    rex_buf_init(&body);
    rex_arena_init(&arena);

    CHECK(rex_yamux_open_stream(fixture.link.mux, &id, NULL) == REX_OK);
    rex_yamux_discard_output(fixture.link.mux);
    stream = open_stream(&fixture.link, id);
    CHECK(stream != NULL);
    CHECK(
        reverse_exec_handle_open(
            &fixture.daemon,
            &fixture.link,
            stream,
            view_of(invalid, sizeof(invalid)),
            NULL
        )
        == REX_OK
    );
    check_error_spec(&fixture, id, "invalid_input", "bad_request", REX_FALSE);

    CHECK(rex_yamux_open_stream(fixture.link.mux, &id, NULL) == REX_OK);
    rex_yamux_discard_output(fixture.link.mux);
    stream = open_stream(&fixture.link, id);
    CHECK(stream != NULL);
    memset(&open, 0, sizeof(open));
    open.kind = REX_WIRE_EXEC_OPEN_KIND_RESUME;
    open.value.as_resume.daemon_session_id = str_of("missing");
    open.value.as_resume.from_offset = 0U;
    CHECK(rex_wire_ExecOpen_write(&body, &open, 0U, NULL) == REX_OK);
    CHECK(
        reverse_exec_handle_open(
            &fixture.daemon,
            &fixture.link,
            stream,
            view_of(body.data, body.len),
            NULL
        )
        == REX_OK
    );
    check_error_spec(&fixture, id, "not_found", "unknown_session", REX_FALSE);
    rex_buf_clear(&body);

    CHECK(rex_yamux_open_stream(fixture.link.mux, &id, NULL) == REX_OK);
    rex_yamux_discard_output(fixture.link.mux);
    stream = open_stream(&fixture.link, id);
    CHECK(stream != NULL);
    CHECK(
        reverse_exec_handle_stop(
            &fixture.daemon,
            &fixture.link,
            stream,
            view_of(invalid, sizeof(invalid)),
            NULL
        )
        == REX_OK
    );
    check_error_spec(&fixture, id, "invalid_input", "bad_request", REX_FALSE);

    CHECK(rex_yamux_open_stream(fixture.link.mux, &id, NULL) == REX_OK);
    rex_yamux_discard_output(fixture.link.mux);
    stream = open_stream(&fixture.link, id);
    CHECK(stream != NULL);
    memset(&stop, 0, sizeof(stop));
    stop.daemon_session_id = str_of("missing");
    stop.cause = REX_WIRE_EXEC_CLOSE_CAUSE_STOPPED;
    CHECK(rex_wire_ExecStop_write(&body, &stop, 0U, NULL) == REX_OK);
    CHECK(
        reverse_exec_handle_stop(
            &fixture.daemon,
            &fixture.link,
            stream,
            view_of(body.data, body.len),
            NULL
        )
        == REX_OK
    );
    check_error_spec(&fixture, id, "not_found", "unknown_session", REX_FALSE);
    rex_buf_clear(&body);

    CHECK(rex_yamux_open_stream(fixture.link.mux, &id, NULL) == REX_OK);
    rex_yamux_discard_output(fixture.link.mux);
    stream = open_stream(&fixture.link, id);
    CHECK(stream != NULL);
    CHECK(
        reverse_exec_handle_release(
            &fixture.daemon,
            &fixture.link,
            stream,
            view_of(invalid, sizeof(invalid)),
            NULL
        )
        == REX_OK
    );
    check_error_spec(&fixture, id, "invalid_input", "bad_request", REX_FALSE);

    CHECK(rex_yamux_open_stream(fixture.link.mux, &id, NULL) == REX_OK);
    rex_yamux_discard_output(fixture.link.mux);
    stream = open_stream(&fixture.link, id);
    CHECK(stream != NULL);
    CHECK(
        reverse_exec_handle_write_start(
            &fixture.daemon,
            &fixture.link,
            stream,
            view_of(invalid, sizeof(invalid)),
            NULL
        )
        == REX_OK
    );
    check_error_spec(&fixture, id, "invalid_input", "bad_request", REX_FALSE);

    CHECK(rex_yamux_open_stream(fixture.link.mux, &id, NULL) == REX_OK);
    rex_yamux_discard_output(fixture.link.mux);
    stream = open_stream(&fixture.link, id);
    CHECK(stream != NULL);
    memset(&start, 0, sizeof(start));
    start.daemon_session_id = str_of("missing");
    CHECK(rex_wire_ExecWriteStart_write(&body, &start, 0U, NULL) == REX_OK);
    CHECK(
        reverse_exec_handle_write_start(
            &fixture.daemon,
            &fixture.link,
            stream,
            view_of(body.data, body.len),
            NULL
        )
        == REX_OK
    );
    check_error_spec(&fixture, id, "not_found", "unknown_session", REX_FALSE);
    rex_buf_clear(&body);

    rex_buf_free(&body);
    rex_arena_reset(&arena);
    fixture_close(&fixture);
}

static void set_session_owner(runtime_fixture *fixture, exec_session *session)
{
    snprintf(fixture->link.broker_id, sizeof(fixture->link.broker_id), "runtime-test-owner");
    snprintf(
        session->owner_broker_id,
        sizeof(session->owner_broker_id),
        "%s",
        fixture->link.broker_id
    );
}

static void test_exec_lifecycle_rejections_and_spawn_errors(void)
{
    runtime_fixture fixture;
    rex_wire_ExecOpen open;
    rex_wire_ExecWriteStart start;
    rex_buf body;
    rex_arena arena;
    rex_error error;
    exec_session *session;
    exec_stream *stream;
    rex_u32 id;
    unsigned spawn_case;

    fixture_open(&fixture);
    rex_buf_init(&body);
    rex_arena_init(&arena);

    session = fixture_session(&fixture);
    set_session_owner(&fixture, session);
    session->state.retire.phase = EXEC_RETIRE_ABANDONING;
    CHECK(rex_yamux_open_stream(fixture.link.mux, &id, NULL) == REX_OK);
    rex_yamux_discard_output(fixture.link.mux);
    stream = open_stream(&fixture.link, id);
    memset(&open, 0, sizeof(open));
    open.kind = REX_WIRE_EXEC_OPEN_KIND_RESUME;
    open.value.as_resume.daemon_session_id = str_of(session->id);
    CHECK(rex_wire_ExecOpen_write(&body, &open, 0U, NULL) == REX_OK);
    CHECK(
        reverse_exec_handle_open(
            &fixture.daemon,
            &fixture.link,
            stream,
            view_of(body.data, body.len),
            NULL
        )
        == REX_OK
    );
    check_error_spec(&fixture, id, "conflict", "exec_session_closing", REX_FALSE);
    rex_buf_clear(&body);

    for (spawn_case = 0U; spawn_case < 2U; ++spawn_case) {
        rex_result injected = spawn_case == 0U ? REX_ERR_TIMEOUT : REX_ERR_IO;

        CHECK(rex_yamux_open_stream(fixture.link.mux, &id, NULL) == REX_OK);
        rex_yamux_discard_output(fixture.link.mux);
        stream = open_stream(&fixture.link, id);
        memset(&open, 0, sizeof(open));
        open.kind = REX_WIRE_EXEC_OPEN_KIND_START;
        open.value.as_start.cmd = str_of("exit 0");
        CHECK(rex_wire_ExecOpen_write(&body, &open, 0U, NULL) == REX_OK);
        runtime_test.spawn_result = injected;
        rex_error_clear(&error);
        CHECK(
            reverse_exec_handle_open(
                &fixture.daemon,
                &fixture.link,
                stream,
                view_of(body.data, body.len),
                &error
            )
            == REX_OK
        );
        runtime_test.spawn_result = REX_OK;
        check_error_spec(
            &fixture,
            id,
            spawn_case == 0U ? "timeout" : "internal",
            spawn_case == 0U ? "request_timeout" : "internal_error",
            spawn_case == 0U ? REX_TRUE : REX_FALSE
        );
        CHECK(fixture.daemon.exec.sessions == session);
        rex_buf_clear(&body);
    }

    for (spawn_case = 0U; spawn_case < 2U; ++spawn_case) {
        session = fixture_session(&fixture);
        set_session_owner(&fixture, session);
        session->proc = runtime_test_proc(session->source);
        session->state.source_phase = spawn_case == 0U ? EXEC_SOURCE_STOPPING : EXEC_SOURCE_EXITED;
        CHECK(rex_yamux_open_stream(fixture.link.mux, &id, NULL) == REX_OK);
        rex_yamux_discard_output(fixture.link.mux);
        stream = open_stream(&fixture.link, id);
        memset(&start, 0, sizeof(start));
        start.daemon_session_id = str_of(session->id);
        start.content_bytes = 1U;
        CHECK(rex_wire_ExecWriteStart_write(&body, &start, 0U, NULL) == REX_OK);
        CHECK(
            reverse_exec_handle_write_start(
                &fixture.daemon,
                &fixture.link,
                stream,
                view_of(body.data, body.len),
                NULL
            )
            == REX_OK
        );
        check_error_spec(
            &fixture,
            id,
            "conflict",
            spawn_case == 0U ? "exec_session_closing" : "exec_session_exited",
            REX_FALSE
        );
        rex_buf_clear(&body);
    }

    rex_buf_free(&body);
    rex_arena_reset(&arena);
    fixture_close(&fixture);
    runtime_test.spawn_result = REX_OK;
}

static void test_capture_failed_release(void)
{
    runtime_fixture fixture;
    exec_session *session;
    rex_u32 id;

    fixture_open(&fixture);
    session = fixture_session(&fixture);
    post_event(&fixture, session->token, TEST_CAPTURE_ERROR, 0);
    post_event(&fixture, session->token, TEST_PROCESS_EXIT, 1);
    CHECK(reverse_exec_state_has_terminal(&session->state));
    id = issue_release(&fixture, session, 0);
    CHECK(fixture.daemon.exec.sessions == session);
    check_response(&fixture, id, REX_MSG_ERROR);
    id = issue_release(&fixture, session, 1);
    CHECK(fixture.daemon.exec.sessions == NULL);
    check_response(&fixture, id, REX_MSG_EXEC_RELEASED);
    fixture_close(&fixture);
}

static void peer_stream_close(runtime_fixture *fixture, rex_u32 id, rex_u16 flags)
{
    rex_yamux_header header;
    rex_u8 wire[REX_YAMUX_HEADER_LEN];

    memset(&header, 0, sizeof(header));
    header.type = REX_YAMUX_DATA;
    header.stream_id = id;
    header.flags = flags;
    rex_yamux_encode_header(wire, &header);
    CHECK(feed_yamux(fixture->link.mux, wire, sizeof(wire)) == REX_OK);
}

static void test_release_fin_then_reply_backpressure(void)
{
    runtime_fixture fixture;
    exec_session *session;
    exec_stream *stream;
    rex_u64 token;
    rex_u64 deadline;
    rex_u32 first;
    rex_u32 second;
    rex_u8 data[128];
    rex_size accepted;
    unsigned processed;

    fixture_open(&fixture);
    fixture.link.state = REVERSE_DONE;
    (void)blocked_stream(&fixture);
    session = fixture_session(&fixture);
    session->proc = runtime_test_proc(session->source);
    token = session->token;
    runtime_test.kills = runtime_test.retired = 0U;
    first = issue_release(&fixture, session, 1);
    deadline = rex_time_ms(session->state.retire.deadline);
    second = issue_release(&fixture, session, 1);
    CHECK(runtime_test.kills == 1U && runtime_test.retired == 0U);
    CHECK(rex_time_ms(session->state.retire.deadline) == deadline);
    stream = find_stream(&fixture.link, first);
    CHECK(stream != NULL && stream->input.len == 0U);
    CHECK(stream->role == REVERSE_STREAM_RELEASE_WAIT && stream->session == session);
    rex_yamux_discard_output(fixture.link.mux);
    memset(data, 'x', sizeof(data));
    CHECK(
        rex_yamux_write_stream(fixture.link.mux, first, data, sizeof(data), &accepted, NULL)
        == REX_OK
    );
    rex_yamux_discard_output(fixture.link.mux);
    peer_stream_close(&fixture, first, REX_YAMUX_FLAG_FIN);
    CHECK(
        reverse_link_process_yamux_events(&fixture.daemon, &fixture.link, &processed, NULL)
        == REX_OK
    );
    CHECK(find_stream(&fixture.link, first) == stream);
    CHECK(reverse_exec_state_is_retiring(&session->state) && runtime_test.retired == 0U);
    CHECK(rex_yamux_output_bytes(fixture.link.mux) == 0U);
    post_event(&fixture, token, TEST_PROCESS_EXIT, 0);
    CHECK(fixture.daemon.exec.sessions == NULL);
    CHECK(runtime_test.kills == 1U && runtime_test.retired == 1U);
    CHECK(stream->role == REVERSE_STREAM_REPLY && stream->session == NULL);
    CHECK(find_stream(&fixture.link, second) == NULL);
    check_response(&fixture, second, REX_MSG_EXEC_RELEASED);
    CHECK(reverse_link_flush_replies(&fixture.link, NULL) == REX_OK);
    CHECK(stream->role == REVERSE_STREAM_REPLY);
    restore_window(&fixture, first);
    CHECK(reverse_link_flush_replies(&fixture.link, NULL) == REX_OK);
    CHECK(find_stream(&fixture.link, first) == NULL);
    CHECK(!rex_yamux_has_stream(fixture.link.mux, first));
    check_response(&fixture, first, REX_MSG_EXEC_RELEASED);
    CHECK(runtime_test.kills == 1U && runtime_test.retired == 1U);
    fixture_close(&fixture);
}

static void test_cancelled_releases_do_not_exhaust_waiters(void)
{
    runtime_fixture fixture;
    exec_session *session;
    rex_u32 id;
    unsigned index;
    unsigned processed;

    fixture_open(&fixture);
    fixture.link.state = REVERSE_DONE;
    session = fixture_session(&fixture);
    session->proc = runtime_test_proc(session->source);
    runtime_test.kills = runtime_test.retired = 0U;
    for (index = 0U; index < 2U * REVERSE_MAX_STREAMS; ++index) {
        id = issue_release(&fixture, session, 1);
        CHECK(find_stream(&fixture.link, id) != NULL);
        rex_yamux_discard_output(fixture.link.mux);
        peer_stream_close(&fixture, id, REX_YAMUX_FLAG_RST);
        CHECK(
            reverse_link_process_yamux_events(&fixture.daemon, &fixture.link, &processed, NULL)
            == REX_OK
        );
        CHECK(find_stream(&fixture.link, id) == NULL);
        CHECK(reverse_exec_state_is_retiring(&session->state));
        CHECK(rex_yamux_stream_count(fixture.link.mux) == 0U);
    }
    id = issue_release(&fixture, session, 1);
    CHECK(find_stream(&fixture.link, id) != NULL);
    CHECK(runtime_test.kills == 1U && runtime_test.retired == 0U);
    CHECK(expire_retires(&fixture.daemon, session->state.retire.deadline, NULL) == REX_OK);
    CHECK(fixture.daemon.exec.sessions == NULL);
    CHECK(runtime_test.kills == 1U && runtime_test.retired == 1U);
    check_response(&fixture, id, REX_MSG_EXEC_RELEASED);
    fixture_close(&fixture);
}

static void test_release_reset_before_event_dispatch(void)
{
    runtime_fixture fixture;
    exec_session *session;
    rex_u32 id;
    rex_u64 token;
    unsigned processed;

    fixture_open(&fixture);
    fixture.link.state = REVERSE_DONE;
    session = fixture_session(&fixture);
    session->proc = runtime_test_proc(session->source);
    token = session->token;
    id = issue_release(&fixture, session, 1);
    rex_yamux_discard_output(fixture.link.mux);
    peer_stream_close(&fixture, id, REX_YAMUX_FLAG_RST);
    CHECK(!rex_yamux_has_stream(fixture.link.mux, id));
    CHECK(find_stream(&fixture.link, id) != NULL);
    post_event(&fixture, token, TEST_PROCESS_EXIT, 0);
    CHECK(fixture.daemon.exec.sessions == NULL);
    CHECK(find_stream(&fixture.link, id) == NULL);
    CHECK(rex_yamux_output_bytes(fixture.link.mux) == 0U);
    CHECK(
        reverse_link_process_yamux_events(&fixture.daemon, &fixture.link, &processed, NULL)
        == REX_OK
    );
    CHECK(!rex_yamux_failed(fixture.link.mux));
    fixture_close(&fixture);
}

static void test_release_waiter_does_not_survive_link(void)
{
    runtime_fixture fixture;
    exec_session *session;
    exec_stream *unrelated;
    rex_u32 old_id;
    rex_u32 new_id;
    rex_u64 token;
    rex_u64 deadline;

    fixture_open(&fixture);
    fixture.link.state = REVERSE_DONE;
    session = fixture_session(&fixture);
    session->proc = runtime_test_proc(session->source);
    token = session->token;
    old_id = issue_release(&fixture, session, 1);
    deadline = rex_time_ms(session->state.retire.deadline);
    detach_sessions(&fixture.daemon, rex_time_from_ms(101U));
    reverse_link_teardown(&fixture.link);
    CHECK(reverse_exec_state_is_retiring(&session->state));
    CHECK(rex_time_ms(session->state.retire.deadline) == deadline);
    reverse_link_init(&fixture.link);
    fixture.link.state = REVERSE_DONE;
    fixture.link.mux = rex_yamux_create(REX_YAMUX_MODE_CLIENT, NULL, NULL);
    CHECK(fixture.link.mux != NULL);
    CHECK(rex_yamux_open_stream(fixture.link.mux, &new_id, NULL) == REX_OK);
    CHECK(old_id == new_id);
    unrelated = open_stream(&fixture.link, new_id);
    CHECK(unrelated != NULL);
    rex_yamux_discard_output(fixture.link.mux);
    post_event(&fixture, token, TEST_PROCESS_EXIT, 0);
    CHECK(fixture.daemon.exec.sessions == NULL);
    CHECK(find_stream(&fixture.link, new_id) == unrelated);
    CHECK(unrelated->role == REVERSE_STREAM_UNKNOWN);
    CHECK(rex_yamux_has_stream(fixture.link.mux, new_id));
    CHECK(rex_yamux_output_bytes(fixture.link.mux) == 0U);
    fixture_close(&fixture);
}

static void test_release_source_reset_keeps_cleanup(void)
{
    runtime_fixture fixture;
    exec_session *session;
    exec_stream *source;
    rex_u32 source_id;
    rex_u32 release_id;
    rex_u64 token;
    rex_u64 deadline;
    unsigned processed;

    fixture_open(&fixture);
    fixture.link.state = REVERSE_DONE;
    session = fixture_session(&fixture);
    session->proc = runtime_test_proc(session->source);
    token = session->token;
    CHECK(rex_yamux_open_stream(fixture.link.mux, &source_id, NULL) == REX_OK);
    source = open_stream(&fixture.link, source_id);
    CHECK(source != NULL);
    source->role = REVERSE_STREAM_EXEC;
    source->session = session;
    session->state.attachment.stream_id = source_id;
    session->state.attachment.takeover = 1;
    runtime_test.kills = runtime_test.retired = 0U;
    release_id = issue_release(&fixture, session, 1);
    deadline = rex_time_ms(session->state.retire.deadline);
    rex_yamux_discard_output(fixture.link.mux);
    peer_stream_close(&fixture, source_id, REX_YAMUX_FLAG_RST);
    CHECK(
        reverse_link_process_yamux_events(&fixture.daemon, &fixture.link, &processed, NULL)
        == REX_OK
    );
    CHECK(find_stream(&fixture.link, source_id) == NULL);
    CHECK(reverse_exec_state_is_retiring(&session->state));
    CHECK(rex_time_ms(session->state.retire.deadline) == deadline);
    CHECK(runtime_test.kills == 1U && runtime_test.retired == 0U);
    post_event(&fixture, token, TEST_PROCESS_EXIT, 0);
    CHECK(fixture.daemon.exec.sessions == NULL);
    CHECK(runtime_test.kills == 1U && runtime_test.retired == 1U);
    check_response(&fixture, release_id, REX_MSG_EXEC_RELEASED);
    fixture_close(&fixture);
}

static void test_reply_retries_do_not_repeat_operation(void)
{
    unsigned releasing;

    for (releasing = 0U; releasing < 2U; ++releasing) {
        runtime_fixture fixture;
        exec_session *session;
        exec_stream *stream;
        rex_u32 id;
        rex_buf body;
        rex_message_kind kind;
        unsigned index;
        rex_yamux_event event;
        rex_size pending_len;

        fixture_open(&fixture);
        fixture.link.state = REVERSE_DONE;
        id = blocked_stream(&fixture);
        stream = open_stream(&fixture.link, id);
        CHECK(stream != NULL);
        session = fixture_session(&fixture);
        session->proc = runtime_test_proc(session->source);
        rex_buf_init(&body);
        if (releasing) {
            rex_wire_ExecRelease release;

            post_event(&fixture, session->token, TEST_PROCESS_EXIT, 0);
            post_event(&fixture, session->token, TEST_CAPTURE_EOF, 0);
            memset(&release, 0, sizeof(release));
            release.daemon_session_id = str_of(session->id);
            release.mode.kind = REX_WIRE_EXEC_RELEASE_MODE_KIND_COMMITTED;
            release.mode.value.as_committed = session_source(session).next_offset;
            CHECK(rex_wire_ExecRelease_write(&body, &release, 0U, NULL) == REX_OK);
            kind = REX_MSG_EXEC_RELEASE;
        } else {
            rex_wire_ExecStop stop;

            memset(&stop, 0, sizeof(stop));
            stop.daemon_session_id = str_of(session->id);
            stop.cause = REX_WIRE_EXEC_CLOSE_CAUSE_ABANDONED;
            CHECK(rex_wire_ExecStop_write(&body, &stop, 0U, NULL) == REX_OK);
            kind = REX_MSG_EXEC_STOP;
        }
        CHECK(
            rex_envelope_encode(&stream->input, kind, view_of(body.data, body.len), NULL) == REX_OK
        );
        rex_buf_free(&body);
        runtime_test.kills = runtime_test.retired = 0U;
        CHECK(process_stream_input(&fixture.daemon, &fixture.link, stream, NULL) == REX_OK);
        CHECK(stream->role == REVERSE_STREAM_REPLY);
        CHECK(runtime_test.kills == (releasing ? 0U : 1U));
        CHECK(runtime_test.retired == releasing);
        CHECK(
            releasing ? fixture.daemon.exec.sessions == NULL
                      : session->state.source_phase == EXEC_SOURCE_STOPPING
        );
        pending_len = stream->input.len;
        CHECK(pending_len != 0U);
        /* A peer FIN ends request input, not ownership of the pending reply. */
        CHECK(
            reverse_exec_process_stream_closed(&fixture.daemon, &fixture.link, stream, NULL)
            == REX_OK
        );
        memset(&event, 0, sizeof(event));
        event.type = REX_YAMUX_EV_STREAM_DATA;
        event.stream_id = id;
        event.data = (rex_u8 *)"ignored";
        event.len = 7U;
        CHECK(reverse_link_handle_event(&fixture.daemon, &fixture.link, &event, NULL) == REX_OK);
        CHECK(stream->input.len == pending_len);
        for (index = 0U; index < 4U; ++index) {
            CHECK(reverse_link_flush_replies(&fixture.link, NULL) == REX_OK);
            CHECK(process_stream_input(&fixture.daemon, &fixture.link, stream, NULL) == REX_OK);
            CHECK(stream->role == REVERSE_STREAM_REPLY);
        }
        restore_window(&fixture, id);
        CHECK(reverse_link_flush_replies(&fixture.link, NULL) == REX_OK);
        CHECK(find_stream(&fixture.link, id) == NULL);
        CHECK(runtime_test.kills == (releasing ? 0U : 1U));
        CHECK(runtime_test.retired == releasing);
        check_response(&fixture, id, releasing ? REX_MSG_EXEC_RELEASED : REX_MSG_EXEC_STOPPED);
        CHECK(!rex_yamux_failed(fixture.link.mux));
        fixture_close(&fixture);
    }
}

static void test_explicit_interrupt_rpc(void)
{
    runtime_fixture fixture;
    exec_session *session;
    exec_stream *stream;
    rex_wire_ExecInterruptRequest request;
    rex_buf body;
    rex_u32 id;
    rex_u32 unknown;

    fixture_open(&fixture);
    fixture.link.state = REVERSE_DONE;
    session = fixture_session(&fixture);
    session->proc = runtime_test_proc(session->source);
    set_session_owner(&fixture, session);
    runtime_test.interrupts = 0U;

    CHECK(rex_yamux_open_stream(fixture.link.mux, &id, NULL) == REX_OK);
    stream = open_stream(&fixture.link, id);
    CHECK(stream != NULL);
    memset(&request, 0, sizeof(request));
    request.daemon_session_id = str_of(session->id);
    rex_buf_init(&body);
    CHECK(rex_wire_ExecInterruptRequest_write(&body, &request, 0U, NULL) == REX_OK);
    CHECK(
        rex_envelope_encode(
            &stream->input,
            REX_MSG_EXEC_INTERRUPT_REQUEST,
            view_of(body.data, body.len),
            NULL
        )
        == REX_OK
    );
    CHECK(process_stream_input(&fixture.daemon, &fixture.link, stream, NULL) == REX_OK);
    CHECK(runtime_test.interrupts == 1U);
    CHECK(stream->role == REVERSE_STREAM_REPLY);
    check_response(&fixture, id, REX_MSG_EXEC_INTERRUPT_RESPONSE);
    rex_buf_clear(&body);

    CHECK(rex_yamux_open_stream(fixture.link.mux, &unknown, NULL) == REX_OK);
    stream = open_stream(&fixture.link, unknown);
    CHECK(stream != NULL);
    request.daemon_session_id = str_of("unknown");
    CHECK(rex_wire_ExecInterruptRequest_write(&body, &request, 0U, NULL) == REX_OK);
    CHECK(
        rex_envelope_encode(
            &stream->input,
            REX_MSG_EXEC_INTERRUPT_REQUEST,
            view_of(body.data, body.len),
            NULL
        )
        == REX_OK
    );
    CHECK(process_stream_input(&fixture.daemon, &fixture.link, stream, NULL) == REX_OK);
    CHECK(runtime_test.interrupts == 1U);
    check_error_spec(&fixture, unknown, "not_found", "unknown_session", REX_FALSE);
    rex_buf_free(&body);
    fixture_close(&fixture);
}

static void test_input_reply_backpressure(void)
{
    runtime_fixture fixture;
    exec_session *session;
    exec_stream *stream;
    rex_u32 id;
    unsigned index;

    fixture_open(&fixture);
    fixture.link.state = REVERSE_DONE;
    id = blocked_stream(&fixture);
    stream = open_stream(&fixture.link, id);
    CHECK(stream != NULL);
    session = fixture_session(&fixture);
    session->proc = runtime_test_proc(session->source);
    stream->role = REVERSE_STREAM_INPUT;
    stream->session = session;
    stream->content_bytes = stream->received = 2U;
    stream->interrupt_len = 2U;
    memcpy(stream->interrupt_data, "^C", 2U);
    runtime_test.interrupts = 0U;
    CHECK(
        reverse_exec_process_stream_closed(&fixture.daemon, &fixture.link, stream, NULL) == REX_OK
    );
    CHECK(stream->role == REVERSE_STREAM_REPLY);
    CHECK(runtime_test.interrupts == 1U);
    for (index = 0U; index < 4U; ++index) {
        CHECK(
            reverse_exec_process_stream_closed(&fixture.daemon, &fixture.link, stream, NULL)
            == REX_OK
        );
        CHECK(reverse_link_flush_replies(&fixture.link, NULL) == REX_OK);
    }
    CHECK(runtime_test.interrupts == 1U);
    restore_window(&fixture, id);
    CHECK(reverse_link_flush_replies(&fixture.link, NULL) == REX_OK);
    CHECK(find_stream(&fixture.link, id) == NULL);
    CHECK(runtime_test.interrupts == 1U);
    check_response(&fixture, id, REX_MSG_EXEC_WRITE_RESPONSE);
    fixture_close(&fixture);
}

static void test_terminal_fin_on_full_queue(void)
{
    runtime_fixture fixture;
    exec_session *session;
    rex_u32 id;
    rex_wire_SourceTerminal terminal;
    rex_size length;
    rex_size accepted;
    rex_yamux_frame frame;
    rex_yamux_header header;
    rex_u8 data[128];

    fixture_open(&fixture);
    id = blocked_stream(&fixture);
    restore_window(&fixture, id);
    session = fixture_session(&fixture);
    session->state.attachment.stream_id = id;
    post_event(&fixture, session->token, TEST_PROCESS_EXIT, 0);
    post_event(&fixture, session->token, TEST_CAPTURE_EOF, 0);
    terminal = session->state.terminal;
    length = rex_wire_SourceTerminal_size(&terminal, 0U);
    /* Envelope prefixes are one byte each here. Leave only the exact space
       needed for terminal DATA, so FIN must use its own control allowance. */
    memset(data, 'x', sizeof(data));
    CHECK(
        rex_yamux_write_stream(
            fixture.link.mux,
            id,
            data,
            sizeof(data) - length - 2U - REX_YAMUX_HEADER_LEN,
            &accepted,
            NULL
        )
        == REX_OK
    );
    CHECK(send_terminal(&fixture.link, session, NULL) == REX_OK);
    CHECK(session->state.attachment.terminal_sent);
    CHECK(!rex_yamux_failed(fixture.link.mux));
    CHECK(rex_yamux_next_frame(fixture.link.mux, &frame));
    rex_yamux_frame_release(&frame);
    CHECK(rex_yamux_next_frame(fixture.link.mux, &frame));
    CHECK(frame.body_len == length + 2U);
    rex_yamux_frame_release(&frame);
    CHECK(rex_yamux_next_frame(fixture.link.mux, &frame));
    CHECK(
        rex_yamux_decode_header(frame.header, sizeof(frame.header), 128U, &header)
        == REX_YAMUX_HEADER_OK
    );
    CHECK(header.flags == REX_YAMUX_FLAG_FIN);
    rex_yamux_frame_release(&frame);
    CHECK(!rex_yamux_next_frame(fixture.link.mux, &frame));
    fixture_close(&fixture);
}

static void test_shutdown_releases_source_ownership(void)
{
    runtime_fixture fixture;
    rex_source *retained[2];
    rex_source_view view;
    rex_event event;
    rex_bool has_event;
    unsigned index;

    fixture_open(&fixture);
    for (index = 0U; index < REX_ARRAY_SIZE(retained); ++index) {
        exec_session *session = fixture_session(&fixture);

        append_output(session, "retained", 8U);
        retained[index] = session->source;
        rex_source_retain(retained[index]);
        fixture.daemon.exec.flush_cursor = session;
    }
    shutdown_sessions(&fixture.daemon);
    CHECK(fixture.daemon.exec.sessions == NULL);
    CHECK(fixture.daemon.exec.flush_cursor == NULL);
    for (index = 0U; index < REX_ARRAY_SIZE(retained); ++index) {
        (void)rex_source_read(retained[index], 0U, NULL, 0U, &view);
        CHECK(view.capture == REX_CAPTURE_CANCELLED && view.next_offset == 8U);
        rex_source_release(retained[index]);
    }
    /* Dropping the test's last retained refs must unlink every queued notice.
       A leaked session ref would leave a source discoverable in this queue. */
    CHECK(rex_loop_poll_event(fixture.core.loop, &event, &has_event) == REX_OK && !has_event);
    fixture_close(&fixture);
}

static void test_session_id_format(void)
{
    static const char hex[] = "0123456789abcdef";
    runtime_fixture fixture;
    exec_session *session;
    rex_size index;

    fixture_open(&fixture);
    session = fixture_session(&fixture);
    CHECK(strncmp(session->id, "sess_", 5U) == 0);
    CHECK(strlen(session->id) == 37U);
    for (index = 5U; index < 37U; ++index)
        CHECK(strchr(hex, session->id[index]) != NULL);
    fixture_close(&fixture);
}

static const test_case cases[] = {
    {"exec.session_id_format", test_session_id_format},
    {"exec.capture_event_order", test_capture_event_order},
    {"exec.abandoned_source_late_events", test_abandoned_source_late_events},
    {"exec.cleanup_survives_detach", test_cleanup_survives_detach},
    {"exec.capture_failed_release", test_capture_failed_release},
    {"exec.exec_error_spec", test_exec_error_spec},
    {"exec.exec_control_rejections", test_exec_control_rejections},
    {"exec.exec_lifecycle_rejections_and_spawn_errors",
     test_exec_lifecycle_rejections_and_spawn_errors},
    {"exec.release_fin_then_reply_backpressure", test_release_fin_then_reply_backpressure},
    {"exec.cancelled_releases_do_not_exhaust_waiters",
     test_cancelled_releases_do_not_exhaust_waiters},
    {"exec.release_reset_before_event_dispatch", test_release_reset_before_event_dispatch},
    {"exec.release_waiter_does_not_survive_link", test_release_waiter_does_not_survive_link},
    {"exec.release_source_reset_keeps_cleanup", test_release_source_reset_keeps_cleanup},
    {"exec.reply_retries_do_not_repeat_operation", test_reply_retries_do_not_repeat_operation},
    {"exec.explicit_interrupt_rpc", test_explicit_interrupt_rpc},
    {"exec.input_reply_backpressure", test_input_reply_backpressure},
    {"exec.terminal_fin_on_full_queue", test_terminal_fin_on_full_queue},
    {"exec.shutdown_releases_source_ownership", test_shutdown_releases_source_ownership}
};
const test_case_group runtime_exec_cases = {cases, sizeof(cases) / sizeof(cases[0])};
