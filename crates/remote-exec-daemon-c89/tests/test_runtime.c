/* Exercise event-loop transitions with the fake port, without exposing
   production-only test entry points or depending on worker scheduling. */
#include "../src/runtime/reverse.c"

#define CHECK(condition)                                                        \
    do {                                                                        \
        if (!(condition)) {                                                     \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition); \
            exit(1);                                                            \
        }                                                                       \
    } while (0)

typedef struct {
    rex_core core;
    daemon_state daemon;
    link_state link;
    reverse_context state;
} runtime_fixture;

static void fixture_open(runtime_fixture *fixture)
{
    rex_config config;
    rex_port *port = NULL;

    memset(fixture, 0, sizeof(*fixture));
    rex_config_defaults(&config);
    config.replay_window_bytes = 4096U;
    config.max_open_sessions = 4U;
    CHECK(rex_port_open(&port, NULL) == REX_OK);
    rex_port_set_log_level(port, REX_LOG_OFF);
    CHECK(rex_core_init(&fixture->core, port, &config, NULL) == REX_OK);
    fixture->daemon.core = &fixture->core;
    fixture->daemon.broker.max_open_sessions = config.max_open_sessions;
    fixture->state.daemon = &fixture->daemon;
    fixture->state.broker = &fixture->daemon.broker;
    fixture->state.link = &fixture->link;
    link_init(&fixture->link);
    fixture->link.mux = rex_yamux_create(REX_YAMUX_MODE_CLIENT, NULL, NULL);
    CHECK(fixture->link.mux != NULL);
}

static void fixture_close(runtime_fixture *fixture)
{
    rex_port *port = fixture->core.port;

    while (fixture->daemon.broker.sessions != NULL)
        remove_session(&fixture->state, fixture->daemon.broker.sessions,
            EXEC_DISPOSE_RETIRED);
    link_teardown(&fixture->link);
    free(fixture->daemon.send_buffer);
    rex_core_shutdown(&fixture->core);
    rex_port_close(port);
}

static exec_session *fixture_session(runtime_fixture *fixture)
{
    exec_session *session = create_session(&fixture->core, &fixture->state, 0U, NULL);

    CHECK(session != NULL);
    return session;
}

static void post_event(
    runtime_fixture *fixture,
    rex_u64 token,
    rex_event_type type,
    int code
)
{
    rex_event event;

    memset(&event, 0, sizeof(event));
    event.type = type;
    event.token = token;
    event.code = code;
    CHECK(rex_port_post_event(fixture->core.port, &event, NULL) == REX_OK);
    CHECK(process_port_events(&fixture->core, &fixture->state, NULL) == REX_OK);
}

static void post_output(runtime_fixture *fixture, rex_u64 token, const char *data)
{
    rex_event event;
    rex_block *block = rex_block_acquire(&fixture->core.blocks);

    CHECK(block != NULL);
    block->len = strlen(data);
    CHECK(block->len <= block->cap);
    memcpy(block->data, data, block->len);
    memset(&event, 0, sizeof(event));
    event.type = REX_EVENT_OUTPUT;
    event.token = token;
    event.block = block;
    CHECK(rex_port_post_event(fixture->core.port, &event, NULL) == REX_OK);
    CHECK(process_port_events(&fixture->core, &fixture->state, NULL) == REX_OK);
}

static unsigned free_blocks(const runtime_fixture *fixture)
{
    const rex_block *block;
    unsigned count = 0U;

    for (block = fixture->core.blocks.free_list; block != NULL; block = block->next)
        ++count;
    return count;
}

