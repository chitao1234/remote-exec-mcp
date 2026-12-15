#include "../support/runtime_fixture.h"

static rex_result control_body(
    daemon_state *daemon,
    link_state *link,
    rex_message_kind kind,
    rex_view body,
    rex_error *err
);
static rex_result
handle_hello(daemon_state *daemon, link_state *link, rex_view body, rex_error *err);
static rex_result
handle_activate(daemon_state *daemon, link_state *link, rex_view body, rex_error *err);

static rex_result control_body(
    daemon_state *daemon,
    link_state *link,
    rex_message_kind kind,
    rex_view body,
    rex_error *err
)
{
    rex_result result;
    rex_buf_clear(&link->control_input);
    result = rex_envelope_encode(&link->control_input, kind, body, err);
    if (result == REX_OK)
        result = reverse_link_process_control(daemon, link, err);
    return result;
}

static rex_result
handle_hello(daemon_state *daemon, link_state *link, rex_view body, rex_error *err)
{
    return control_body(daemon, link, REX_MSG_HELLO, body, err);
}

static rex_result
handle_activate(daemon_state *daemon, link_state *link, rex_view body, rex_error *err)
{
    return control_body(daemon, link, REX_MSG_ACTIVATE, body, err);
}

static void test_reverse_control_rejections(void)
{
    runtime_fixture fixture;
    rex_wire_ErrorReply peer_error;
    rex_buf body;
    rex_buf envelope;
    rex_error error;
    rex_size input_length;

    fixture_open(&fixture);
    fixture.link.state = REVERSE_WAIT_HELLO;
    rex_buf_init(&body);
    rex_buf_init(&envelope);
    CHECK(rex_envelope_encode(&envelope, REX_MSG_ACTIVATE, view_of(NULL, 0U), NULL) == REX_OK);
    CHECK(rex_buf_append(&fixture.link.control_input, envelope.data, envelope.len, NULL) == REX_OK);
    input_length = fixture.link.control_input.len;
    rex_error_clear(&error);
    CHECK(reverse_link_process_control(&fixture.daemon, &fixture.link, &error) == REX_ERR_INVALID);
    CHECK(strcmp(error.message, "unexpected control message") == 0);
    CHECK(fixture.link.state == REVERSE_WAIT_HELLO);
    CHECK(fixture.link.control_reply_kind == 0U);
    CHECK(fixture.link.control_input.len == input_length);
    CHECK(!rex_yamux_failed(fixture.link.mux));

    rex_buf_clear(&fixture.link.control_input);
    rex_buf_clear(&envelope);
    memset(&peer_error, 0, sizeof(peer_error));
    peer_error.kind = str_of("internal");
    peer_error.code = str_of("internal_error");
    peer_error.message = str_of("broker rejected registration");
    CHECK(rex_wire_ErrorReply_write(&body, &peer_error, 0U, NULL) == REX_OK);
    CHECK(
        rex_envelope_encode(&envelope, REX_MSG_ERROR, view_of(body.data, body.len), NULL) == REX_OK
    );
    CHECK(rex_buf_append(&fixture.link.control_input, envelope.data, envelope.len, NULL) == REX_OK);
    input_length = fixture.link.control_input.len;
    rex_error_clear(&error);
    CHECK(reverse_link_process_control(&fixture.daemon, &fixture.link, &error) == REX_ERR_INVALID);
    CHECK(strcmp(error.message, "peer rejected the handshake") == 0);
    CHECK(fixture.link.state == REVERSE_WAIT_HELLO);
    CHECK(fixture.link.control_reply_kind == 0U);
    CHECK(fixture.link.control_input.len == input_length);
    CHECK(!rex_yamux_failed(fixture.link.mux));

    rex_buf_free(&body);
    rex_buf_free(&envelope);
    fixture_close(&fixture);
}

