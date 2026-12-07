#include "../support/runtime_fixture.h"

static void test_exec_continues_without_input(void)
{
    runtime_fixture fixture;
    exec_session *session;
    rex_u32 id;
    rex_bool progress;
    rex_bool lost;
    unsigned direct;

    for (direct = 0U; direct < 2U; ++direct) {
        fixture_open(&fixture);
        fixture.link.state = REVERSE_DONE;
        fixture.core.config.replay_window_bytes = 2U * REVERSE_OUTPUT_QUANTUM;
        fixture.daemon.exec.output_capacity = REVERSE_OUTPUT_QUANTUM;

        memset(fixture.daemon.exec.output_buffer, 'x', REVERSE_OUTPUT_QUANTUM);
        CHECK(rex_yamux_open_stream(fixture.link.mux, &id, NULL) == REX_OK);
        rex_yamux_discard_output(fixture.link.mux);
        session = fixture_session(&fixture);
        session->state.attachment.stream_id = id;
        session->state.attachment.opened = 1;
        session->state.attachment.takeover = 1;
        session->state.attachment.replay_sent = 1;
        append_output(
            session,
            (const rex_u8 *)fixture.daemon.exec.output_buffer,
            REVERSE_OUTPUT_QUANTUM
        );
        append_output(
            session,
            (const rex_u8 *)fixture.daemon.exec.output_buffer,
            REVERSE_OUTPUT_QUANTUM
        );
        if (direct) {
            CHECK(reverse_exec_flush_sessions(&fixture.daemon, &progress, NULL) == REX_OK);
            CHECK(
                progress
                && session->state.attachment.sent_offset < session_source(session).next_offset
            );
            reverse_direct_process_link(&fixture.daemon, &fixture.link, &progress, &lost);
            CHECK(progress && !lost);
            CHECK(reverse_exec_flush_sessions(&fixture.daemon, &progress, NULL) == REX_OK);
            CHECK(progress);
            reverse_direct_process_link(&fixture.daemon, &fixture.link, &progress, &lost);
            CHECK(progress && !lost);
            reverse_direct_process_link(&fixture.daemon, &fixture.link, &progress, &lost);
            CHECK(!progress && !lost);
        } else {
            run_until_wait(&fixture);
        }
        CHECK(session->state.attachment.sent_offset == session_source(session).next_offset);
        CHECK(fixture.network->output.len > 2U * REVERSE_OUTPUT_QUANTUM);
        CHECK(reverse_transport_pending(&fixture.link) == 0U);
        fixture_close(&fixture);
    }
}

static void test_coalesced_source_failure(void)
{
    runtime_fixture fixture;
    exec_session *session;
    rex_wire_SourceTerminal terminal;
    unsigned scenario;

    for (scenario = 0U; scenario < 6U; ++scenario) {
        fixture_open(&fixture);
        session = fixture_session(&fixture);
        if (!(scenario % 2U))
            reverse_link_disconnect(&fixture.daemon, &fixture.link);
        /* Output, exit and capture completion share one ready node. Every
           accepted byte is already in the authoritative source ring. */
        append_output(session, "accepted prefix", strlen("accepted prefix"));
        rex_source_exited(
            session->source,
            0,
            scenario >= 2U ? 9 : 0,
            scenario >= 4U ? REX_ERR_IO : REX_OK,
            123U
        );
        rex_source_finish(session->source, REX_ERR_IO, REX_SOURCE_ERROR_READ, 456U);
        CHECK(reverse_exec_process_port_events(&fixture.daemon, NULL) == REX_OK);
        CHECK(reverse_exec_state_has_terminal(&session->state));
        CHECK(session->state.terminal.final_offset == strlen("accepted prefix"));
        CHECK(session->state.terminal.outcome.kind == REX_WIRE_SOURCE_OUTCOME_KIND_CAPTURE_FAILED);
        CHECK(
            session->state.terminal.outcome.value.as_capture_failed.has_process_exit
            == (scenario < 4U)
        );
        if (scenario < 4U) {
            CHECK(
                session->state.terminal.outcome.value.as_capture_failed.process_exit.kind
                == (scenario >= 2U ? REX_WIRE_PROCESS_EXIT_KIND_SIGNAL
                                   : REX_WIRE_PROCESS_EXIT_KIND_CODE)
            );
            if (scenario >= 2U)
                CHECK(
                    session->state.terminal.outcome.value.as_capture_failed.process_exit.value
                        .as_signal
                    == 9
                );
            else
                CHECK(
                    session->state.terminal.outcome.value.as_capture_failed.process_exit.value
                        .as_code
                    == 0
                );
        }
        terminal = session->state.terminal;
        post_event(&fixture, session->token, TEST_CAPTURE_EOF, 0);
        post_event(&fixture, session->token, TEST_PROCESS_EXIT, 5);
        CHECK(memcmp(&terminal, &session->state.terminal, sizeof(terminal)) == 0);
        fixture_close(&fixture);
    }
}