static void test_capture_event_order(void)
{
    runtime_fixture fixture;
    exec_session *session;
    rex_wire_SourceTerminal terminal;
    unsigned exit_first;
    unsigned failed;

    for (exit_first = 0U; exit_first < 2U; ++exit_first) {
        for (failed = 0U; failed < 2U; ++failed) {
            rex_event_type end = failed ? REX_EVENT_ERROR : REX_EVENT_OUTPUT_EOF;

            fixture_open(&fixture);
            session = fixture_session(&fixture);
            post_output(&fixture, session->token, "head");
            if (exit_first) {
                post_event(&fixture, session->token, REX_EVENT_EXIT, 7);
                CHECK(session->source_phase == EXEC_SOURCE_EXITED);
                CHECK(session->output.drain_deadline_ms != 0U);
                CHECK(!session_has_terminal(session));
                post_output(&fixture, session->token, "tail");
                post_event(&fixture, session->token, end, 0);
            } else {
                post_event(&fixture, session->token, end, 0);
                CHECK(session->source_phase == EXEC_SOURCE_RUNNING);
                CHECK(!session_has_terminal(session));
                post_event(&fixture, session->token, REX_EVENT_EXIT, 7);
            }
            CHECK(session_has_terminal(session));
            CHECK(session->terminal.final_offset == (exit_first ? 8U : 4U));
            CHECK(session->terminal.outcome.kind == (failed
                ? REX_WIRE_SOURCE_OUTCOME_KIND_CAPTURE_FAILED
                : REX_WIRE_SOURCE_OUTCOME_KIND_EXITED));
            CHECK(session->output.drain_deadline_ms == 0U);
            terminal = session->terminal;
            post_event(&fixture, session->token, REX_EVENT_ERROR, 0);
            post_event(&fixture, session->token, REX_EVENT_EXIT, 99);
            post_output(&fixture, session->token, "late");
            CHECK(memcmp(&terminal, &session->terminal, sizeof(terminal)) == 0);
            CHECK(session->offset == terminal.final_offset);
            CHECK(free_blocks(&fixture) == fixture.core.blocks.count);
            fixture_close(&fixture);
        }
    }
}

static void test_abandoned_source_late_events(void)
{
    runtime_fixture fixture;
    exec_session *session;
    unsigned exited;

    for (exited = 0U; exited < 2U; ++exited) {
        fixture_open(&fixture);
        session = fixture_session(&fixture);
        post_output(&fixture, session->token, "saved");
        if (exited)
            post_event(&fixture, session->token, REX_EVENT_EXIT, 0);
        abandon_session(&fixture.state, session);
        CHECK(session_orphaned(session));
        CHECK(session->source_phase == (exited ? EXEC_SOURCE_EXITED : EXEC_SOURCE_RUNNING));
        CHECK(session->output.data == NULL);
        post_event(&fixture, session->token, REX_EVENT_OUTPUT_EOF, 0);
        post_event(&fixture, session->token, REX_EVENT_ERROR, 0);
        post_event(&fixture, session->token, REX_EVENT_EXIT, 0);
        post_output(&fixture, session->token, "discarded");
        CHECK(!session_has_terminal(session));
        CHECK(session_orphaned(session));
        CHECK(session->offset == 5U);
        CHECK(free_blocks(&fixture) == fixture.core.blocks.count);
        detach_sessions(&fixture.state, 100U);
        expire_retention(&fixture.state, 100U
            + (rex_u64)fixture.core.config.broker_disconnect_ttl_seconds * 1000U);
        CHECK(fixture.daemon.broker.sessions == NULL);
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
        post_event(&fixture, completed->token, REX_EVENT_EXIT, 0);
        post_event(&fixture, completed->token, REX_EVENT_OUTPUT_EOF, 0);
        terminal = completed->terminal;
        completed->attachment.stream_id = 121U;
        completed->attachment.opened = 1;
        completed->attachment.takeover = 1;
        completed->attachment.replay_sent = 1;
        completed->attachment.sent_offset = completed->offset;
        completed->attachment.terminal_sent = 1;
        retiring = fixture_session(&fixture);
        token = retiring->token;
        begin_bounded_abandon(&fixture.state, retiring, 100U);
        deadline = retiring->retire.deadline_ms;
        retiring->retire.streams[0] = 123U;
        retiring->retire.count = 1U;
        detach_sessions(&fixture.state, 101U);
        CHECK(retiring->retire.count == 0U);
        CHECK(retiring->retire.deadline_ms == deadline);
        CHECK(session_retiring(retiring));
        CHECK(!completed->attachment.terminal_sent);
        CHECK(completed->attachment.stream_id == 0U);
        CHECK(!completed->attachment.opened);
        CHECK(!completed->attachment.takeover);
        CHECK(!completed->attachment.replay_sent);
        CHECK(completed->attachment.sent_offset == completed->offset);
        CHECK(memcmp(&terminal, &completed->terminal, sizeof(terminal)) == 0);
        post_event(&fixture, token, REX_EVENT_OUTPUT_EOF, 0);
        post_event(&fixture, token, REX_EVENT_ERROR, 0);
        CHECK(!session_has_terminal(retiring));
        if (exit_first) {
            post_event(&fixture, token, REX_EVENT_EXIT, 0);
        } else {
            CHECK(expire_retires(&fixture.state, deadline - 1U, NULL) == REX_OK);
            CHECK(find_session_by_token(&fixture.state, token) == retiring);
            CHECK(expire_retires(&fixture.state, deadline, NULL) == REX_OK);
        }
        CHECK(find_session_by_token(&fixture.state, token) == NULL);
        post_output(&fixture, token, "after removal");
        CHECK(free_blocks(&fixture) == fixture.core.blocks.count);
        fixture_close(&fixture);
    }
}