static void test_activate_rejections(void)
{
    runtime_fixture fixture;
    link_state candidate;
    rex_wire_Activate activate;
    rex_buf body;
    rex_error err;
    rex_result result;

    fixture_open(&fixture);
    candidate_open(&fixture, &candidate);
    candidate.state = REVERSE_WAIT_ACTIVATE;
    strcpy(candidate.connection, "candidate");
    strcpy(candidate.observed_connection, fixture.link.connection);
    rex_buf_init(&body);

    memset(&activate, 0, sizeof(activate));
    activate.connection_id = str_of("other");
    CHECK(rex_wire_Activate_write(&body, &activate, 0U, NULL) == REX_OK);
    rex_error_clear(&err);
    result = handle_activate(&fixture.daemon, &candidate, view_of(body.data, body.len), &err);
    CHECK(result == REX_ERR_INVALID);
    CHECK(strstr(err.message, "mismatch") != NULL);
    rex_buf_clear(&body);

    memset(&activate, 0, sizeof(activate));
    activate.connection_id = str_of("candidate");
    CHECK(rex_wire_Activate_write(&body, &activate, 0U, NULL) == REX_OK);
    strcpy(candidate.observed_connection, "stale");
    result = handle_activate(&fixture.daemon, &candidate, view_of(body.data, body.len), &err);
    CHECK(result == REX_ERR_INVALID);
    CHECK(strstr(err.message, "stale") != NULL);
    rex_buf_clear(&body);

    memset(&activate, 0, sizeof(activate));
    activate.connection_id = str_of("candidate");
    CHECK(rex_wire_Activate_write(&body, &activate, 0U, NULL) == REX_OK);
    fixture.daemon.links.candidate = NULL;
    strcpy(candidate.observed_connection, fixture.link.connection);
    result = handle_activate(&fixture.daemon, &candidate, view_of(body.data, body.len), &err);
    CHECK(result == REX_ERR_INVALID);
    CHECK(strstr(err.message, "candidate link") != NULL);

    rex_buf_free(&body);
    reverse_link_teardown(&candidate);
    fixture_close(&fixture);
}

static void test_activate_reply_backpressure(void)
{
    runtime_fixture fixture;
    link_state previous;
    exec_session *session;
    exec_session *foreign;
    rex_wire_Activate activate;
    rex_buf body;
    rex_u32 id;
    unsigned index;

    fixture_open(&fixture);
    id = blocked_stream(&fixture);
    snprintf(fixture.link.broker_id, sizeof(fixture.link.broker_id), "owner");
    fixture.core.config.connection_mode = REX_CONNECTION_DIRECT;
    reverse_link_init(&previous);
    snprintf(previous.connection, sizeof(previous.connection), "previous");
    previous.state = REVERSE_DONE;
    fixture.daemon.links.active = &previous;
    fixture.daemon.links.candidate = &fixture.link;
    fixture.link.control_id = id;
    fixture.link.state = REVERSE_WAIT_ACTIVATE;
    snprintf(fixture.link.connection, sizeof(fixture.link.connection), "candidate");
    snprintf(
        fixture.link.observed_connection,
        sizeof(fixture.link.observed_connection),
        "previous"
    );
    session = fixture_session(&fixture);
    session->state.attachment.opened = 1;
    snprintf(session->owner_broker_id, sizeof(session->owner_broker_id), "owner");
    foreign = fixture_session(&fixture);
    snprintf(foreign->owner_broker_id, sizeof(foreign->owner_broker_id), "other");
    foreign->state.detached_since = rex_time_from_ms(1234U);
    memset(&activate, 0, sizeof(activate));
    activate.connection_id = str_of("candidate");
    rex_buf_init(&body);
    CHECK(rex_wire_Activate_write(&body, &activate, 0U, NULL) == REX_OK);
    CHECK(
        rex_envelope_encode(
            &fixture.link.control_input,
            REX_MSG_ACTIVATE,
            view_of(body.data, body.len),
            NULL
        )
        == REX_OK
    );
    rex_buf_free(&body);
    CHECK(reverse_link_process_control(&fixture.daemon, &fixture.link, NULL) == REX_OK);
    CHECK(fixture.link.control_input.len == 0U);
    for (index = 0U; index < 4U; ++index) {
        CHECK(reverse_link_flush_control_reply(&fixture.daemon, &fixture.link, NULL) == REX_OK);
        CHECK(fixture.daemon.links.active == &previous);
        CHECK(previous.state == REVERSE_DONE);
        CHECK(session->state.attachment.opened);
    }
    restore_window(&fixture, id);
    CHECK(reverse_link_flush_control_reply(&fixture.daemon, &fixture.link, NULL) == REX_OK);
    CHECK(fixture.link.control_reply_kind == 0);
    CHECK(fixture.link.state == REVERSE_DONE);
    CHECK(fixture.daemon.links.active == &fixture.link);
    CHECK(fixture.daemon.links.candidate == NULL);
    CHECK(!session->state.attachment.opened);
    CHECK(rex_time_is_unset(session->state.detached_since));
    CHECK(rex_time_ms(foreign->state.detached_since) == 1234U);
    check_response(&fixture, id, REX_MSG_ACTIVATED);
    session->state.attachment.opened = 1;
    CHECK(reverse_link_flush_control_reply(&fixture.daemon, &fixture.link, NULL) == REX_OK);
    CHECK(session->state.attachment.opened);
    reverse_link_teardown(&previous);
    fixture_close(&fixture);
}