static void test_resume_eviction_while_blocked(void)
{
    unsigned replay_before_block;

    for (replay_before_block = 0U; replay_before_block < 2U; ++replay_before_block) {
        runtime_fixture fixture;
        exec_session *session;
        exec_stream *stream;
        rex_wire_ExecOpen open;
        rex_wire_ExecControlResponse opened;
        rex_wire_ReplayInfo replay;
        rex_wire_ExecOutputChunk output;
        rex_wire_GapInfo gap;
        rex_wire_SourceTerminal terminal;
        rex_yamux_header update;
        rex_u8 wire[REX_YAMUX_HEADER_LEN];
        rex_buf body;
        rex_buf envelope;
        rex_buf response;
        rex_arena arena;
        rex_source_view view;
        rex_bool progress;
        rex_size written;
        rex_size available;
        rex_size credit = 0U;
        rex_size offset = 0U;
        rex_u64 next = 16U;
        rex_u32 id;
        unsigned turn;
        unsigned messages = 0U;
        unsigned chunks = 0U;
        static const char tail[] = "qrstuvwxyzABCDEF";

        fixture_open(&fixture);
        fixture.link.state = REVERSE_DONE;
        fixture.core.config.replay_window_bytes = 16U;
        fixture.daemon.exec.output_capacity = 5U;

        id = blocked_stream(&fixture);
        strcpy(fixture.link.broker_id, "owner");
        session = fixture_session(&fixture);
        strcpy(session->owner_broker_id, "owner");
        append_output(session, "abcdefghijklmnop", 16U);
        CHECK(rex_source_submit(session->source, 16U) == REX_OK);
        stream = open_stream(&fixture.link, id);
        CHECK(stream != NULL);
        rex_buf_init(&body);
        rex_buf_init(&envelope);
        rex_buf_init(&response);
        rex_arena_init(&arena);
        memset(&open, 0, sizeof(open));
        open.kind = REX_WIRE_EXEC_OPEN_KIND_RESUME;
        open.value.as_resume.daemon_session_id = str_of(session->id);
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
        CHECK(stream->role == REVERSE_STREAM_EXEC && stream->session == session);
        CHECK(session->state.attachment.sent_offset == 0U && session->state.attachment.takeover);

        if (replay_before_block) {
            /* Grant exactly Opened+ReplayInfo, leaving zero window for Gap
               or output. Both are real replies produced by the flush. */
            memset(&opened, 0, sizeof(opened));
            opened.daemon_session_id = str_of(session->id);
            opened.daemon_instance_id.data = fixture.daemon.instance;
            opened.daemon_instance_id.len = 16U;
            rex_buf_clear(&body);
            CHECK(rex_wire_ExecControlResponse_write(&body, &opened, 0U, NULL) == REX_OK);
            CHECK(
                rex_envelope_encode(
                    &envelope,
                    REX_MSG_EXEC_OPENED,
                    view_of(body.data, body.len),
                    NULL
                )
                == REX_OK
            );
            memset(&replay, 0, sizeof(replay));
            replay.total_bytes = 16U;
            rex_buf_clear(&body);
            CHECK(rex_wire_ReplayInfo_write(&body, &replay, 0U, NULL) == REX_OK);
            CHECK(
                rex_envelope_encode(
                    &envelope,
                    REX_MSG_REPLAY_INFO,
                    view_of(body.data, body.len),
                    NULL
                )
                == REX_OK
            );
            credit = envelope.len;
            memset(&update, 0, sizeof(update));
            update.type = REX_YAMUX_WINDOW_UPDATE;
            update.stream_id = id;
            update.length = (rex_u32)credit;
            rex_yamux_encode_header(wire, &update);
            CHECK(feed_yamux(fixture.link.mux, wire, sizeof(wire)) == REX_OK);
        }
        CHECK(reverse_exec_flush_sessions(&fixture.daemon, &progress, NULL) == REX_OK);
        CHECK(session->state.attachment.sent_offset == 0U);
        CHECK(session->state.attachment.replay_sent == (int)replay_before_block);
        CHECK(rex_yamux_send_window(fixture.link.mux, id) == 0U);
        if (replay_before_block) {
            CHECK(progress);
            CHECK(reverse_link_pump(&fixture.daemon, &fixture.link, &progress, NULL) == REX_OK);
            CHECK(progress);
        } else {
            CHECK(!progress && !session->state.attachment.opened);
        }

        /* Resume must not lower the old submitted high-water mark. A live
           producer can evict history while this attachment is blocked. */
        CHECK(rex_source_write(session->source, "qrstuvwx", 8U, &written) == REX_OK);
        CHECK(written == 8U);
        view = session_source(session);
        CHECK(view.earliest_offset == 8U && view.next_offset == 24U);
        CHECK(reverse_exec_flush_sessions(&fixture.daemon, &progress, NULL) == REX_OK);
        CHECK(!progress && session->state.attachment.sent_offset == 0U);
        CHECK(rex_source_write(session->source, "yzABCDEF", 8U, &written) == REX_OK);
        CHECK(written == 8U);
        view = session_source(session);
        CHECK(view.earliest_offset == 16U && view.next_offset == 32U);
        CHECK(rex_source_writable(session->source, 1U, &available, 0U) == REX_ERR_AGAIN);
        CHECK(available == 0U);
        CHECK(rex_source_write(session->source, "!", 1U, &written) == REX_ERR_AGAIN);
        CHECK(written == 0U);
        rex_source_finish(session->source, REX_OK, REX_SOURCE_ERROR_NONE, 0U);
        rex_source_exited(session->source, 7, 0, REX_OK, 0U);
        CHECK(reverse_exec_process_port_events(&fixture.daemon, NULL) == REX_OK);
        CHECK(
            reverse_exec_state_has_terminal(&session->state)
            && session->state.terminal.final_offset == 32U
        );

        for (turn = 0U; turn < 16U && !session->state.attachment.terminal_sent; ++turn) {
            restore_window(&fixture, id);
            CHECK(reverse_exec_flush_sessions(&fixture.daemon, &progress, NULL) == REX_OK);
            CHECK(reverse_link_pump(&fixture.daemon, &fixture.link, &progress, NULL) == REX_OK);
        }
        CHECK(session->state.attachment.terminal_sent);
        CHECK(session->state.attachment.sent_offset == 32U);
        captured_stream(&fixture, id, &response);
        while (offset < response.len) {
            rex_message_kind kind;
            rex_view payload;
            rex_size consumed;

            CHECK(
                rex_envelope_decode(
                    view_of(response.data + offset, response.len - offset),
                    &kind,
                    &payload,
                    &consumed,
                    NULL
                )
                == REX_ENVELOPE_OK
            );
            if (messages == 0U) {
                CHECK(kind == REX_MSG_EXEC_OPENED);
                CHECK(
                    rex_wire_ExecControlResponse_decode(payload, &opened, &arena, 0U, NULL)
                    == REX_OK
                );
                CHECK(text_is(opened.daemon_session_id, session->id));
            } else if (messages == 1U) {
                CHECK(kind == REX_MSG_REPLAY_INFO);
                CHECK(rex_wire_ReplayInfo_decode(payload, &replay, &arena, 0U, NULL) == REX_OK);
                CHECK(replay.earliest_offset == (replay_before_block ? 0U : 16U));
                CHECK(replay.total_bytes == (replay_before_block ? 16U : 32U));
            } else if (messages == 2U) {
                CHECK(kind == REX_MSG_EXEC_GAP);
                CHECK(rex_wire_GapInfo_decode(payload, &gap, &arena, 0U, NULL) == REX_OK);
                CHECK(gap.from_offset == 0U && gap.to_offset == 16U);
                CHECK(gap.reason == REX_WIRE_GAP_REASON_REPLAY_OVERFLOW);
            } else if (kind == REX_MSG_EXEC_OUTPUT_CHUNK) {
                CHECK(
                    rex_wire_ExecOutputChunk_decode(payload, &output, &arena, 0U, NULL) == REX_OK
                );
                CHECK(output.from_offset == next && output.text.len != 0U);
                CHECK(output.text.len <= 32U - next);
                CHECK(
                    memcmp(output.text.data, tail + (rex_size)(next - 16U), output.text.len) == 0
                );
                next += output.text.len;
                ++chunks;
            } else {
                CHECK(kind == REX_MSG_EXEC_TERMINAL && next == 32U);
                CHECK(
                    rex_wire_SourceTerminal_decode(payload, &terminal, &arena, 0U, NULL) == REX_OK
                );
                CHECK(terminal.final_offset == 32U);
                CHECK(terminal.outcome.kind == REX_WIRE_SOURCE_OUTCOME_KIND_EXITED);
                CHECK(terminal.outcome.value.as_exited.value.as_code == 7);
                CHECK(offset + consumed == response.len);
            }
            ++messages;
            offset += consumed;
            rex_arena_reset(&arena);
        }
        CHECK(chunks >= 2U && next == 32U);
        CHECK(messages == chunks + 4U);
        rex_buf_free(&response);
        rex_buf_free(&envelope);
        rex_buf_free(&body);
        fixture_close(&fixture);
    }
}

