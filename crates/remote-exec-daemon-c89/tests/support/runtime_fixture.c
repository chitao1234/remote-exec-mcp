#include "runtime_fixture.h"

int text_is(rex_str value, const char *expected)
{
    return value.len == strlen(expected) && memcmp(value.data, expected, value.len) == 0;
}

rex_result feed_yamux(rex_yamux *connection, const rex_u8 *data, rex_size len)
{
    while (len != 0U) {
        rex_u8 *dst = NULL;
        rex_size capacity = 0U;
        rex_result result = rex_yamux_input_reserve(connection, &dst, &capacity, NULL);

        if (result != REX_OK)
            return result;
        if (capacity > len)
            capacity = len;
        memcpy(dst, data, capacity);
        result = rex_yamux_input_commit(connection, capacity, NULL);
        if (result != REX_OK)
            return result;
        data += capacity;
        len -= capacity;
    }
    return REX_OK;
}

void fixture_open(runtime_fixture *fixture)
{
    rex_config config;
    rex_loop *loop = NULL;
    rex_spawner *spawner = NULL;

    memset(fixture, 0, sizeof(*fixture));
    runtime_test_begin();
    rex_yamux_test_fail_create(0);
    rex_stop_reset();
    rex_config_defaults(&config);
    config.replay_window_bytes = 4096U;
    config.max_open_sessions = 4U;
    CHECK(rex_loop_open(&loop, NULL) == REX_OK);
    CHECK(rex_spawner_open(&spawner, NULL) == REX_OK);
    rex_log_set_level(REX_LOG_OFF);
    CHECK(rex_core_init(&fixture->core, loop, spawner, &config, NULL) == REX_OK);
    CHECK(reverse_exec_runtime_init(&fixture->daemon, &fixture->core, NULL) == REX_OK);
    fixture->daemon.links.active = &fixture->link;
    reverse_link_init(&fixture->link);
    reverse_transport_set_net(&fixture->link, runtime_test_net_open());
    fixture->network = runtime_test_net_state(fixture->link.transport.net);
    fixture->link.mux = rex_yamux_create(REX_YAMUX_MODE_CLIENT, NULL, NULL);
    CHECK(fixture->link.mux != NULL);
}

void fixture_close(runtime_fixture *fixture)
{
    rex_loop *loop = fixture->core.loop;
    rex_spawner *spawner = fixture->core.spawner;

    reverse_exec_runtime_shutdown(&fixture->daemon);
    reverse_link_teardown(&fixture->link);
    rex_core_shutdown(&fixture->core);
    rex_spawner_close(spawner);
    rex_loop_close(loop);
    runtime_test_end();
    rex_stop_reset();
}

exec_stream *open_stream(link_state *link, rex_u32 id)
{
    unsigned index;
    for (index = 0U; index < REVERSE_MAX_STREAMS; ++index) {
        if (link->streams[index].id == 0U) {
            exec_stream *stream = &link->streams[index];
            stream->id = id;
            stream->role = REVERSE_STREAM_UNKNOWN;
            return stream;
        }
    }
    return NULL;
}

rex_result
process_stream_input(daemon_state *daemon, link_state *link, exec_stream *stream, rex_error *err)
{
    rex_yamux_event event;
    memset(&event, 0, sizeof(event));
    event.type = REX_YAMUX_EV_STREAM_DATA;
    event.stream_id = stream->id;
    return reverse_link_handle_event(daemon, link, &event, err);
}

exec_session *fixture_session(runtime_fixture *fixture)
{
    exec_session *session = create_session(&fixture->daemon, 0U, NULL);

    CHECK(session != NULL);
    if (session != NULL)
        rex_source_started(session->source);
    return session;
}

void post_event(runtime_fixture *fixture, rex_u64 token, test_source_change change, int code)
{
    exec_session *session = find_session_by_token(&fixture->daemon.exec, token);

    if (session == NULL)
        return;
    if (change == TEST_PROCESS_EXIT)
        rex_source_exited(session->source, code, 0, REX_OK, 0U);
    else
        rex_source_finish(
            session->source,
            change == TEST_CAPTURE_EOF ? REX_OK : REX_ERR_IO,
            change == TEST_CAPTURE_EOF ? REX_SOURCE_ERROR_NONE : REX_SOURCE_ERROR_READ,
            0U
        );
    CHECK(reverse_exec_process_port_events(&fixture->daemon, NULL) == REX_OK);
}

void append_output(exec_session *session, const void *data, rex_size len)
{
    rex_size written;
    rex_result result = rex_source_write(session->source, data, len, &written);

    CHECK(result == REX_ERR_CLOSED || (result == REX_OK && written == len));
}

void post_output(runtime_fixture *fixture, rex_u64 token, const char *data)
{
    exec_session *session = find_session_by_token(&fixture->daemon.exec, token);

    if (session != NULL)
        append_output(session, data, strlen(data));
    CHECK(reverse_exec_process_port_events(&fixture->daemon, NULL) == REX_OK);
}