static void test_direct_candidate_timeout(void)
{
    runtime_fixture fixture;
    link_state candidate;

    fixture_open(&fixture);
    candidate_open(&fixture, &candidate);
    candidate.state = REVERSE_WAIT_ACTIVATE;
    snprintf(candidate.connection, sizeof(candidate.connection), "candidate");
    candidate.handshake_deadline = rex_time_from_ms(1000U);

    reverse_link_expire_candidate(&fixture.daemon, rex_time_from_ms(999U));
    CHECK(fixture.daemon.links.candidate == &candidate);
    CHECK(candidate.mux != NULL);
    CHECK(fixture.daemon.links.active == &fixture.link);

    reverse_link_expire_candidate(&fixture.daemon, rex_time_from_ms(1000U));
    CHECK(fixture.daemon.links.candidate == NULL);
    CHECK(candidate.mux == NULL);
    CHECK(fixture.daemon.links.active == &fixture.link);
    fixture_close(&fixture);
}

static void test_direct_candidate_transport_failure(void)
{
    runtime_fixture fixture;
    link_state candidate;
    rex_bool made_progress;

    fixture_open(&fixture);
    fixture.link.state = REVERSE_DONE;
    candidate_open(&fixture, &candidate);
    snprintf(candidate.connection, sizeof(candidate.connection), "candidate");
    runtime_test_net_state(candidate.transport.net)->eof = 1;

    CHECK(reverse_process_direct_candidate(&fixture.daemon, &made_progress) == REX_OK);
    CHECK(!made_progress);
    CHECK(fixture.daemon.links.candidate == NULL);
    CHECK(candidate.mux == NULL);
    CHECK(fixture.daemon.links.active == &fixture.link);
    CHECK(fixture.link.mux != NULL);
    fixture_close(&fixture);
}

static void test_direct_candidate_setup_failure(void)
{
    runtime_fixture fixture;
    link_state candidate;
    rex_error error;
    rex_net *fake_net;

    fixture_open(&fixture);
    fixture.core.config.connection_mode = REX_CONNECTION_DIRECT;
    fixture.daemon.links.active = &fixture.link;
    memset(&candidate, 0xA5, sizeof(candidate));
    memset(&error, 0, sizeof(error));
    fake_net = runtime_test_net_open();
    rex_yamux_test_fail_create(1);

    CHECK(!reverse_link_setup_candidate(
        &fixture.daemon,
        &candidate,
        fake_net,
        rex_time_from_ms(1000U),
        &error
    ));
    CHECK(error.code == REX_ERR_NOMEM);
    CHECK(fixture.daemon.links.candidate == NULL);
    CHECK(fixture.daemon.links.active == &fixture.link);
    CHECK(fixture.link.mux != NULL);
    CHECK(candidate.mux == NULL && candidate.transport.net == NULL);
    CHECK(candidate.state == REVERSE_WAIT_HELLO);
    CHECK(runtime_test.net_closes == 1U && runtime_test.last_closed_net == fake_net);
    fixture_close(&fixture);
}

static void test_retire_after_candidate_turn(void)
{
    runtime_fixture fixture;
    link_state candidate;
    exec_session *session;
    exec_stream *unrelated;
    rex_u64 token;
    rex_u32 release_id;
    rex_u32 candidate_id;
    rex_bool progress;
    rex_bool lost;
    unsigned mode;

    /* Complete with the old active present, with only a candidate, and
       after the candidate replaced the old link and reused its stream ID. */
    for (mode = 0U; mode < 3U; ++mode) {
        fixture_open(&fixture);
        fixture.link.state = REVERSE_DONE;
        session = fixture_session(&fixture);
        session->proc = runtime_test_proc(session->source);
        token = session->token;
        runtime_test.retired = 0U;
        release_id = issue_release(&fixture, session, 1);
        rex_yamux_discard_output(fixture.link.mux);
        candidate_open(&fixture, &candidate);
        CHECK(rex_yamux_open_stream(candidate.mux, &candidate_id, NULL) == REX_OK);
        CHECK(candidate_id == release_id);
        unrelated = open_stream(&candidate, candidate_id);
        CHECK(unrelated != NULL);
        rex_yamux_discard_output(candidate.mux);
        reverse_direct_process_link(&fixture.daemon, &candidate, &progress, &lost);
        CHECK(!progress && !lost);
        if (mode != 0U)
            reverse_link_disconnect(&fixture.daemon, &fixture.link);
        if (mode == 2U) {
            fixture.daemon.links.candidate = NULL;
            fixture.daemon.links.active = &candidate;
            candidate.state = REVERSE_DONE;
        }
        post_event(&fixture, token, TEST_PROCESS_EXIT, 0);
        CHECK(fixture.daemon.exec.sessions == NULL && runtime_test.retired == 1U);
        CHECK(find_stream(&candidate, candidate_id) == unrelated);
        CHECK(unrelated->role == REVERSE_STREAM_UNKNOWN && unrelated->session == NULL);
        CHECK(rex_yamux_has_stream(candidate.mux, candidate_id));
        CHECK(rex_yamux_output_bytes(candidate.mux) == 0U);
        if (mode == 0U) {
            CHECK(find_stream(&fixture.link, release_id) == NULL);
            check_response(&fixture, release_id, REX_MSG_EXEC_RELEASED);
        }
        reverse_link_disconnect(&fixture.daemon, &candidate);
        fixture_close(&fixture);
    }
}