static rex_u32 issue_release(runtime_fixture *fixture, exec_session *session, int abandon)
{
    rex_wire_ExecRelease release;
    rex_u32 id = 0U;
    rex_buf body;
    exec_stream *stream;

    CHECK(rex_yamux_open_stream(fixture->link.mux, &id, NULL) == REX_OK);
    stream = open_stream(&fixture->state, id);
    CHECK(stream != NULL);
    memset(&release, 0, sizeof(release));
    release.daemon_session_id = str_of(session->id);
    release.mode.kind = abandon ? REX_WIRE_EXEC_RELEASE_MODE_KIND_ABANDON
        : REX_WIRE_EXEC_RELEASE_MODE_KIND_COMMITTED;
    if (abandon)
        release.mode.value.as_abandon = REX_WIRE_EXEC_CLOSE_CAUSE_ABANDONED;
    else
        release.mode.value.as_committed = session->offset;
    rex_buf_init(&body);
    CHECK(rex_wire_ExecRelease_write(&body, &release, 0U, NULL) == REX_OK);
    CHECK(handle_exec_release(&fixture->state, stream,
        view_of(body.data, body.len), NULL) == REX_OK);
    rex_buf_free(&body);
    return id;
}

static void check_response(runtime_fixture *fixture, rex_u32 id, rex_message_kind expected)
{
    rex_yamux_frame frame;
    int found = 0;

    while (rex_yamux_next_frame(fixture->link.mux, &frame)) {
        rex_yamux_header header;

        CHECK(rex_yamux_decode_header(frame.header, sizeof(frame.header),
            REX_YAMUX_MAX_FRAME_DATA, &header) == REX_YAMUX_HEADER_OK);
        if (header.stream_id == id && frame.body_len != 0U) {
            rex_message_kind kind;
            rex_view body;
            rex_size consumed;

            CHECK(rex_envelope_decode(view_of(frame.body, frame.body_len),
                &kind, &body, &consumed, NULL) == REX_ENVELOPE_OK);
            CHECK(kind == expected);
            CHECK(consumed == frame.body_len);
            if (kind == REX_MSG_ERROR) {
                rex_wire_Error error;
                rex_arena arena;

                rex_arena_init(&arena);
                CHECK(rex_wire_Error_decode(body, &error, &arena, 0U, NULL) == REX_OK);
                CHECK(str_equal(error.code, "bad_request"));
                rex_arena_reset(&arena);
            }
            ++found;
        }
        rex_yamux_frame_release(&frame);
    }
    CHECK(found == 1);
}

static void test_capture_failed_release(void)
{
    runtime_fixture fixture;
    exec_session *session;
    rex_u32 id;

    fixture_open(&fixture);
    session = fixture_session(&fixture);
    post_event(&fixture, session->token, REX_EVENT_ERROR, 0);
    post_event(&fixture, session->token, REX_EVENT_EXIT, 1);
    CHECK(session_has_terminal(session));
    id = issue_release(&fixture, session, 0);
    CHECK(fixture.daemon.broker.sessions == session);
    check_response(&fixture, id, REX_MSG_ERROR);
    id = issue_release(&fixture, session, 1);
    CHECK(fixture.daemon.broker.sessions == NULL);
    check_response(&fixture, id, REX_MSG_EXEC_RELEASED);
    fixture_close(&fixture);
}

