#include "../support/runtime_fixture.h"
#include "../../src/runtime/reverse_startup_internal.h"

static void test_reverse_ack_preserves_mux_input(void)
{
    runtime_fixture fixture;
    reverse_startup startup;
    startup_step step;
    rex_wire_ReverseRegistrationAck ack;
    rex_yamux_header ping = {REX_YAMUX_VERSION, REX_YAMUX_PING, REX_YAMUX_FLAG_SYN, 0U, 42U};
    rex_u8 header[REX_PROTOCOL_PREFACE_BYTES + 4U] = REX_PROTOCOL_MAGIC;
    rex_u8 frame[REX_YAMUX_HEADER_LEN];
    rex_buf reply;
    rex_size split = sizeof(header) + 1U;
    rex_bool got_input;
    rex_bool peer_closed;
    rex_yamux_event event;

    fixture_open(&fixture);
    reverse_link_teardown(&fixture.link);
    reverse_startup_init(&startup);
    do {
        CHECK(
            reverse_startup_step(&startup, &fixture.daemon, &fixture.link, &step, NULL) == REX_OK
        );
    } while (step.action == STARTUP_STEP_PROGRESS);
    CHECK(step.action == STARTUP_STEP_WAIT_READABLE);

    header[8] = (rex_u8)(REX_PROTOCOL_MAJOR & 0xFFU);
    header[9] = (rex_u8)(REX_PROTOCOL_MAJOR >> 8U);
    ack.accepted = REX_TRUE;
    ack.message = str_of("accepted");
    rex_buf_init(&reply);
    CHECK(rex_buf_append(&reply, header, sizeof(header), NULL) == REX_OK);
    CHECK(rex_wire_ReverseRegistrationAck_write(&reply, &ack, 0U, NULL) == REX_OK);
    rex_write_be32(reply.data + REX_PROTOCOL_PREFACE_BYTES, (rex_u32)(reply.len - sizeof(header)));
    rex_yamux_encode_header(frame, &ping);
    CHECK(rex_buf_append(&reply, frame, sizeof(frame), NULL) == REX_OK);

    runtime_test_net_feed(startup.net, reply.data, split);
    do {
        CHECK(
            reverse_startup_step(&startup, &fixture.daemon, &fixture.link, &step, NULL) == REX_OK
        );
    } while (step.action == STARTUP_STEP_PROGRESS);
    CHECK(step.action == STARTUP_STEP_WAIT_READABLE);

    /* The end of the ACK and the first yamux frame are readable together. */
    runtime_test_net_feed(startup.net, reply.data + split, reply.len - split);
    do {
        CHECK(
            reverse_startup_step(&startup, &fixture.daemon, &fixture.link, &step, NULL) == REX_OK
        );
    } while (step.action == STARTUP_STEP_PROGRESS);
    CHECK(step.action == STARTUP_STEP_READY);
    CHECK(reverse_transport_poll(&fixture.link, 0U, &got_input, &peer_closed, NULL) == REX_OK);
    CHECK(got_input && !peer_closed);
    CHECK(rex_yamux_next_event(fixture.link.mux, &event));
    CHECK(event.type == REX_YAMUX_EV_PING && event.ping_value == ping.length);
    rex_yamux_event_release(&event);

    rex_buf_free(&reply);
    reverse_startup_free(&startup);
    fixture_close(&fixture);
}

static void test_reply_expiry(void)
{
    runtime_fixture fixture;
    rex_u32 id;
    exec_stream *stream;
    rex_u64 deadline;
    rex_yamux_frame frame;
    rex_yamux_header header;

    fixture_open(&fixture);
    fixture.link.state = REVERSE_DONE;
    id = blocked_stream(&fixture);
    stream = open_stream(&fixture.link, id);
    CHECK(
        reverse_exec_send_control_reply(
            &fixture.daemon,
            &fixture.link,
            stream,
            REX_MSG_EXEC_RELEASED,
            NULL
        )
        == REX_OK
    );
    deadline = rex_time_ms(stream->deadline);
    CHECK(
        reverse_link_expire_timers(
            &fixture.daemon,
            &fixture.link,
            rex_time_from_ms(deadline - 1U),
            NULL
        )
        == REX_OK
    );
    CHECK(stream->role == REVERSE_STREAM_REPLY);
    CHECK(
        reverse_link_expire_timers(&fixture.daemon, &fixture.link, rex_time_from_ms(deadline), NULL)
        == REX_OK
    );
    CHECK(find_stream(&fixture.link, id) == NULL);
    CHECK(!rex_yamux_failed(fixture.link.mux));
    CHECK(rex_yamux_next_frame(fixture.link.mux, &frame));
    CHECK(
        rex_yamux_decode_header(frame.header, sizeof(frame.header), 128U, &header)
        == REX_YAMUX_HEADER_OK
    );
    CHECK(header.flags == REX_YAMUX_FLAG_RST);
    rex_yamux_frame_release(&frame);
    CHECK(!rex_yamux_next_frame(fixture.link.mux, &frame));
    fixture_close(&fixture);
}