static void test_source_output_after_candidate_turn(void)
{
    runtime_fixture fixture;
    link_state candidate;
    exec_session *session;
    rex_u32 source_id;
    rex_u32 candidate_id;
    rex_bool progress;
    rex_bool lost;

    fixture_open(&fixture);
    fixture.link.state = REVERSE_DONE;
    CHECK(rex_yamux_open_stream(fixture.link.mux, &source_id, NULL) == REX_OK);
    rex_yamux_discard_output(fixture.link.mux);
    session = fixture_session(&fixture);
    session->state.attachment.stream_id = source_id;
    session->state.attachment.opened = 1;
    session->state.attachment.takeover = 1;
    session->state.attachment.replay_sent = 1;
    fixture.daemon.exec.output_capacity = REVERSE_OUTPUT_QUANTUM;

    post_output(&fixture, session->token, "payload");
    candidate_open(&fixture, &candidate);
    CHECK(rex_yamux_open_stream(candidate.mux, &candidate_id, NULL) == REX_OK);
    CHECK(candidate_id == source_id);
    rex_yamux_discard_output(candidate.mux);
    reverse_direct_process_link(&fixture.daemon, &candidate, &progress, &lost);
    CHECK(!progress && !lost);
    CHECK(reverse_exec_flush_sessions(&fixture.daemon, &progress, NULL) == REX_OK);
    CHECK(progress && session->state.attachment.sent_offset == 7U);
    CHECK(rex_yamux_output_bytes(fixture.link.mux) != 0U);
    CHECK(rex_yamux_output_bytes(candidate.mux) == 0U);
    reverse_link_disconnect(&fixture.daemon, &candidate);
    fixture_close(&fixture);
}

static void test_detached_source_maintenance(void)
{
    runtime_fixture fixture;
    link_state candidate;
    exec_session *session;
    rex_u64 token;
    rex_time deadline;
    rex_wire_SourceTerminal terminal;
    rex_bool progress;

    fixture_open(&fixture);
    session = fixture_session(&fixture);
    token = session->token;
    post_output(&fixture, token, "saved");
    post_event(&fixture, token, TEST_PROCESS_EXIT, 7);
    deadline = session->state.drain_deadline;
    CHECK(!rex_time_is_unset(deadline));
    candidate_open(&fixture, &candidate);
    reverse_link_disconnect(&fixture.daemon, &fixture.link);
    CHECK(fixture.daemon.links.active == NULL);
    CHECK(reverse_exec_expire_sessions(&fixture.daemon, deadline, NULL) == REX_OK);
    CHECK(rex_time_is_unset(session->state.drain_deadline));
    /* Source facts can become complete without an output attachment. */
    post_event(&fixture, token, TEST_CAPTURE_EOF, 0);
    CHECK(reverse_exec_flush_sessions(&fixture.daemon, &progress, NULL) == REX_OK);
    CHECK(!progress && reverse_exec_state_has_terminal(&session->state));
    CHECK(session->state.terminal.final_offset == 5U);
    CHECK(session->state.terminal.outcome.value.as_exited.value.as_code == 7);
    terminal = session->state.terminal;
    CHECK(reverse_exec_flush_sessions(&fixture.daemon, &progress, NULL) == REX_OK);
    CHECK(memcmp(&terminal, &session->state.terminal, sizeof(terminal)) == 0);
    deadline = rex_time_add(
        session->state.detached_since,
        rex_duration_ms((rex_u64)fixture.core.config.broker_disconnect_ttl_seconds * 1000U)
    );
    CHECK(reverse_exec_expire_sessions(&fixture.daemon, deadline, NULL) == REX_OK);
    CHECK(fixture.daemon.exec.sessions == NULL);
    CHECK(fixture.daemon.links.candidate == &candidate);
    CHECK(rex_yamux_output_bytes(candidate.mux) == 0U);
    reverse_link_disconnect(&fixture.daemon, &candidate);
    fixture_close(&fixture);
}