static void test_output_utf8_boundaries(void)
{
    static const char text[] = "abcdefghijklmn\xe2\x82\xac\0\xf0\x9f\x98\x80!";
    unsigned overflow;

    for (overflow = 0U; overflow < 2U; ++overflow) {
        runtime_fixture fixture;
        exec_session *session;
        rex_buf response;
        rex_arena arena;
        rex_size offset = 0U;
        rex_u64 next = overflow ? 4U : 0U;
        rex_bool progress;
        rex_u32 id;
        unsigned gaps = 0U;
        const char *expected = overflow ? "abcdefghijkl!" : text;
        rex_size expected_len = overflow ? 13U : sizeof(text) - 1U;
        rex_size received = 0U;

        fixture_open(&fixture);
        fixture.link.state = REVERSE_DONE;
        fixture.core.config.replay_window_bytes = 16U;
        fixture.daemon.exec.output_capacity = 5U;

        CHECK(rex_yamux_open_stream(fixture.link.mux, &id, NULL) == REX_OK);
        rex_yamux_discard_output(fixture.link.mux);
        session = fixture_session(&fixture);
        session->state.attachment.stream_id = id;
        session->state.attachment.opened = 1;
        session->state.attachment.takeover = 1;
        session->state.attachment.replay_sent = 1;
        if (overflow) {
            append_output(
                session,
                "\xf0\x9f\x98\x80"
                "abcdefghijkl",
                16U
            );
            CHECK(rex_source_submit(session->source, 16U) == REX_OK);
            append_output(session, "!", 1U);
            CHECK(session_source(session).earliest_offset == 1U);
        } else {
            /* Filling the ring can publish only the first two bytes of a
               character. Send the complete prefix to unblock its final byte. */
            append_output(session, text, 16U);
            CHECK(reverse_exec_flush_sessions(&fixture.daemon, &progress, NULL) == REX_OK);
            CHECK(progress && session->state.attachment.sent_offset == 14U);
            append_output(session, text + 16U, sizeof(text) - 1U - 16U);
        }
        post_event(&fixture, session->token, TEST_CAPTURE_EOF, 0);
        post_event(&fixture, session->token, TEST_PROCESS_EXIT, 0);
        CHECK(reverse_exec_flush_sessions(&fixture.daemon, &progress, NULL) == REX_OK);
        CHECK(progress && session->state.attachment.terminal_sent);
        CHECK(reverse_link_pump(&fixture.daemon, &fixture.link, &progress, NULL) == REX_OK);
        rex_buf_init(&response);
        rex_arena_init(&arena);
        captured_stream(&fixture, id, &response);
        while (offset < response.len) {
            rex_message_kind kind;
            rex_view payload;
            rex_size consumed;

            CHECK(
                rex_envelope_decode(
                    view_of(response.data + offset, response.len - offset),
                    &kind,
                    &payload,
                    &consumed,
                    NULL
                )
                == REX_ENVELOPE_OK
            );
            if (kind == REX_MSG_EXEC_GAP) {
                rex_wire_GapInfo gap;

                CHECK(rex_wire_GapInfo_decode(payload, &gap, &arena, 0U, NULL) == REX_OK);
                CHECK(overflow && gaps == 0U && received == 0U);
                CHECK(gap.from_offset == 0U && gap.to_offset == 4U);
                CHECK(gap.reason == REX_WIRE_GAP_REASON_REPLAY_OVERFLOW);
                ++gaps;
            } else if (kind == REX_MSG_EXEC_OUTPUT_CHUNK) {
                rex_wire_ExecOutputChunk output;

                CHECK(
                    rex_wire_ExecOutputChunk_decode(payload, &output, &arena, 0U, NULL) == REX_OK
                );
                CHECK(output.from_offset == next && output.text.len != 0U);
                CHECK(output.text.len <= expected_len - received);
                CHECK(memcmp(output.text.data, expected + received, output.text.len) == 0);
                received += output.text.len;
                next += output.text.len;
            } else {
                rex_wire_SourceTerminal terminal;

                CHECK(kind == REX_MSG_EXEC_TERMINAL);
                CHECK(
                    rex_wire_SourceTerminal_decode(payload, &terminal, &arena, 0U, NULL) == REX_OK
                );
                CHECK(terminal.final_offset == next && received == expected_len);
                CHECK(offset + consumed == response.len);
            }
            offset += consumed;
            rex_arena_reset(&arena);
        }
        CHECK(gaps == overflow && received == expected_len);
        rex_buf_free(&response);
        rex_arena_reset(&arena);
        fixture_close(&fixture);
    }
}