static void test_credit_waits_for_network(void)
{
    runtime_fixture fixture;
    exec_session *session;
    rex_u32 id;

    fixture_open(&fixture);
    fixture.link.state = REVERSE_DONE;
    id = blocked_stream(&fixture);
    session = fixture_session(&fixture);
    session->state.attachment.stream_id = id;
    session->state.attachment.opened = 1;
    session->state.attachment.takeover = 1;
    session->state.attachment.replay_sent = 1;
    post_output(&fixture, session->token, "needs peer credit");
    run_until_wait(&fixture);
    CHECK(fixture.last_wait == REVERSE_STEP_WAIT_NETWORK);
    CHECK(session->state.attachment.sent_offset == 0U);
    CHECK(session_source(session).next_offset == strlen("needs peer credit"));
    fixture_close(&fixture);
}

static void test_transport_partial_progress(void)
{
    runtime_fixture fixture;
    rex_bool progress;
    rex_u32 id;
    rex_size accepted;
    rex_size charge;
    rex_yamux_header header;
    rex_u8 data[128];
    rex_u8 expected[sizeof(data) + REX_YAMUX_HEADER_LEN];

    fixture_open(&fixture);
    fixture.link.state = REVERSE_DONE;
    id = blocked_stream(&fixture);
    restore_window(&fixture, id);
    restore_window(&fixture, id);
    memset(data, 'x', sizeof(data));
    CHECK(
        rex_yamux_write_stream(fixture.link.mux, id, data, sizeof(data), &accepted, NULL) == REX_OK
    );
    CHECK(accepted == sizeof(data));
    charge = rex_yamux_output_bytes(fixture.link.mux);
    CHECK(charge == sizeof(expected));
    {
        rex_size copied;

        CHECK(
            rex_yamux_copy_output(fixture.link.mux, expected, sizeof(expected), &copied, NULL)
            == REX_OK
        );
        CHECK(copied == sizeof(expected));
    }
    CHECK(
        rex_yamux_decode_header(expected, sizeof(expected), sizeof(data), &header)
        == REX_YAMUX_HEADER_OK
    );
    CHECK(header.type == REX_YAMUX_DATA && header.stream_id == id);
    CHECK(header.length == sizeof(data));
    CHECK(memcmp(expected + REX_YAMUX_HEADER_LEN, data, sizeof(data)) == 0);
    CHECK(rex_yamux_output_bytes(fixture.link.mux) == charge);

    fixture.network->send_allowance = 2U;
    CHECK(reverse_link_pump(&fixture.daemon, &fixture.link, &progress, NULL) == REX_OK);
    CHECK(progress && fixture.network->output.len == 2U);
    CHECK(
        fixture.network->output.len == 2U && memcmp(fixture.network->output.data, expected, 2U) == 0
    );
    CHECK(rex_yamux_output_bytes(fixture.link.mux) == charge);
    CHECK(rex_yamux_write_stream(fixture.link.mux, id, data, 1U, &accepted, NULL) == REX_ERR_AGAIN);
    CHECK(accepted == 0U);
    CHECK(reverse_link_pump(&fixture.daemon, &fixture.link, &progress, NULL) == REX_OK);
    CHECK(!progress && fixture.network->output.len == 2U);
    run_until_wait(&fixture);
    CHECK(fixture.network->output.len == 2U);
    CHECK(rex_yamux_output_bytes(fixture.link.mux) == charge);

    /* Even the last unsent body byte still owns the entire frame charge. */
    fixture.network->send_allowance = sizeof(expected) - 3U;
    CHECK(reverse_link_pump(&fixture.daemon, &fixture.link, &progress, NULL) == REX_OK);
    CHECK(progress && fixture.network->output.len == sizeof(expected) - 1U);
    CHECK(rex_yamux_output_bytes(fixture.link.mux) == charge);
    CHECK(rex_yamux_write_stream(fixture.link.mux, id, data, 1U, &accepted, NULL) == REX_ERR_AGAIN);
    fixture.network->send_allowance = 1U;
    CHECK(reverse_link_pump(&fixture.daemon, &fixture.link, &progress, NULL) == REX_OK);
    CHECK(progress && reverse_transport_pending(&fixture.link) == 0U);
    CHECK(rex_yamux_output_bytes(fixture.link.mux) == 0U);
    CHECK(fixture.network->output.len == sizeof(expected));
    CHECK(memcmp(fixture.network->output.data, expected, sizeof(expected)) == 0);
    CHECK(reverse_link_pump(&fixture.daemon, &fixture.link, &progress, NULL) == REX_OK);
    CHECK(!progress && fixture.network->output.len == sizeof(expected));
    CHECK(rex_yamux_write_stream(fixture.link.mux, id, data, 1U, &accepted, NULL) == REX_OK);
    CHECK(accepted == 1U);
    fixture_close(&fixture);
}