static void test_candidate_activated_then_disconnected(void)
{
    runtime_fixture fixture;
    link_state candidate;
    exec_session *session;
    rex_wire_Activated activated;
    rex_buf body;
    rex_bool progress;
    rex_bool lost;

    fixture_open(&fixture);
    fixture.link.state = REVERSE_DONE;
    strcpy(fixture.link.connection, "previous");
    session = fixture_session(&fixture);
    candidate_open(&fixture, &candidate);
    CHECK(rex_yamux_open_stream(candidate.mux, &candidate.control_id, NULL) == REX_OK);
    rex_yamux_discard_output(candidate.mux);
    candidate.state = REVERSE_WAIT_ACTIVATE;
    strcpy(candidate.connection, "candidate");
    strcpy(candidate.observed_connection, "previous");
    memset(&activated, 0, sizeof(activated));
    activated.connection_id = str_of("candidate");
    rex_buf_init(&body);
    CHECK(rex_wire_Activated_write(&body, &activated, 0U, NULL) == REX_OK);
    CHECK(
        rex_envelope_encode(
            &candidate.control_reply,
            REX_MSG_ACTIVATED,
            view_of(body.data, body.len),
            NULL
        )
        == REX_OK
    );
    rex_buf_free(&body);
    candidate.control_reply_kind = REX_MSG_ACTIVATED;
    runtime_test_net_state(candidate.transport.net)->eof = 1;
    reverse_direct_process_link(&fixture.daemon, &candidate, &progress, &lost);
    CHECK(lost && progress);
    CHECK(fixture.daemon.links.active == &candidate);
    CHECK(fixture.daemon.links.candidate == NULL);
    CHECK(fixture.link.mux == NULL);
    /* The caller entered as candidate; disconnect must use its new role. */
    reverse_link_disconnect(&fixture.daemon, &candidate);
    CHECK(fixture.daemon.links.active == NULL);
    CHECK(fixture.daemon.links.candidate == NULL);
    CHECK(candidate.mux == NULL && !rex_time_is_unset(session->state.detached_since));
    CHECK(session->state.attachment.stream_id == 0U);
    CHECK(reverse_exec_flush_sessions(&fixture.daemon, &progress, NULL) == REX_OK);
    CHECK(!progress);
    fixture_close(&fixture);
}

static void test_protocol_minor_negotiation(void)
{
    static const struct {
        rex_u16 min;
        rex_u16 max;
        int selected;
    } cases[] = {
        {0U, 0U, 0},
        {0U, 1U, 1},
        {1U, 1U, 1},
        {0U, 9U, 3},
        {2U, 2U, 2},
        {2U, 9U, 3},
        {3U, 3U, 3},
        {3U, 9U, 3},
        {4U, 9U, -1},
        {1U, 0U, -1},
        {2U, 1U, -1}
    };
    unsigned index;

    for (index = 0U; index < REX_ARRAY_SIZE(cases); ++index) {
        runtime_fixture fixture;
        rex_wire_Hello hello;
        rex_wire_Welcome welcome;
        rex_yamux_frame frame;
        rex_buf body;
        rex_buf preface;
        rex_arena arena;
        rex_result result;
        rex_message_kind kind;
        rex_view payload;
        rex_size consumed;
        rex_u8 major[2];

        fixture_open(&fixture);
        CHECK(rex_yamux_open_stream(fixture.link.mux, &fixture.link.control_id, NULL) == REX_OK);
        rex_yamux_discard_output(fixture.link.mux);
        memset(&hello, 0, sizeof(hello));
        hello.min_minor = cases[index].min;
        hello.max_minor = cases[index].max;
        hello.broker_id = str_of("broker");
        rex_buf_init(&body);
        rex_buf_init(&preface);
        rex_arena_init(&arena);
        CHECK(rex_wire_Hello_write(&body, &hello, 0U, NULL) == REX_OK);
        CHECK(rex_buf_append(&preface, REX_PROTOCOL_MAGIC, 8U, NULL) == REX_OK);
        major[0] = (rex_u8)REX_PROTOCOL_MAJOR;
        major[1] = 0U;
        CHECK(rex_buf_append(&preface, major, sizeof(major), NULL) == REX_OK);
        CHECK(rex_buf_append(&preface, body.data, body.len, NULL) == REX_OK);
        result =
            handle_hello(&fixture.daemon, &fixture.link, view_of(preface.data, preface.len), NULL);
        if (cases[index].selected < 0) {
            CHECK(result == REX_ERR_INVALID);
            CHECK(rex_yamux_output_bytes(fixture.link.mux) == 0U);
        } else {
            CHECK(result == REX_OK);
            CHECK(fixture.link.protocol_minor == (rex_u16)cases[index].selected);
            CHECK(rex_yamux_next_frame(fixture.link.mux, &frame));
            CHECK(
                rex_envelope_decode(
                    view_of(frame.body, frame.body_len),
                    &kind,
                    &payload,
                    &consumed,
                    NULL
                )
                == REX_ENVELOPE_OK
            );
            CHECK(kind == REX_MSG_WELCOME && payload.len >= 10U);
            CHECK(
                rex_wire_Welcome_decode(
                    view_of(payload.data + 10U, payload.len - 10U),
                    &welcome,
                    &arena,
                    fixture.link.protocol_minor,
                    NULL
                )
                == REX_OK
            );
            CHECK(welcome.protocol_minor == fixture.link.protocol_minor);
            rex_yamux_frame_release(&frame);
        }
        rex_arena_reset(&arena);
        rex_buf_free(&preface);
        rex_buf_free(&body);
        fixture_close(&fixture);
    }
}