static void test_resume_rejects_split_character(void)
{
    runtime_fixture fixture;
    exec_session *session;
    exec_stream *stream;
    rex_wire_ExecOpen open;
    rex_buf body;
    rex_u32 previous;
    rex_u32 id;

    fixture_open(&fixture);
    fixture.link.state = REVERSE_DONE;
    CHECK(rex_yamux_open_stream(fixture.link.mux, &previous, NULL) == REX_OK);
    CHECK(rex_yamux_open_stream(fixture.link.mux, &id, NULL) == REX_OK);
    rex_yamux_discard_output(fixture.link.mux);
    session = fixture_session(&fixture);
    session->state.attachment.stream_id = previous;
    session->state.attachment.sent_offset = 1U;
    stream = open_stream(&fixture.link, previous);
    CHECK(stream != NULL);
    stream->role = REVERSE_STREAM_EXEC;
    stream->session = session;
    append_output(session, "a\xe2\x82\xacz", 5U);
    stream = open_stream(&fixture.link, id);
    CHECK(stream != NULL);
    memset(&open, 0, sizeof(open));
    open.kind = REX_WIRE_EXEC_OPEN_KIND_RESUME;
    open.value.as_resume.daemon_session_id = str_of(session->id);
    open.value.as_resume.from_offset = 2U;
    rex_buf_init(&body);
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
    check_response(&fixture, id, REX_MSG_ERROR);
    CHECK(rex_yamux_has_stream(fixture.link.mux, previous));
    CHECK(find_stream(&fixture.link, previous)->session == session);
    CHECK(
        session->state.attachment.stream_id == previous
        && session->state.attachment.sent_offset == 1U
    );
    rex_buf_free(&body);
    fixture_close(&fixture);
}

static const test_case cases[] = {
    {"output.exec_continues_without_input", test_exec_continues_without_input},
    {"output.coalesced_source_failure", test_coalesced_source_failure},
    {"output.resume_eviction_while_blocked", test_resume_eviction_while_blocked},
    {"output.output_utf8_boundaries", test_output_utf8_boundaries},
    {"output.resume_rejects_split_character", test_resume_rejects_split_character}
};
const test_case_group runtime_output_cases = {cases, sizeof(cases) / sizeof(cases[0])};