static void test_window_event_requests_next_turn(void)
{
    runtime_fixture fixture;
    rex_u32 id;
    rex_bool progress;
    rex_bool lost;

    fixture_open(&fixture);
    fixture.link.state = REVERSE_DONE;
    id = blocked_stream(&fixture);
    reverse_direct_process_link(&fixture.daemon, &fixture.link, &progress, &lost);
    CHECK(!progress && !lost);
    restore_window(&fixture, id);
    /* No socket input: the already queued writable event is the only work. */
    reverse_direct_process_link(&fixture.daemon, &fixture.link, &progress, &lost);
    CHECK(progress && !lost && fixture.network->output.len == 0U);
    reverse_direct_process_link(&fixture.daemon, &fixture.link, &progress, &lost);
    CHECK(!progress && !lost);
    fixture_close(&fixture);
}

static void test_transport_releases_reply_capacity(void)
{
    runtime_fixture fixture;
    rex_u32 id;
    rex_u32 filler;
    rex_size accepted;
    rex_size charge;
    rex_u8 data[128];
    exec_stream *stream;
    rex_buf response;
    rex_message_kind kind;
    rex_view body;
    rex_size consumed;
    rex_bool progress;
    unsigned processed;

    fixture_open(&fixture);
    fixture.link.state = REVERSE_DONE;
    filler = blocked_stream(&fixture);
    restore_window(&fixture, filler);
    CHECK(
        reverse_link_process_yamux_events(&fixture.daemon, &fixture.link, &processed, NULL)
        == REX_OK
    );
    CHECK(rex_yamux_open_stream(fixture.link.mux, &id, NULL) == REX_OK);
    rex_yamux_discard_output(fixture.link.mux);
    memset(data, 'x', sizeof(data));
    CHECK(
        rex_yamux_write_stream(fixture.link.mux, filler, data, sizeof(data), &accepted, NULL)
        == REX_OK
    );
    charge = rex_yamux_output_bytes(fixture.link.mux);
    CHECK(charge == sizeof(data) + REX_YAMUX_HEADER_LEN);
    stream = open_stream(&fixture.link, id);
    CHECK(stream != NULL);
    CHECK(
        reverse_exec_send_control_reply(
            &fixture.daemon,
            &fixture.link,
            stream,
            REX_MSG_EXEC_RELEASED,
            NULL
        )
        == REX_OK
    );
    CHECK(stream->role == REVERSE_STREAM_REPLY);

    fixture.network->send_allowance = 0U;
    run_until_wait(&fixture);
    CHECK(find_stream(&fixture.link, id) == stream);
    CHECK(stream->role == REVERSE_STREAM_REPLY);
    CHECK(fixture.network->output.len == 0U && reverse_transport_pending(&fixture.link) == charge);
    CHECK(rex_yamux_output_bytes(fixture.link.mux) == charge);
    fixture.network->send_allowance = charge - 1U;
    CHECK(reverse_link_pump(&fixture.daemon, &fixture.link, &progress, NULL) == REX_OK);
    CHECK(progress && fixture.network->output.len == charge - 1U);
    CHECK(reverse_link_flush_replies(&fixture.link, NULL) == REX_OK);
    CHECK(find_stream(&fixture.link, id) == stream);
    CHECK(stream->role == REVERSE_STREAM_REPLY);
    CHECK(rex_yamux_output_bytes(fixture.link.mux) == charge);

    fixture.network->send_allowance = 1U;
    CHECK(reverse_link_pump(&fixture.daemon, &fixture.link, &progress, NULL) == REX_OK);
    CHECK(progress && fixture.network->output.len == charge);
    CHECK(rex_yamux_output_bytes(fixture.link.mux) == 0U);
    CHECK(reverse_link_flush_replies(&fixture.link, NULL) == REX_OK);
    CHECK(find_stream(&fixture.link, id) == NULL);
    fixture.network->send_allowance = REX_SIZE_MAX;
    CHECK(reverse_link_pump(&fixture.daemon, &fixture.link, &progress, NULL) == REX_OK);
    CHECK(progress && reverse_transport_pending(&fixture.link) == 0U);
    rex_buf_init(&response);
    captured_stream(&fixture, id, &response);
    CHECK(
        rex_envelope_decode(view_of(response.data, response.len), &kind, &body, &consumed, NULL)
        == REX_ENVELOPE_OK
    );
    CHECK(kind == REX_MSG_EXEC_RELEASED && consumed == response.len);
    rex_buf_free(&response);
    fixture_close(&fixture);
}

static const test_case cases[] = {
    {"transport.reverse_ack_preserves_mux_input", test_reverse_ack_preserves_mux_input},
    {"transport.reply_expiry", test_reply_expiry},
    {"transport.credit_waits_for_network", test_credit_waits_for_network},
    {"transport.transport_partial_progress", test_transport_partial_progress},
    {"transport.window_event_requests_next_turn", test_window_event_requests_next_turn},
    {"transport.transport_releases_reply_capacity", test_transport_releases_reply_capacity}
};
const test_case_group runtime_transport_cases = {cases, sizeof(cases) / sizeof(cases[0])};