static void test_liveness_probe_timeout(void)
{
    runtime_fixture fixture;
    rex_error error;
    rex_yamux_event event;

    fixture_open(&fixture);
    fixture.link.state = REVERSE_DONE;
    fixture.core.config.liveness_interval_ms = 1000U;
    fixture.core.config.liveness_timeout_ms = 100U;
    fixture.core.config.liveness_missed_pongs = 2U;
    fixture.link.next_ping = rex_time_from_ms(1000U);
    rex_error_clear(&error);
    CHECK(
        reverse_link_expire_timers(&fixture.daemon, &fixture.link, rex_time_from_ms(1000U), &error)
        == REX_OK
    );
    CHECK(fixture.link.ping_pending && fixture.link.ping_queued);
    CHECK(fixture.link.ping_value == 1U);

    memset(&event, 0, sizeof(event));
    event.type = REX_YAMUX_EV_PING_ACK;
    event.ping_value = fixture.link.ping_value;
    CHECK(reverse_link_handle_event(&fixture.daemon, &fixture.link, &event, &error) == REX_OK);
    CHECK(!fixture.link.ping_pending && fixture.link.missed_pongs == 0U);

    fixture.link.next_ping = rex_time_from_ms(2000U);
    CHECK(
        reverse_link_expire_timers(&fixture.daemon, &fixture.link, rex_time_from_ms(2000U), &error)
        == REX_OK
    );
    CHECK(fixture.link.ping_pending);
    CHECK(
        reverse_link_expire_timers(&fixture.daemon, &fixture.link, rex_time_from_ms(2100U), &error)
        == REX_OK
    );
    CHECK(!fixture.link.ping_pending && fixture.link.missed_pongs == 1U);

    fixture.link.next_ping = rex_time_from_ms(2100U);
    CHECK(
        reverse_link_expire_timers(&fixture.daemon, &fixture.link, rex_time_from_ms(2100U), &error)
        == REX_OK
    );
    CHECK(fixture.link.ping_pending);
    CHECK(
        reverse_link_expire_timers(&fixture.daemon, &fixture.link, rex_time_from_ms(2200U), &error)
        == REX_ERR_TIMEOUT
    );
    CHECK(error.code == REX_ERR_TIMEOUT);
    fixture_close(&fixture);
}