rex_u32 issue_release(runtime_fixture *fixture, exec_session *session, int abandon)
{
    rex_wire_ExecRelease release;
    rex_u32 id = 0U;
    rex_buf body;
    exec_stream *stream;

    CHECK(rex_yamux_open_stream(fixture->link.mux, &id, NULL) == REX_OK);
    stream = open_stream(&fixture->link, id);
    CHECK(stream != NULL);
    memset(&release, 0, sizeof(release));
    release.daemon_session_id = str_of(session->id);
    release.mode.kind = abandon ? REX_WIRE_EXEC_RELEASE_MODE_KIND_ABANDON
                                : REX_WIRE_EXEC_RELEASE_MODE_KIND_COMMITTED;
    if (abandon)
        release.mode.value.as_abandon = REX_WIRE_EXEC_CLOSE_CAUSE_ABANDONED;
    else
        release.mode.value.as_committed = session_source(session).next_offset;
    rex_buf_init(&body);
    CHECK(rex_wire_ExecRelease_write(&body, &release, 0U, NULL) == REX_OK);
    CHECK(
        rex_envelope_encode(
            &stream->input,
            REX_MSG_EXEC_RELEASE,
            view_of(body.data, body.len),
            NULL
        )
        == REX_OK
    );
    CHECK(process_stream_input(&fixture->daemon, &fixture->link, stream, NULL) == REX_OK);
    rex_buf_free(&body);
    return id;
}

void check_response(runtime_fixture *fixture, rex_u32 id, rex_message_kind expected)
{
    rex_yamux_frame frame;
    int found = 0;
    unsigned finishes = 0U;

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
        if (header.stream_id == id) {
            CHECK((header.flags & REX_YAMUX_FLAG_RST) == 0U);
            if ((header.flags & REX_YAMUX_FLAG_FIN) != 0U)
                ++finishes;
        }
        if (header.stream_id == id && frame.body_len != 0U) {
            rex_message_kind kind;
            rex_view body;
            rex_size consumed;

            CHECK(
                rex_envelope_decode(
                    view_of(frame.body, frame.body_len),
                    &kind,
                    &body,
                    &consumed,
                    NULL
                )
                == REX_ENVELOPE_OK
            );
            CHECK(kind == expected);
            CHECK(consumed == frame.body_len);
            if (kind == REX_MSG_ERROR) {
                rex_wire_ErrorReply error;
                rex_arena arena;

                rex_arena_init(&arena);
                CHECK(rex_wire_ErrorReply_decode(body, &error, &arena, 0U, NULL) == REX_OK);
                CHECK(text_is(error.code, "bad_request"));
                rex_arena_reset(&arena);
            }
            ++found;
        }
        rex_yamux_frame_release(&frame);
    }
    CHECK(found == 1);
    CHECK(finishes == (expected == REX_MSG_ACTIVATED ? 0U : 1U));
}

rex_u32 blocked_stream(runtime_fixture *fixture)
{
    rex_yamux_config config;
    rex_u32 id;
    rex_size accepted;
    rex_u8 data[128];

    rex_yamux_default_config(&config);
    config.initial_window = sizeof(data);
    config.max_frame_data = sizeof(data);
    config.max_output_bytes = sizeof(data) + REX_YAMUX_HEADER_LEN;
    rex_yamux_destroy(fixture->link.mux);
    fixture->link.mux = rex_yamux_create(REX_YAMUX_MODE_CLIENT, &config, NULL);
    CHECK(fixture->link.mux != NULL);
    CHECK(rex_yamux_open_stream(fixture->link.mux, &id, NULL) == REX_OK);
    rex_yamux_discard_output(fixture->link.mux);
    memset(data, 'x', sizeof(data));
    CHECK(
        rex_yamux_write_stream(fixture->link.mux, id, data, sizeof(data), &accepted, NULL) == REX_OK
    );
    rex_yamux_discard_output(fixture->link.mux);
    return id;
}

void restore_window(runtime_fixture *fixture, rex_u32 id)
{
    rex_yamux_header header;
    rex_u8 wire[REX_YAMUX_HEADER_LEN];

    memset(&header, 0, sizeof(header));
    header.type = REX_YAMUX_WINDOW_UPDATE;
    header.stream_id = id;
    header.length = 128U;
    rex_yamux_encode_header(wire, &header);
    CHECK(feed_yamux(fixture->link.mux, wire, sizeof(wire)) == REX_OK);
}

void run_until_wait(runtime_fixture *fixture)
{
    unsigned turns;
    for (turns = 0U; turns < 128U; ++turns) {
        reverse_step step;
        CHECK(reverse_link_step(&fixture->daemon, &fixture->link, &step, NULL) == REX_OK);
        CHECK(step.action != REVERSE_STEP_CLOSED);
        if (step.action != REVERSE_STEP_PROGRESS) {
            fixture->last_wait = step.action;
            return;
        }
    }
    CHECK(0); /* Regressions fail rather than spin. */
}

void captured_stream(runtime_fixture *fixture, rex_u32 id, rex_buf *data)
{
    rex_size offset = 0U;

    while (offset < fixture->network->output.len) {
        rex_yamux_header header;

        CHECK(
            rex_yamux_decode_header(
                fixture->network->output.data + offset,
                fixture->network->output.len - offset,
                REX_YAMUX_MAX_FRAME_DATA,
                &header
            )
            == REX_YAMUX_HEADER_OK
        );
        offset += REX_YAMUX_HEADER_LEN;
        if (header.type == REX_YAMUX_DATA) {
            CHECK(header.length <= fixture->network->output.len - offset);
            if (header.stream_id == id)
                CHECK(
                    rex_buf_append(
                        data,
                        fixture->network->output.data + offset,
                        header.length,
                        NULL
                    )
                    == REX_OK
                );
            offset += header.length;
        }
    }
}

void candidate_open(runtime_fixture *fixture, link_state *candidate)
{
    reverse_link_init(candidate);
    reverse_transport_set_net(candidate, runtime_test_net_open());
    candidate->mux = rex_yamux_create(REX_YAMUX_MODE_CLIENT, NULL, NULL);
    CHECK(candidate->mux != NULL);
    fixture->core.config.connection_mode = REX_CONNECTION_DIRECT;
    fixture->daemon.links.candidate = candidate;
}