static rex_result fail_transfer_send(
    void *ctx,
    rex_u32 stream_id,
    rex_message_kind kind,
    const void *data,
    rex_size len,
    rex_error *err
)
{
    REX_UNUSED(ctx);
    REX_UNUSED(stream_id);
    REX_UNUSED(kind);
    REX_UNUSED(data);
    REX_UNUSED(len);
    rex_error_set(err, REX_ERR_NOMEM, "injected transfer send failure");
    return REX_ERR_NOMEM;
}

static void test_transfer_stream_isolation(void)
{
    runtime_fixture fixture;
    rex_transfer_io io;
    rex_transfer_limits limits;
    rex_wire_ExportOpen open;
    rex_yamux_header header;
    rex_u8 wire[REX_YAMUX_HEADER_LEN];
    rex_u32 id;
    exec_stream *stream;
    rex_bool progress;
    unsigned processed;
    unsigned reset;

    for (reset = 0U; reset < 2U; ++reset) {
        fixture_open(&fixture);
        fixture.link.state = REVERSE_DONE;
        CHECK(rex_yamux_open_stream(fixture.link.mux, &id, NULL) == REX_OK);
        stream = open_stream(&fixture.state, id);
        CHECK(stream != NULL);
        io.ctx = &fixture.link;
        io.send = reset ? transfer_send_link : fail_transfer_send;
        io.window = transfer_window_link;
        io.consume = transfer_consume_link;
        memset(&limits, 0, sizeof(limits));
        limits.max_path_bytes = 512U;
        limits.max_entries = 64U;
        memset(&open, 0, sizeof(open));
        open.compression = REX_WIRE_TRANSFER_COMPRESSION_NONE;
        /* No paths queues an Error frame, still pending when RST arrives. */
        CHECK(rex_transfer_export_open(&stream->transfer, &io, id,
            "daemon", "instance", &open, &limits, NULL) == REX_OK);
        stream->role = REVERSE_STREAM_TRANSFER;
        fixture.link.transfers[0].transfer = stream->transfer;
        fixture.link.transfers[0].stream_id = id;
        fixture.link.transfer_count = 1U;
        if (reset) {
            memset(&header, 0, sizeof(header));
            header.type = REX_YAMUX_DATA;
            header.flags = REX_YAMUX_FLAG_RST;
            header.stream_id = id;
            rex_yamux_encode_header(wire, &header);
            CHECK(rex_yamux_input(fixture.link.mux, wire, sizeof(wire), NULL) == REX_OK);
            CHECK(!rex_yamux_has_stream(fixture.link.mux, id));
        }
        progress = REX_FALSE;
        CHECK(flush_transfers(&fixture.state, &progress, NULL) == REX_OK);
        CHECK(progress);
        CHECK(fixture.link.transfer_count == 0U);
        CHECK(fixture.link.transfers[0].transfer == NULL);
        CHECK(find_stream(&fixture.state, id) == NULL);
        CHECK(!rex_yamux_has_stream(fixture.link.mux, id));
        /* Dispatch the delayed RESET after cleanup; it must be harmless. */
        CHECK(process_yamux_events(&fixture.core, &fixture.state,
            &processed, NULL) == REX_OK);
        CHECK(!rex_yamux_failed(fixture.link.mux));
        CHECK(!rex_yamux_closed(fixture.link.mux));
        CHECK(rex_yamux_open_stream(fixture.link.mux, &id, NULL) == REX_OK);
        stream = open_stream(&fixture.state, id);
        CHECK(stream != NULL);
        CHECK(send_exec_control_reply(&fixture.state, stream,
            REX_MSG_EXEC_RELEASED, NULL) == REX_OK);
        check_response(&fixture, id, REX_MSG_EXEC_RELEASED);
        fixture_close(&fixture);
    }
}

int main(void)
{
    test_capture_event_order();
    test_abandoned_source_late_events();
    test_cleanup_survives_detach();
    test_capture_failed_release();
    test_transfer_stream_isolation();
    puts("runtime tests passed");
    return 0;
}