static void test_broker_allowed(void)
{
    static const char *primary = "00000000-0000-4000-8000-0000000000a1";
    static const char *secondary = "00000000-0000-4000-8000-0000000000a2";
    static const char *other = "00000000-0000-4000-8000-0000000000a3";
    rex_config config;
    char list[80];

    rex_config_defaults(&config);
    CHECK(reverse_test_broker_allowed(&config, str_of(primary)) == 1);
    CHECK(reverse_test_broker_allowed(&config, str_of(other)) == 1);

    config.allowed_brokers_set = REX_TRUE;
    CHECK(reverse_test_broker_allowed(&config, str_of(primary)) == 0);

    rex_strlcpy(config.allowed_brokers, ", ,", sizeof(config.allowed_brokers));
    CHECK(reverse_test_broker_allowed(&config, str_of(primary)) == 0);

    rex_strlcpy(config.allowed_brokers, primary, sizeof(config.allowed_brokers));
    CHECK(reverse_test_broker_allowed(&config, str_of(primary)) == 1);
    CHECK(reverse_test_broker_allowed(&config, str_of(secondary)) == 0);
    snprintf(list, sizeof(list), "%s,%s", primary, secondary);
    rex_strlcpy(config.allowed_brokers, list, sizeof(config.allowed_brokers));
    CHECK(reverse_test_broker_allowed(&config, str_of(primary)) == 1);
    CHECK(reverse_test_broker_allowed(&config, str_of(secondary)) == 1);
    CHECK(reverse_test_broker_allowed(&config, str_of(other)) == 0);

    rex_strlcpy(config.expected_broker_id, primary, sizeof(config.expected_broker_id));
    CHECK(reverse_test_broker_allowed(&config, str_of(primary)) == 1);
    CHECK(reverse_test_broker_allowed(&config, str_of(secondary)) == 0);

    config.allowed_brokers_set = REX_FALSE;
    config.allowed_brokers[0] = '\0';
    CHECK(reverse_test_broker_allowed(&config, str_of(primary)) == 1);
    CHECK(reverse_test_broker_allowed(&config, str_of(other)) == 0);

    config.expected_broker_id[0] = '\0';
    CHECK(reverse_test_broker_allowed(&config, str_of(other)) == 1);
}

static void test_hello_rejections(void)
{
    runtime_fixture fixture;
    rex_wire_Hello hello;
    rex_buf body;
    rex_buf preface;
    rex_u8 major[2];
    char long_id[128];

    fixture_open(&fixture);
    CHECK(rex_yamux_open_stream(fixture.link.mux, &fixture.link.control_id, NULL) == REX_OK);
    rex_yamux_discard_output(fixture.link.mux);
    rex_buf_init(&body);
    rex_buf_init(&preface);

    CHECK(
        handle_hello(&fixture.daemon, &fixture.link, view_of("short", 5U), NULL) == REX_ERR_INVALID
    );

    major[0] = (rex_u8)REX_PROTOCOL_MAJOR;
    major[1] = 0U;
    CHECK(rex_buf_append(&preface, "BADMAGIC", 8U, NULL) == REX_OK);
    CHECK(rex_buf_append(&preface, major, sizeof(major), NULL) == REX_OK);
    CHECK(
        handle_hello(&fixture.daemon, &fixture.link, view_of(preface.data, preface.len), NULL)
        == REX_ERR_INVALID
    );
    rex_buf_clear(&preface);

    CHECK(rex_buf_append(&preface, REX_PROTOCOL_MAGIC, 8U, NULL) == REX_OK);
    major[0] = (rex_u8)(REX_PROTOCOL_MAJOR + 1U);
    CHECK(rex_buf_append(&preface, major, sizeof(major), NULL) == REX_OK);
    CHECK(
        handle_hello(&fixture.daemon, &fixture.link, view_of(preface.data, preface.len), NULL)
        == REX_ERR_INVALID
    );
    rex_buf_clear(&preface);

    memset(&hello, 0, sizeof(hello));
    hello.min_minor = 0U;
    hello.max_minor = 2U;
    hello.broker_id = str_of("");
    CHECK(rex_wire_Hello_write(&body, &hello, 0U, NULL) == REX_OK);
    CHECK(rex_buf_append(&preface, REX_PROTOCOL_MAGIC, 8U, NULL) == REX_OK);
    major[0] = (rex_u8)REX_PROTOCOL_MAJOR;
    major[1] = 0U;
    CHECK(rex_buf_append(&preface, major, sizeof(major), NULL) == REX_OK);
    CHECK(rex_buf_append(&preface, body.data, body.len, NULL) == REX_OK);
    CHECK(
        handle_hello(&fixture.daemon, &fixture.link, view_of(preface.data, preface.len), NULL)
        == REX_ERR_INVALID
    );
    rex_buf_clear(&preface);
    rex_buf_clear(&body);

    memset(long_id, 'a', sizeof(long_id) - 1U);
    long_id[sizeof(long_id) - 1U] = '\0';
    hello.broker_id = str_of(long_id);
    CHECK(rex_wire_Hello_write(&body, &hello, 0U, NULL) == REX_OK);
    CHECK(rex_buf_append(&preface, REX_PROTOCOL_MAGIC, 8U, NULL) == REX_OK);
    CHECK(rex_buf_append(&preface, major, sizeof(major), NULL) == REX_OK);
    CHECK(rex_buf_append(&preface, body.data, body.len, NULL) == REX_OK);
    CHECK(
        handle_hello(&fixture.daemon, &fixture.link, view_of(preface.data, preface.len), NULL)
        == REX_ERR_INVALID
    );

    rex_buf_free(&body);
    rex_buf_free(&preface);
    fixture_close(&fixture);
}

static void test_backoff_and_stop_mapping(void)
{
    rex_core core;

    CHECK(reverse_test_next_backoff(0U) == 0U);
    CHECK(reverse_test_next_backoff(1U) == 2U);
    CHECK(
        reverse_test_next_backoff(REVERSE_RECONNECT_MIN_MS - 1U)
        == (REVERSE_RECONNECT_MIN_MS - 1U) * 2U
    );
    CHECK(reverse_test_next_backoff(REVERSE_RECONNECT_MIN_MS) == REVERSE_RECONNECT_MIN_MS * 2U);
    CHECK(
        reverse_test_next_backoff(REVERSE_RECONNECT_MAX_MS / 2U - 1U)
        == REVERSE_RECONNECT_MAX_MS - 2U
    );
    CHECK(reverse_test_next_backoff(REVERSE_RECONNECT_MAX_MS / 2U) == REVERSE_RECONNECT_MAX_MS);
    CHECK(reverse_test_next_backoff(REVERSE_RECONNECT_MAX_MS - 1U) == REVERSE_RECONNECT_MAX_MS);
    CHECK(reverse_test_next_backoff(REVERSE_RECONNECT_MAX_MS) == REVERSE_RECONNECT_MAX_MS);

    memset(&core, 0, sizeof(core));
    core.stop_reason = REX_STOP_NONE;
    CHECK(reverse_test_stop_result(&core, REX_ERR_INTERRUPTED));
    CHECK(core.stop_reason == REX_STOP_SIGNAL);
    core.stop_reason = REX_STOP_NONE;
    CHECK(!reverse_test_stop_result(&core, REX_OK));
    CHECK(!reverse_test_stop_result(&core, REX_ERR_IO));
    CHECK(core.stop_reason == REX_STOP_NONE);
}

static void test_connection_id_format(void)
{
    runtime_fixture fixture;
    rex_error error;
    rex_size index;
    char first[17];

    fixture_open(&fixture);
    rex_error_clear(&error);
    CHECK(reverse_link_make_connection(&fixture.daemon, &fixture.link, &error) == REX_OK);
    CHECK(strncmp(fixture.link.connection, "c89-conn-", 9U) == 0);
    CHECK(strlen(fixture.link.connection) == 16U);
    for (index = 9U; index < 16U; ++index)
        CHECK(fixture.link.connection[index] >= '0' && fixture.link.connection[index] <= '9');
    memcpy(first, fixture.link.connection, sizeof(first));
    CHECK(reverse_link_make_connection(&fixture.daemon, &fixture.link, &error) == REX_OK);
    CHECK(strcmp(first, fixture.link.connection) != 0);
    fixture_close(&fixture);
}

static const test_case cases[] = {
    {"link.connection_id_format", test_connection_id_format},
    {"link.reverse_control_rejections", test_reverse_control_rejections},
    {"link.activate_rejections", test_activate_rejections},
    {"link.activate_reply_backpressure", test_activate_reply_backpressure},
    {"link.direct_candidate_timeout", test_direct_candidate_timeout},
    {"link.direct_candidate_transport_failure", test_direct_candidate_transport_failure},
    {"link.direct_candidate_setup_failure", test_direct_candidate_setup_failure},
    {"link.retire_after_candidate_turn", test_retire_after_candidate_turn},
    {"link.source_output_after_candidate_turn", test_source_output_after_candidate_turn},
    {"link.detached_source_maintenance", test_detached_source_maintenance},
    {"link.candidate_activated_then_disconnected", test_candidate_activated_then_disconnected},
    {"link.protocol_minor_negotiation", test_protocol_minor_negotiation},
    {"link.liveness_probe_timeout", test_liveness_probe_timeout},
    {"link.broker_allowed", test_broker_allowed},
    {"link.hello_rejections", test_hello_rejections},
    {"link.backoff_and_stop_mapping", test_backoff_and_stop_mapping}
};
const test_case_group runtime_link_cases = {cases, sizeof(cases) / sizeof(cases[0])};
