/* Exercise event-loop transitions with the fake runtime, without exposing
   production-only test entry points or depending on worker scheduling. */
#define _XOPEN_SOURCE 600
#include "rex/rex_runtime.h"
#include "rex/rex_time_raw.h"
#include "rex/rex_net.h"
#include "rex/rex_yamux.h"

static unsigned kill_calls;
static unsigned retired_calls;
static unsigned interrupt_calls;
static void count_kill(rex_proc *proc);
static void count_retired(rex_proc *proc);
static void count_interrupt(rex_proc *proc);
static rex_result spawn_override_result;
static rex_result test_spawn(
    rex_spawner *,
    rex_block_pool *,
    const rex_spawn_req *,
    rex_u64,
    rex_proc **,
    rex_error *
);
static rex_result capture_send(rex_net *, const void *, rex_size, rex_size *, rex_error *);
static rex_result quiet_recv(rex_net *, void *, rex_size, rex_size *, rex_u32, rex_error *);
static rex_result test_wait_writable(rex_net *, rex_u32, rex_error *);
static void test_net_close(rex_net *);
static rex_result observe_wait(rex_loop *, rex_event *, rex_u32, rex_bool *);
static rex_yamux *test_yamux_create(rex_yamux_mode, const rex_yamux_config *, rex_error *);
#define rex_proc_kill count_kill
#define rex_proc_release_retired count_retired
#define rex_proc_interrupt count_interrupt
#define rex_net_send_partial capture_send
#define rex_net_recv quiet_recv
#define rex_net_wait_writable test_wait_writable
#define rex_net_close test_net_close
#define rex_loop_wait_event observe_wait
#define rex_spawn test_spawn
#define rex_yamux_create test_yamux_create
/* Keep runtime units in this test TU so compile-time hooks cover the real call
   sites; the daemon links the same sources as separate production objects. */
#include "../src/runtime/reverse.c"
#include "../src/runtime/reverse_exec_internal.h"
#include "../src/runtime/reverse_link_internal.h"
#include "../src/runtime/reverse_transfer_internal.h"
#include "../src/runtime/reverse_transport_internal.h"
#include "../src/runtime/reverse_link.c"
#include "../src/runtime/reverse_transport.c"
#include "../src/runtime/reverse_exec.c"
#undef rex_proc_kill
#undef rex_proc_release_retired
#undef rex_proc_interrupt
#undef rex_net_send_partial
#undef rex_net_recv
#undef rex_net_wait_writable
#undef rex_net_close
#undef rex_loop_wait_event
#undef rex_spawn
#undef rex_yamux_create

static int fail_next_yamux_create;
static rex_net *last_closed_net;
static unsigned net_close_calls;

static rex_yamux *
test_yamux_create(rex_yamux_mode mode, const rex_yamux_config *config, rex_error *err)
{
    if (fail_next_yamux_create) {
        fail_next_yamux_create = 0;
        rex_error_set(err, REX_ERR_NOMEM, "injected yamux allocation failure");
        return NULL;
    }
    return rex_yamux_create(mode, config, err);
}

static void test_net_close(rex_net *net)
{
    last_closed_net = net;
    ++net_close_calls;
}

static rex_result test_spawn(
    rex_spawner *spawner,
    rex_block_pool *blocks,
    const rex_spawn_req *request,
    rex_u64 token,
    rex_proc **out,
    rex_error *err
)
{
    if (spawn_override_result != REX_OK) {
        if (out != NULL)
            *out = NULL;
        rex_error_set(
            err,
            spawn_override_result,
            spawn_override_result == REX_ERR_TIMEOUT ? "injected spawn timeout"
                                                     : "injected spawn failure"
        );
        return spawn_override_result;
    }
    return rex_spawn(spawner, blocks, request, token, out, err);
}

static rex_result feed_yamux(rex_yamux *connection, const rex_u8 *data, rex_size len)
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

static void count_kill(rex_proc *proc)
{
    ++kill_calls;
    rex_proc_kill(proc);
}

static void count_retired(rex_proc *proc)
{
    ++retired_calls;
    rex_proc_release_retired(proc);
}

static void count_interrupt(rex_proc *proc)
{
    ++interrupt_calls;
    rex_proc_interrupt(proc);
}

#define CHECK(condition) \
    do { \
        if (!(condition)) { \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition); \
            exit(1); \
        } \
    } while (0)

typedef struct {
    rex_core core;
    daemon_state daemon;
    link_state link;
} runtime_fixture;

static rex_buf captured;
static rex_size send_allowance;
static rex_size send_chunk;
static unsigned send_calls;
static unsigned recv_calls;
static rex_bool recv_eof;
static runtime_fixture *wait_fixture;
static unsigned wait_calls;
static unsigned net_wait_calls;
static unsigned writable_calls;

static rex_result
capture_send(rex_net *net, const void *data, rex_size len, rex_size *sent, rex_error *err)
{
    REX_UNUSED(net);
    ++send_calls;
    *sent = 0U;
    if (send_allowance == 0U)
        return REX_ERR_AGAIN;
    if (len > send_allowance)
        len = send_allowance;
    if (len > send_chunk)
        len = send_chunk;
    CHECK(rex_buf_append(&captured, data, len, err) == REX_OK);
    send_allowance -= len;
    *sent = len;
    return REX_OK;
}

static rex_result quiet_recv(
    rex_net *net,
    void *data,
    rex_size capacity,
    rex_size *got,
    rex_u32 timeout_ms,
    rex_error *err
)
{
    REX_UNUSED(net);
    REX_UNUSED(data);
    REX_UNUSED(capacity);
    REX_UNUSED(err);
    if (timeout_ms != 0U && wait_fixture != NULL) {
        ++net_wait_calls;
        ++wait_calls;
        rex_stop_request();
    }
    /* Bound failures too: a regression must fail instead of spinning. */
    CHECK(++recv_calls < 128U);
    *got = 0U;
    return recv_eof ? REX_OK : REX_ERR_TIMEOUT;
}

static rex_result test_wait_writable(rex_net *net, rex_u32 timeout_ms, rex_error *err)
{
    REX_UNUSED(net);
    REX_UNUSED(timeout_ms);
    ++writable_calls;
    rex_error_set(err, REX_ERR_TIMEOUT, "socket send timed out");
    return REX_ERR_TIMEOUT;
}

static rex_result
observe_wait(rex_loop *loop, rex_event *event, rex_u32 timeout_ms, rex_bool *has_event)
{
    if (wait_fixture != NULL) {
        ++wait_calls;
        rex_stop_request();
        *has_event = REX_FALSE;
        return REX_OK;
    }
    return rex_loop_wait_event(loop, event, timeout_ms, has_event);
}

static void fixture_open(runtime_fixture *fixture)
{
    rex_config config;
    rex_loop *loop = NULL;
    rex_spawner *spawner = NULL;

    memset(fixture, 0, sizeof(*fixture));
    spawn_override_result = REX_OK;
    fail_next_yamux_create = 0;
    rex_buf_init(&captured);
    send_allowance = REX_SIZE_MAX;
    send_chunk = 16384U;
    send_calls = recv_calls = wait_calls = net_wait_calls = writable_calls = 0U;
    kill_calls = retired_calls = interrupt_calls = 0U;
    recv_eof = REX_FALSE;
    last_closed_net = NULL;
    net_close_calls = 0U;
    wait_fixture = NULL;
    rex_stop_reset();
    rex_config_defaults(&config);
    config.replay_window_bytes = 4096U;
    config.max_open_sessions = 4U;
    CHECK(rex_loop_open(&loop, NULL) == REX_OK);
    CHECK(rex_spawner_open(&spawner, NULL) == REX_OK);
    rex_log_set_level(REX_LOG_OFF);
    CHECK(rex_core_init(&fixture->core, loop, spawner, &config, NULL) == REX_OK);
    fixture->daemon.core = &fixture->core;
    fixture->daemon.exec.max_open_sessions = config.max_open_sessions;
    fixture->daemon.links.active = &fixture->link;
    reverse_link_init(&fixture->link);
    fixture->link.mux = rex_yamux_create(REX_YAMUX_MODE_CLIENT, NULL, NULL);
    CHECK(fixture->link.mux != NULL);
}

static void fixture_close(runtime_fixture *fixture)
{
    rex_loop *loop = fixture->core.loop;
    rex_spawner *spawner = fixture->core.spawner;

    while (fixture->daemon.exec.sessions != NULL)
        remove_session(&fixture->daemon, fixture->daemon.exec.sessions, EXEC_DISPOSE_RETIRED);
    reverse_link_teardown(&fixture->link);
    free(fixture->daemon.exec.output_buffer);
    rex_core_shutdown(&fixture->core);
    rex_spawner_close(spawner);
    rex_loop_close(loop);
    rex_buf_free(&captured);
    wait_fixture = NULL;
    rex_stop_reset();
}

static exec_session *fixture_session(runtime_fixture *fixture)
{
    exec_session *session = create_session(&fixture->daemon, 0U, NULL);

    CHECK(session != NULL);
    return session;
}

typedef enum {
    TEST_CAPTURE_EOF,
    TEST_PROCESS_EXIT,
    TEST_CAPTURE_ERROR
} test_source_change;

static void post_event(runtime_fixture *fixture, rex_u64 token, test_source_change change, int code)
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

static void append_output(exec_session *session, const void *data, rex_size len)
{
    rex_size written;
    rex_result result = rex_source_write(session->source, data, len, &written);

    CHECK(result == REX_ERR_CLOSED || (result == REX_OK && written == len));
}

static void post_output(runtime_fixture *fixture, rex_u64 token, const char *data)
{
    exec_session *session = find_session_by_token(&fixture->daemon.exec, token);

    if (session != NULL)
        append_output(session, data, strlen(data));
    CHECK(reverse_exec_process_port_events(&fixture->daemon, NULL) == REX_OK);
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

static rex_u32 issue_release(runtime_fixture *fixture, exec_session *session, int abandon)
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

static void check_response(runtime_fixture *fixture, rex_u32 id, rex_message_kind expected)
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
                CHECK(str_equal(error.code, "bad_request"));
                rex_arena_reset(&arena);
            }
            ++found;
        }
        rex_yamux_frame_release(&frame);
    }
    CHECK(found == 1);
    CHECK(finishes == (expected == REX_MSG_ACTIVATED ? 0U : 1U));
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
            if (!str_equal(error.kind, kind) || !str_equal(error.code, code))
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
            CHECK(str_equal(error.kind, kind));
            CHECK(str_equal(error.code, code));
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
        spawn_override_result = injected;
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
        spawn_override_result = REX_OK;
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
        session->proc = (rex_proc *)1;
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
    spawn_override_result = REX_OK;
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
    rex_transfer *transfer;
    rex_wire_ExportOpen open;
    rex_yamux_header header;
    rex_u8 wire[REX_YAMUX_HEADER_LEN];
    rex_u32 id;
    exec_stream *stream;
    rex_bool progress;
    unsigned processed;
    unsigned mode;
    rex_buf body;
    rex_u64 envelope_limit;

    for (mode = 0U; mode < 4U; ++mode) {
        fixture_open(&fixture);
        fixture.link.state = REVERSE_DONE;
        envelope_limit = fixture.core.config.max_envelope_bytes;
        CHECK(rex_yamux_open_stream(fixture.link.mux, &id, NULL) == REX_OK);
        stream = open_stream(&fixture.link, id);
        CHECK(stream != NULL);
        memset(&io, 0, sizeof(io));
        io.ctx = &fixture.link;
        io.send = mode == 0U ? fail_transfer_send : reverse_transfer_send_link;
        io.window = reverse_transfer_window_link;
        memset(&limits, 0, sizeof(limits));
        limits.max_path_bytes = 512U;
        limits.max_entries = 64U;
        memset(&open, 0, sizeof(open));
        open.symlink_mode = REX_WIRE_TRANSFER_SYMLINK_MODE_PRESERVE;
        open.compression = REX_WIRE_TRANSFER_COMPRESSION_NONE;
        /* No paths rejects preparation; an impossible frame limit makes that
           rejection unsendable. Exercise both the open and timer owners. */
        if (mode >= 2U)
            limits.max_envelope_bytes = 1U;
        if (mode == 3U) {
            fixture.core.config.max_envelope_bytes = limits.max_envelope_bytes;
            rex_buf_init(&body);
            CHECK(rex_wire_ExportOpen_write(&body, &open, 0U, NULL) == REX_OK);
            CHECK(
                reverse_transfer_open(
                    &fixture.daemon,
                    &fixture.link,
                    id,
                    view_of(body.data, body.len),
                    0,
                    NULL
                )
                == REX_OK
            );
            rex_buf_free(&body);
        } else {
            CHECK(
                rex_transfer_export_open(
                    &transfer,
                    &io,
                    id,
                    0U,
                    "daemon",
                    "instance",
                    &open,
                    &limits,
                    NULL
                )
                == (mode == 2U ? REX_ERR_INVALID : REX_OK)
            );
            stream->role = REVERSE_STREAM_TRANSFER;
            fixture.link.transfer.slots[0].transfer = transfer;
            fixture.link.transfer.slots[0].stream_id = id;
            fixture.link.transfer.count = 1U;
        }
        if (mode == 1U) {
            memset(&header, 0, sizeof(header));
            header.type = REX_YAMUX_DATA;
            header.flags = REX_YAMUX_FLAG_RST;
            header.stream_id = id;
            rex_yamux_encode_header(wire, &header);
            CHECK(feed_yamux(fixture.link.mux, wire, sizeof(wire)) == REX_OK);
            CHECK(!rex_yamux_has_stream(fixture.link.mux, id));
        }
        progress = REX_FALSE;
        if (mode == 2U)
            CHECK(reverse_transfer_expire(&fixture.link, rex_time_now(), NULL) == REX_OK);
        else
            CHECK(
                reverse_transfer_flush(&fixture.daemon, &fixture.link, &progress, NULL) == REX_OK
            );
        if (mode < 2U)
            CHECK(progress);
        CHECK(fixture.link.transfer.count == 0U);
        CHECK(fixture.link.transfer.slots[0].transfer == NULL);
        CHECK(find_stream(&fixture.link, id) == NULL);
        CHECK(!rex_yamux_has_stream(fixture.link.mux, id));
        fixture.core.config.max_envelope_bytes = envelope_limit;
        /* Dispatch the delayed RESET after cleanup; it must be harmless. */
        CHECK(
            reverse_link_process_yamux_events(&fixture.daemon, &fixture.link, &processed, NULL)
            == REX_OK
        );
        CHECK(!rex_yamux_failed(fixture.link.mux));
        CHECK(!rex_yamux_closed(fixture.link.mux));
        CHECK(rex_yamux_open_stream(fixture.link.mux, &id, NULL) == REX_OK);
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
        check_response(&fixture, id, REX_MSG_EXEC_RELEASED);
        fixture_close(&fixture);
    }
}

static rex_u32 blocked_stream(runtime_fixture *fixture)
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

static void restore_window(runtime_fixture *fixture, rex_u32 id)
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
    session->proc = (rex_proc *)(void *)&fixture;
    token = session->token;
    kill_calls = retired_calls = 0U;
    first = issue_release(&fixture, session, 1);
    deadline = rex_time_ms(session->state.retire.deadline);
    second = issue_release(&fixture, session, 1);
    CHECK(kill_calls == 1U && retired_calls == 0U);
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
    CHECK(reverse_exec_state_is_retiring(&session->state) && retired_calls == 0U);
    CHECK(rex_yamux_output_bytes(fixture.link.mux) == 0U);
    post_event(&fixture, token, TEST_PROCESS_EXIT, 0);
    CHECK(fixture.daemon.exec.sessions == NULL);
    CHECK(kill_calls == 1U && retired_calls == 1U);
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
    CHECK(kill_calls == 1U && retired_calls == 1U);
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
    session->proc = (rex_proc *)(void *)&fixture;
    kill_calls = retired_calls = 0U;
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
    CHECK(kill_calls == 1U && retired_calls == 0U);
    CHECK(expire_retires(&fixture.daemon, session->state.retire.deadline, NULL) == REX_OK);
    CHECK(fixture.daemon.exec.sessions == NULL);
    CHECK(kill_calls == 1U && retired_calls == 1U);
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
    session->proc = (rex_proc *)(void *)&fixture;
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
    session->proc = (rex_proc *)(void *)&fixture;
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
    session->proc = (rex_proc *)(void *)&fixture;
    token = session->token;
    CHECK(rex_yamux_open_stream(fixture.link.mux, &source_id, NULL) == REX_OK);
    source = open_stream(&fixture.link, source_id);
    CHECK(source != NULL);
    source->role = REVERSE_STREAM_EXEC;
    source->session = session;
    session->state.attachment.stream_id = source_id;
    session->state.attachment.takeover = 1;
    kill_calls = retired_calls = 0U;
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
    CHECK(kill_calls == 1U && retired_calls == 0U);
    post_event(&fixture, token, TEST_PROCESS_EXIT, 0);
    CHECK(fixture.daemon.exec.sessions == NULL);
    CHECK(kill_calls == 1U && retired_calls == 1U);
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
        session->proc = (rex_proc *)(void *)&fixture;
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
        kill_calls = retired_calls = 0U;
        CHECK(process_stream_input(&fixture.daemon, &fixture.link, stream, NULL) == REX_OK);
        CHECK(stream->role == REVERSE_STREAM_REPLY);
        CHECK(kill_calls == (releasing ? 0U : 1U));
        CHECK(retired_calls == releasing);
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
        CHECK(handle_stream_event(&fixture.daemon, &fixture.link, &event, NULL) == REX_OK);
        CHECK(stream->input.len == pending_len);
        for (index = 0U; index < 4U; ++index) {
            CHECK(reverse_link_flush_replies(&fixture.link, NULL) == REX_OK);
            CHECK(process_stream_input(&fixture.daemon, &fixture.link, stream, NULL) == REX_OK);
            CHECK(stream->role == REVERSE_STREAM_REPLY);
        }
        restore_window(&fixture, id);
        CHECK(reverse_link_flush_replies(&fixture.link, NULL) == REX_OK);
        CHECK(find_stream(&fixture.link, id) == NULL);
        CHECK(kill_calls == (releasing ? 0U : 1U));
        CHECK(retired_calls == releasing);
        check_response(&fixture, id, releasing ? REX_MSG_EXEC_RELEASED : REX_MSG_EXEC_STOPPED);
        CHECK(!rex_yamux_failed(fixture.link.mux));
        fixture_close(&fixture);
    }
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
    session->proc = (rex_proc *)(void *)&fixture;
    stream->role = REVERSE_STREAM_INPUT;
    stream->session = session;
    stream->content_bytes = stream->received = 2U;
    stream->interrupt_len = 2U;
    memcpy(stream->interrupt_data, "^C", 2U);
    interrupt_calls = 0U;
    CHECK(
        reverse_exec_process_stream_closed(&fixture.daemon, &fixture.link, stream, NULL) == REX_OK
    );
    CHECK(stream->role == REVERSE_STREAM_REPLY);
    CHECK(interrupt_calls == 1U);
    for (index = 0U; index < 4U; ++index) {
        CHECK(
            reverse_exec_process_stream_closed(&fixture.daemon, &fixture.link, stream, NULL)
            == REX_OK
        );
        CHECK(reverse_link_flush_replies(&fixture.link, NULL) == REX_OK);
    }
    CHECK(interrupt_calls == 1U);
    restore_window(&fixture, id);
    CHECK(reverse_link_flush_replies(&fixture.link, NULL) == REX_OK);
    CHECK(find_stream(&fixture.link, id) == NULL);
    CHECK(interrupt_calls == 1U);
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

static void candidate_open(runtime_fixture *fixture, link_state *candidate);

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
    strcpy(candidate.observed_connection, active_connection_id(&fixture.daemon));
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
    strcpy(candidate.observed_connection, active_connection_id(&fixture.daemon));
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

static void run_until_wait(runtime_fixture *fixture)
{
    wait_fixture = fixture;
    CHECK(run_link_loop(&fixture->daemon, &fixture->link, NULL) == REX_OK);
    CHECK(wait_calls == 1U);
    wait_fixture = NULL;
    rex_stop_reset();
}

static void captured_stream(rex_u32 id, rex_buf *data)
{
    rex_size offset = 0U;

    while (offset < captured.len) {
        rex_yamux_header header;

        CHECK(
            rex_yamux_decode_header(
                captured.data + offset,
                captured.len - offset,
                REX_YAMUX_MAX_FRAME_DATA,
                &header
            )
            == REX_YAMUX_HEADER_OK
        );
        offset += REX_YAMUX_HEADER_LEN;
        if (header.type == REX_YAMUX_DATA) {
            CHECK(header.length <= captured.len - offset);
            if (header.stream_id == id)
                CHECK(rex_buf_append(data, captured.data + offset, header.length, NULL) == REX_OK);
            offset += header.length;
        }
    }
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
    CHECK(net_wait_calls == 1U);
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

    send_allowance = 2U;
    CHECK(pump_transport(&fixture.daemon, &fixture.link, &progress, NULL) == REX_OK);
    CHECK(progress && captured.len == 2U);
    CHECK(captured.len == 2U && memcmp(captured.data, expected, 2U) == 0);
    CHECK(rex_yamux_output_bytes(fixture.link.mux) == charge);
    CHECK(rex_yamux_write_stream(fixture.link.mux, id, data, 1U, &accepted, NULL) == REX_ERR_AGAIN);
    CHECK(accepted == 0U);
    CHECK(pump_transport(&fixture.daemon, &fixture.link, &progress, NULL) == REX_OK);
    CHECK(!progress && captured.len == 2U);
    run_until_wait(&fixture);
    CHECK(captured.len == 2U);
    CHECK(rex_yamux_output_bytes(fixture.link.mux) == charge);

    /* Even the last unsent body byte still owns the entire frame charge. */
    send_allowance = sizeof(expected) - 3U;
    CHECK(pump_transport(&fixture.daemon, &fixture.link, &progress, NULL) == REX_OK);
    CHECK(progress && captured.len == sizeof(expected) - 1U);
    CHECK(rex_yamux_output_bytes(fixture.link.mux) == charge);
    CHECK(rex_yamux_write_stream(fixture.link.mux, id, data, 1U, &accepted, NULL) == REX_ERR_AGAIN);
    send_allowance = 1U;
    CHECK(pump_transport(&fixture.daemon, &fixture.link, &progress, NULL) == REX_OK);
    CHECK(progress && reverse_transport_pending(&fixture.link) == 0U);
    CHECK(rex_yamux_output_bytes(fixture.link.mux) == 0U);
    CHECK(captured.len == sizeof(expected));
    CHECK(memcmp(captured.data, expected, sizeof(expected)) == 0);
    CHECK(pump_transport(&fixture.daemon, &fixture.link, &progress, NULL) == REX_OK);
    CHECK(!progress && captured.len == sizeof(expected));
    CHECK(rex_yamux_write_stream(fixture.link.mux, id, data, 1U, &accepted, NULL) == REX_OK);
    CHECK(accepted == 1U);
    fixture_close(&fixture);
}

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
        fixture.daemon.exec.output_buffer = (char *)malloc(REVERSE_OUTPUT_QUANTUM);
        CHECK(fixture.daemon.exec.output_buffer != NULL);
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
            direct_process_link(&fixture.daemon, &fixture.link, &progress, &lost);
            CHECK(progress && !lost);
            CHECK(reverse_exec_flush_sessions(&fixture.daemon, &progress, NULL) == REX_OK);
            CHECK(progress);
            direct_process_link(&fixture.daemon, &fixture.link, &progress, &lost);
            CHECK(progress && !lost);
            direct_process_link(&fixture.daemon, &fixture.link, &progress, &lost);
            CHECK(!progress && !lost);
        } else {
            run_until_wait(&fixture);
        }
        CHECK(session->state.attachment.sent_offset == session_source(session).next_offset);
        CHECK(captured.len > 2U * REVERSE_OUTPUT_QUANTUM);
        CHECK(reverse_transport_pending(&fixture.link) == 0U);
        fixture_close(&fixture);
    }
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
    direct_process_link(&fixture.daemon, &fixture.link, &progress, &lost);
    CHECK(!progress && !lost);
    restore_window(&fixture, id);
    /* No socket input: the already queued writable event is the only work. */
    direct_process_link(&fixture.daemon, &fixture.link, &progress, &lost);
    CHECK(progress && !lost && captured.len == 0U);
    direct_process_link(&fixture.daemon, &fixture.link, &progress, &lost);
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

    send_allowance = 0U;
    run_until_wait(&fixture);
    CHECK(find_stream(&fixture.link, id) == stream);
    CHECK(stream->role == REVERSE_STREAM_REPLY);
    CHECK(captured.len == 0U && reverse_transport_pending(&fixture.link) == charge);
    CHECK(rex_yamux_output_bytes(fixture.link.mux) == charge);
    send_allowance = charge - 1U;
    CHECK(pump_transport(&fixture.daemon, &fixture.link, &progress, NULL) == REX_OK);
    CHECK(progress && captured.len == charge - 1U);
    CHECK(reverse_link_flush_replies(&fixture.link, NULL) == REX_OK);
    CHECK(find_stream(&fixture.link, id) == stream);
    CHECK(stream->role == REVERSE_STREAM_REPLY);
    CHECK(rex_yamux_output_bytes(fixture.link.mux) == charge);

    send_allowance = 1U;
    CHECK(pump_transport(&fixture.daemon, &fixture.link, &progress, NULL) == REX_OK);
    CHECK(progress && captured.len == charge);
    CHECK(rex_yamux_output_bytes(fixture.link.mux) == 0U);
    CHECK(reverse_link_flush_replies(&fixture.link, NULL) == REX_OK);
    CHECK(find_stream(&fixture.link, id) == NULL);
    send_allowance = REX_SIZE_MAX;
    CHECK(pump_transport(&fixture.daemon, &fixture.link, &progress, NULL) == REX_OK);
    CHECK(progress && reverse_transport_pending(&fixture.link) == 0U);
    rex_buf_init(&response);
    captured_stream(id, &response);
    CHECK(
        rex_envelope_decode(view_of(response.data, response.len), &kind, &body, &consumed, NULL)
        == REX_ENVELOPE_OK
    );
    CHECK(kind == REX_MSG_EXEC_RELEASED && consumed == response.len);
    rex_buf_free(&response);
    fixture_close(&fixture);
}

static FILE *progress_file(char *path, rex_size capacity)
{
    const char *temp_dir = getenv("TMP");
    int fd;
    FILE *file;

    if (temp_dir == NULL || temp_dir[0] == '\0')
        temp_dir = "/tmp";
    CHECK(strlen(temp_dir) + sizeof("/runtime-progress-XXXXXX") <= capacity);
    snprintf(path, capacity, "%s/runtime-progress-XXXXXX", temp_dir);
    fd = mkstemp(path);
    CHECK(fd >= 0);
    file = fdopen(fd, "wb");
    CHECK(file != NULL);
    return file;
}

static exec_stream *progress_transfer_stream(runtime_fixture *fixture)
{
    rex_yamux_config config;
    rex_u32 id;
    exec_stream *stream;

    fixture->link.state = REVERSE_DONE;
    rex_yamux_destroy(fixture->link.mux);
    rex_yamux_default_config(&config);
    config.initial_window = 4U * 1024U * 1024U;
    fixture->link.mux = rex_yamux_create(REX_YAMUX_MODE_CLIENT, &config, NULL);
    CHECK(fixture->link.mux != NULL);
    CHECK(rex_yamux_open_stream(fixture->link.mux, &id, NULL) == REX_OK);
    rex_yamux_discard_output(fixture->link.mux);
    stream = open_stream(&fixture->link, id);
    CHECK(stream != NULL);
    return stream;
}

static void test_export_continues_without_input(void)
{
    runtime_fixture fixture;
    exec_stream *stream;
    rex_wire_ExportOpen open;
    rex_wire_TransferAccept accept;
    rex_str source;
    rex_str name;
    rex_buf body;
    rex_buf output;
    rex_bool progress;
    rex_u32 id;
    rex_size bytes = 0U;
    char path[1024];
    rex_u8 data[16384];
    unsigned index;
    FILE *file = progress_file(path, sizeof(path));

    memset(data, 'x', sizeof(data));
    for (index = 0U; index < 64U; ++index)
        CHECK(fwrite(data, 1U, sizeof(data), file) == sizeof(data));
    CHECK(fclose(file) == 0);
    fixture_open(&fixture);
    stream = progress_transfer_stream(&fixture);
    id = stream->id;
    memset(&open, 0, sizeof(open));
    source = str_of(path);
    open.transfer_id = str_of("runtime-progress");
    open.sources.items = &source;
    open.sources.count = 1U;
    open.symlink_mode = REX_WIRE_TRANSFER_SYMLINK_MODE_PRESERVE;
    open.compression = REX_WIRE_TRANSFER_COMPRESSION_NONE;
    rex_buf_init(&body);
    CHECK(rex_wire_ExportOpen_write(&body, &open, 0U, NULL) == REX_OK);
    CHECK(
        reverse_transfer_open(
            &fixture.daemon,
            &fixture.link,
            stream->id,
            view_of(body.data, body.len),
            0,
            NULL
        )
        == REX_OK
    );
    CHECK(
        reverse_transfer_find(&fixture.link, stream->id) != NULL
        && !rex_transfer_failed(reverse_transfer_find(&fixture.link, stream->id))
    );
    CHECK(reverse_transfer_flush(&fixture.daemon, &fixture.link, &progress, NULL) == REX_OK);
    rex_yamux_discard_output(fixture.link.mux);
    rex_buf_clear(&body);
    memset(&accept, 0, sizeof(accept));
    name = str_of(strrchr(path, '/') + 1);
    accept.destination_mode = REX_WIRE_TRANSFER_MODE_EXACT;
    accept.resolved_destination = str_of("/probe");
    accept.root_plan.items = &name;
    accept.root_plan.count = 1U;
    accept.compression = REX_WIRE_TRANSFER_COMPRESSION_NONE;
    CHECK(rex_wire_TransferAccept_write(&body, &accept, 0U, NULL) == REX_OK);
    CHECK(
        rex_envelope_encode(
            &stream->input,
            REX_MSG_TRANSFER_ACCEPT,
            view_of(body.data, body.len),
            NULL
        )
        == REX_OK
    );
    CHECK(process_stream_input(&fixture.daemon, &fixture.link, stream, NULL) == REX_OK);
    run_until_wait(&fixture);
    CHECK(fixture.link.transfer.count == 0U);
    rex_buf_init(&output);
    captured_stream(id, &output);
    while (output.len != 0U) {
        rex_message_kind kind;
        rex_view payload;
        rex_size consumed;

        CHECK(
            rex_envelope_decode(view_of(output.data, output.len), &kind, &payload, &consumed, NULL)
            == REX_ENVELOPE_OK
        );
        CHECK(kind != REX_MSG_ERROR);
        if (kind == REX_MSG_RAW_DATA) {
            for (index = 0U; index < payload.len; ++index)
                CHECK(payload.data[index] == 'x');
            bytes += payload.len;
        }
        rex_buf_consume(&output, consumed);
    }
    CHECK(bytes == 1024U * 1024U);
    CHECK(reverse_transport_pending(&fixture.link) == 0U);
    rex_buf_free(&output);
    rex_buf_free(&body);
    fixture_close(&fixture);
    CHECK(remove(path) == 0);
}

static void test_cached_import_continues_without_input(void)
{
    runtime_fixture fixture;
    exec_stream *stream;
    rex_wire_ImportOpen open;
    rex_wire_Root root;
    rex_wire_RootStart start;
    rex_wire_EntryStart entry;
    rex_wire_EntryEnd end;
    rex_buf body;
    rex_bool progress;
    char path[1024];
    char data[16];
    rex_u8 truncated = 0x80U;
    unsigned index;
    FILE *file = progress_file(path, sizeof(path));

    CHECK(fclose(file) == 0);
    CHECK(remove(path) == 0);
    fixture_open(&fixture);
    stream = progress_transfer_stream(&fixture);
    memset(&open, 0, sizeof(open));
    memset(&root, 0, sizeof(root));
    root.name = str_of("input.bin");
    root.kind = REX_WIRE_ROOT_KIND_FILE;
    open.transfer_id = str_of("runtime-progress");
    open.destination = str_of(path);
    open.mode = REX_WIRE_TRANSFER_MODE_EXACT;
    open.overwrite = REX_WIRE_TRANSFER_OVERWRITE_FAIL;
    open.roots.items = &root;
    open.roots.count = 1U;
    open.source_endpoint_id = str_of("source");
    open.compression = REX_WIRE_TRANSFER_COMPRESSION_NONE;
    rex_buf_init(&body);
    CHECK(rex_wire_ImportOpen_write(&body, &open, 0U, NULL) == REX_OK);
    CHECK(
        reverse_transfer_open(
            &fixture.daemon,
            &fixture.link,
            stream->id,
            view_of(body.data, body.len),
            1,
            NULL
        )
        == REX_OK
    );
    CHECK(
        reverse_transfer_find(&fixture.link, stream->id) != NULL
        && !rex_transfer_failed(reverse_transfer_find(&fixture.link, stream->id))
    );
    CHECK(reverse_transfer_flush(&fixture.daemon, &fixture.link, &progress, NULL) == REX_OK);
    rex_yamux_discard_output(fixture.link.mux);
    rex_buf_clear(&body);
    memset(&start, 0, sizeof(start));
    start.name = str_of(strrchr(path, '/') + 1);
    CHECK(rex_wire_RootStart_write(&body, &start, 0U, NULL) == REX_OK);
    CHECK(
        rex_envelope_encode(&stream->input, REX_MSG_ROOT_START, view_of(body.data, body.len), NULL)
        == REX_OK
    );
    rex_buf_clear(&body);
    memset(&entry, 0, sizeof(entry));
    entry.rel_path = str_of("");
    entry.kind = REX_WIRE_ENTRY_KIND_FILE;
    entry.size = 9U;
    CHECK(rex_wire_EntryStart_write(&body, &entry, 0U, NULL) == REX_OK);
    CHECK(
        rex_envelope_encode(&stream->input, REX_MSG_ENTRY_START, view_of(body.data, body.len), NULL)
        == REX_OK
    );
    for (index = 0U; index < 9U; ++index)
        CHECK(
            rex_envelope_encode(&stream->input, REX_MSG_RAW_DATA, view_of("x", 1U), NULL) == REX_OK
        );
    CHECK(rex_buf_append(&stream->input, &truncated, 1U, NULL) == REX_OK);
    send_allowance = 0U;
    run_until_wait(&fixture);
    CHECK(!rex_transfer_failed(reverse_transfer_find(&fixture.link, stream->id)));
    CHECK(stream->input.len == 1U && stream->input.data[0] == truncated);
    CHECK(captured.len == 0U);
    rex_buf_clear(&stream->input);
    rex_buf_clear(&body);
    memset(&end, 0, sizeof(end));
    CHECK(rex_wire_EntryEnd_write(&body, &end, 0U, NULL) == REX_OK);
    CHECK(
        rex_envelope_encode(&stream->input, REX_MSG_ENTRY_END, view_of(body.data, body.len), NULL)
        == REX_OK
    );
    CHECK(process_stream_input(&fixture.daemon, &fixture.link, stream, NULL) == REX_OK);
    CHECK(!rex_transfer_failed(reverse_transfer_find(&fixture.link, stream->id)));
    file = fopen(path, "rb");
    CHECK(file != NULL);
    CHECK(fread(data, 1U, sizeof(data), file) == 9U);
    CHECK(memcmp(data, "xxxxxxxxx", 9U) == 0);
    CHECK(fclose(file) == 0);
    rex_buf_free(&body);
    fixture_close(&fixture);
    CHECK(remove(path) == 0);
}

static void candidate_open(runtime_fixture *fixture, link_state *candidate)
{
    reverse_link_init(candidate);
    candidate->mux = rex_yamux_create(REX_YAMUX_MODE_CLIENT, NULL, NULL);
    CHECK(candidate->mux != NULL);
    fixture->core.config.connection_mode = REX_CONNECTION_DIRECT;
    fixture->daemon.links.candidate = candidate;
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
    recv_eof = REX_TRUE;

    CHECK(process_direct_candidate(&fixture.daemon, &made_progress) == REX_OK);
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
    int fake_net_storage;
    rex_net *fake_net = (rex_net *)&fake_net_storage;

    fixture_open(&fixture);
    fixture.core.config.connection_mode = REX_CONNECTION_DIRECT;
    fixture.daemon.links.active = &fixture.link;
    memset(&candidate, 0xA5, sizeof(candidate));
    memset(&error, 0, sizeof(error));
    fail_next_yamux_create = 1;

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
    CHECK(net_close_calls == 1U && last_closed_net == fake_net);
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
        session->proc = (rex_proc *)(void *)&fixture;
        token = session->token;
        retired_calls = 0U;
        release_id = issue_release(&fixture, session, 1);
        rex_yamux_discard_output(fixture.link.mux);
        candidate_open(&fixture, &candidate);
        CHECK(rex_yamux_open_stream(candidate.mux, &candidate_id, NULL) == REX_OK);
        CHECK(candidate_id == release_id);
        unrelated = open_stream(&candidate, candidate_id);
        CHECK(unrelated != NULL);
        rex_yamux_discard_output(candidate.mux);
        direct_process_link(&fixture.daemon, &candidate, &progress, &lost);
        CHECK(!progress && !lost);
        if (mode != 0U)
            reverse_link_disconnect(&fixture.daemon, &fixture.link);
        if (mode == 2U) {
            fixture.daemon.links.candidate = NULL;
            fixture.daemon.links.active = &candidate;
            candidate.state = REVERSE_DONE;
        }
        post_event(&fixture, token, TEST_PROCESS_EXIT, 0);
        CHECK(fixture.daemon.exec.sessions == NULL && retired_calls == 1U);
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
    fixture.daemon.exec.output_buffer = (char *)malloc(REVERSE_OUTPUT_QUANTUM);
    CHECK(fixture.daemon.exec.output_buffer != NULL);
    post_output(&fixture, session->token, "payload");
    candidate_open(&fixture, &candidate);
    CHECK(rex_yamux_open_stream(candidate.mux, &candidate_id, NULL) == REX_OK);
    CHECK(candidate_id == source_id);
    rex_yamux_discard_output(candidate.mux);
    direct_process_link(&fixture.daemon, &candidate, &progress, &lost);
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
    recv_eof = REX_TRUE;
    direct_process_link(&fixture.daemon, &candidate, &progress, &lost);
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

static void test_transfer_owner_cleanup(void)
{
    runtime_fixture fixture;
    link_state other;
    rex_transfer_io io;
    rex_transfer_limits limits;
    rex_wire_ExportOpen open;
    rex_u32 id;
    rex_u32 other_id;
    rex_transfer *transfer;
    exec_stream *stream;
    rex_bool progress;
    rex_bool lost;
    rex_error error;

    fixture_open(&fixture);
    fixture.link.state = REVERSE_DONE;
    CHECK(rex_yamux_open_stream(fixture.link.mux, &id, NULL) == REX_OK);
    rex_yamux_discard_output(fixture.link.mux);
    stream = open_stream(&fixture.link, id);
    CHECK(stream != NULL);
    memset(&io, 0, sizeof(io));
    io.ctx = &fixture.link;
    io.send = fail_transfer_send;
    memset(&limits, 0, sizeof(limits));
    limits.max_path_bytes = 512U;
    limits.max_entries = 64U;
    memset(&open, 0, sizeof(open));
    open.compression = REX_WIRE_TRANSFER_COMPRESSION_NONE;
    CHECK(
        rex_transfer_export_open(&transfer, &io, id, 0U, "daemon", "instance", &open, &limits, NULL)
        == REX_OK
    );
    stream->role = REVERSE_STREAM_TRANSFER;
    fixture.link.transfer.slots[0].transfer = transfer;
    fixture.link.transfer.slots[0].stream_id = id;
    fixture.link.transfer.count = 1U;
    candidate_open(&fixture, &other);
    CHECK(rex_yamux_open_stream(other.mux, &other_id, NULL) == REX_OK);
    CHECK(other_id == id);
    rex_yamux_discard_output(other.mux);
    CHECK(reverse_transfer_abort_stream(&other, id, &error) == REX_ERR_INTERNAL);
    CHECK(error.code == REX_ERR_INTERNAL);
    CHECK(fixture.link.transfer.slots[0].transfer == transfer);
    CHECK(rex_transfer_failed(transfer));
    direct_process_link(&fixture.daemon, &other, &progress, &lost);
    CHECK(!progress && !lost);
    CHECK(reverse_transfer_flush(&fixture.daemon, &fixture.link, &progress, NULL) == REX_OK);
    CHECK(progress && fixture.link.transfer.count == 0U);
    CHECK(find_stream(&fixture.link, id) == NULL);
    CHECK(!rex_yamux_has_stream(fixture.link.mux, id));
    CHECK(rex_yamux_has_stream(other.mux, id));
    CHECK(rex_yamux_output_bytes(other.mux) == 0U);
    reverse_link_disconnect(&fixture.daemon, &other);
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
        {0U, 9U, 2},
        {2U, 2U, 2},
        {2U, 9U, 2},
        {3U, 9U, -1},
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
        fixture.daemon.exec.output_buffer = (char *)malloc(5U);
        CHECK(fixture.daemon.exec.output_buffer != NULL);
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
            CHECK(pump_transport(&fixture.daemon, &fixture.link, &progress, NULL) == REX_OK);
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
            CHECK(pump_transport(&fixture.daemon, &fixture.link, &progress, NULL) == REX_OK);
        }
        CHECK(session->state.attachment.terminal_sent);
        CHECK(session->state.attachment.sent_offset == 32U);
        captured_stream(id, &response);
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
                CHECK(str_equal(opened.daemon_session_id, session->id));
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
        fixture.daemon.exec.output_buffer = (char *)malloc(5U);
        CHECK(fixture.daemon.exec.output_buffer != NULL);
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
        CHECK(pump_transport(&fixture.daemon, &fixture.link, &progress, NULL) == REX_OK);
        rex_buf_init(&response);
        rex_arena_init(&arena);
        captured_stream(id, &response);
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

static void test_transfer_data_credit_once(void)
{
    runtime_fixture fixture;
    rex_yamux_config config;
    rex_yamux_header header;
    rex_yamux_frame frame;
    rex_yamux_event event;
    rex_wire_ImportOpen open;
    rex_wire_Root root;
    rex_wire_RootStart root_start;
    rex_wire_EntryStart entry;
    rex_wire_EntryEnd end;
    exec_stream *stream;
    exec_stream *rejected;
    rex_buf body;
    rex_buf requests;
    rex_buf wire;
    rex_bool progress;
    rex_size split = 0U;
    rex_size credit = 0U;
    rex_size offset = 0U;
    rex_size limit;
    rex_size tail_bytes = 0U;
    rex_u32 id;
    rex_u32 rejected_id;
    unsigned index;
    unsigned part;
    char path[1024];
    char raw[64];
    char actual[9U * sizeof(raw) + 1U];
    FILE *file = progress_file(path, sizeof(path));

    CHECK(fclose(file) == 0);
    CHECK(remove(path) == 0);
    fixture_open(&fixture);
    fixture.link.state = REVERSE_DONE;
    rex_yamux_default_config(&config);
    config.initial_window = 2048U;
    config.max_frame_data = 1024U;
    rex_yamux_destroy(fixture.link.mux);
    fixture.link.mux = rex_yamux_create(REX_YAMUX_MODE_CLIENT, &config, NULL);
    CHECK(fixture.link.mux != NULL);
    CHECK(rex_yamux_open_stream(fixture.link.mux, &id, NULL) == REX_OK);
    rex_yamux_discard_output(fixture.link.mux);
    stream = open_stream(&fixture.link, id);
    CHECK(stream != NULL);
    rex_buf_init(&body);
    rex_buf_init(&requests);
    rex_buf_init(&wire);
    memset(&open, 0, sizeof(open));
    memset(&root, 0, sizeof(root));
    root.name = str_of("input.bin");
    root.kind = REX_WIRE_ROOT_KIND_FILE;
    open.transfer_id = str_of("runtime-credit");
    open.destination = str_of(path);
    open.mode = REX_WIRE_TRANSFER_MODE_EXACT;
    open.overwrite = REX_WIRE_TRANSFER_OVERWRITE_FAIL;
    open.roots.items = &root;
    open.roots.count = 1U;
    open.source_endpoint_id = str_of("source");
    open.compression = REX_WIRE_TRANSFER_COMPRESSION_NONE;
    CHECK(rex_wire_ImportOpen_write(&body, &open, 0U, NULL) == REX_OK);
    CHECK(
        rex_envelope_encode(&requests, REX_MSG_IMPORT_OPEN, view_of(body.data, body.len), NULL)
        == REX_OK
    );
    rex_buf_clear(&body);
    memset(&root_start, 0, sizeof(root_start));
    root_start.name = str_of(strrchr(path, '/') + 1);
    CHECK(rex_wire_RootStart_write(&body, &root_start, 0U, NULL) == REX_OK);
    CHECK(
        rex_envelope_encode(&requests, REX_MSG_ROOT_START, view_of(body.data, body.len), NULL)
        == REX_OK
    );
    rex_buf_clear(&body);
    memset(&entry, 0, sizeof(entry));
    entry.rel_path = str_of("");
    entry.kind = REX_WIRE_ENTRY_KIND_FILE;
    entry.size = 9U * sizeof(raw);
    CHECK(rex_wire_EntryStart_write(&body, &entry, 0U, NULL) == REX_OK);
    CHECK(
        rex_envelope_encode(&requests, REX_MSG_ENTRY_START, view_of(body.data, body.len), NULL)
        == REX_OK
    );
    for (index = 0U; index < 9U; ++index) {
        memset(raw, (int)('a' + index), sizeof(raw));
        CHECK(
            rex_envelope_encode(&requests, REX_MSG_RAW_DATA, view_of(raw, sizeof(raw)), NULL)
            == REX_OK
        );
    }
    rex_buf_clear(&body);
    memset(&end, 0, sizeof(end));
    CHECK(rex_wire_EntryEnd_write(&body, &end, 0U, NULL) == REX_OK);
    CHECK(
        rex_envelope_encode(&requests, REX_MSG_ENTRY_END, view_of(body.data, body.len), NULL)
        == REX_OK
    );
    /* Equal DATA halves each reach the public receive-window threshold.
       An optional incomplete next prefix keeps both halves the same size. */
    if (requests.len % 2U != 0U) {
        rex_u8 truncated = 0x80U;

        CHECK(rex_buf_append(&requests, &truncated, 1U, NULL) == REX_OK);
        tail_bytes = 1U;
    }
    split = requests.len / 2U;
    CHECK(split != 0U && split <= config.max_frame_data);
    config.initial_window = (rex_u32)requests.len;
    rex_yamux_destroy(fixture.link.mux);
    fixture.link.mux = rex_yamux_create(REX_YAMUX_MODE_CLIENT, &config, NULL);
    CHECK(fixture.link.mux != NULL);
    CHECK(rex_yamux_open_stream(fixture.link.mux, &id, NULL) == REX_OK);
    CHECK(id == stream->id);
    rex_yamux_discard_output(fixture.link.mux);

    /* Parse both DATA frames before dispatching either. A second consume
       from Transfer parsing would steal credit from the next queued event. */
    for (part = 0U; part < 2U; ++part) {
        rex_size length = part == 0U ? split : requests.len - split;
        rex_u8 encoded[REX_YAMUX_HEADER_LEN];

        memset(&header, 0, sizeof(header));
        header.type = REX_YAMUX_DATA;
        header.stream_id = id;
        header.length = (rex_u32)length;
        rex_yamux_encode_header(encoded, &header);
        rex_buf_clear(&wire);
        CHECK(rex_buf_append(&wire, encoded, sizeof(encoded), NULL) == REX_OK);
        CHECK(rex_buf_append(&wire, requests.data + offset, length, NULL) == REX_OK);
        CHECK(feed_yamux(fixture.link.mux, wire.data, wire.len) == REX_OK);
        offset += length;
    }
    CHECK(rex_yamux_recv_window(fixture.link.mux, id) == config.initial_window - requests.len);
    for (part = 0U; part < 2U; ++part) {
        CHECK(rex_yamux_next_event(fixture.link.mux, &event));
        CHECK(event.type == REX_YAMUX_EV_STREAM_DATA && event.stream_id == id);
        CHECK(event.len == (part == 0U ? split : requests.len - split));
        CHECK(handle_stream_event(&fixture.daemon, &fixture.link, &event, NULL) == REX_OK);
        rex_yamux_event_release(&event);
        CHECK(
            stream->role == REVERSE_STREAM_TRANSFER
            && reverse_transfer_find(&fixture.link, stream->id) != NULL
        );
        CHECK(!rex_transfer_failed(reverse_transfer_find(&fixture.link, stream->id)));
        CHECK(stream->input.len > tail_bytes);
        while (rex_yamux_next_frame(fixture.link.mux, &frame)) {
            CHECK(
                rex_yamux_decode_header(
                    frame.header,
                    sizeof(frame.header),
                    config.max_frame_data,
                    &header
                )
                == REX_YAMUX_HEADER_OK
            );
            CHECK(header.type == REX_YAMUX_WINDOW_UPDATE && header.stream_id == id);
            CHECK(frame.body_len == 0U);
            credit += header.length;
            rex_yamux_frame_release(&frame);
        }
        CHECK(credit == (part == 0U ? split : requests.len));
        CHECK(
            rex_yamux_recv_window(fixture.link.mux, id)
            == config.initial_window - (part == 0U ? requests.len - split : 0U)
        );
    }
    CHECK(reverse_transfer_flush(&fixture.daemon, &fixture.link, &progress, NULL) == REX_OK);
    CHECK(progress && stream->input.len == tail_bytes);
    CHECK(!rex_transfer_failed(reverse_transfer_find(&fixture.link, stream->id)));
    CHECK(reverse_transfer_flush(&fixture.daemon, &fixture.link, &progress, NULL) == REX_OK);
    CHECK(!progress);
    while (rex_yamux_next_frame(fixture.link.mux, &frame)) {
        CHECK(
            rex_yamux_decode_header(
                frame.header,
                sizeof(frame.header),
                config.max_frame_data,
                &header
            )
            == REX_YAMUX_HEADER_OK
        );
        CHECK(header.type != REX_YAMUX_WINDOW_UPDATE);
        CHECK((header.flags & REX_YAMUX_FLAG_RST) == 0U);
        rex_yamux_frame_release(&frame);
    }
    file = fopen(path, "rb");
    CHECK(file != NULL);
    CHECK(fread(actual, 1U, sizeof(actual), file) == 9U * sizeof(raw));
    for (index = 0U; index < 9U; ++index) {
        memset(raw, (int)('a' + index), sizeof(raw));
        CHECK(memcmp(actual + index * sizeof(raw), raw, sizeof(raw)) == 0);
    }
    CHECK(fclose(file) == 0);

    /* Rejected bounded input has not accepted ownership of any new byte,
       so it must not send credit for that DATA event. */
    CHECK(rex_yamux_open_stream(fixture.link.mux, &rejected_id, NULL) == REX_OK);
    rex_yamux_discard_output(fixture.link.mux);
    rejected = open_stream(&fixture.link, rejected_id);
    CHECK(rejected != NULL);
    fixture.core.config.max_envelope_bytes = 16U;
    limit = fixture.core.config.max_envelope_bytes + REVERSE_INPUT_SLACK;
    CHECK(rex_buf_reserve(&rejected->input, limit, NULL) == REX_OK);
    memset(rejected->input.data, 0, limit);
    rejected->input.len = limit;
    memset(&header, 0, sizeof(header));
    header.type = REX_YAMUX_DATA;
    header.stream_id = rejected_id;
    header.length = 1U;
    rex_buf_clear(&wire);
    {
        rex_u8 encoded[REX_YAMUX_HEADER_LEN];

        rex_yamux_encode_header(encoded, &header);
        CHECK(rex_buf_append(&wire, encoded, sizeof(encoded), NULL) == REX_OK);
    }
    CHECK(rex_buf_append(&wire, "x", 1U, NULL) == REX_OK);
    CHECK(feed_yamux(fixture.link.mux, wire.data, wire.len) == REX_OK);
    CHECK(rex_yamux_next_event(fixture.link.mux, &event));
    CHECK(event.type == REX_YAMUX_EV_STREAM_DATA && event.stream_id == rejected_id);
    CHECK(handle_stream_event(&fixture.daemon, &fixture.link, &event, NULL) == REX_ERR_INVALID);
    rex_yamux_event_release(&event);
    CHECK(rejected->input.len == limit);
    CHECK(rex_yamux_recv_window(fixture.link.mux, rejected_id) == config.initial_window - 1U);
    CHECK(!rex_yamux_next_frame(fixture.link.mux, &frame));
    rex_buf_free(&wire);
    rex_buf_free(&requests);
    rex_buf_free(&body);
    fixture_close(&fixture);
    CHECK(remove(path) == 0);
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

static void test_registration_send_timeout(void)
{
    runtime_fixture fixture;
    rex_error error;
    rex_result result;
    rex_time deadline;

    fixture_open(&fixture);
    send_allowance = 0U;
    deadline = rex_time_add(rex_time_now(), rex_duration_ms(1000U));
    rex_error_clear(&error);
    result = reverse_link_send_registration(&fixture.daemon, &fixture.link, deadline, &error);
    CHECK(result == REX_ERR_TIMEOUT);
    CHECK(writable_calls == 1U);
    CHECK(error.code == REX_ERR_TIMEOUT);
    CHECK(strstr(error.message, "registration") != NULL);
    fixture_close(&fixture);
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
    CHECK(handle_stream_event(&fixture.daemon, &fixture.link, &event, &error) == REX_OK);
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
    CHECK(broker_allowed(&config, str_of(primary)) == 1);
    CHECK(broker_allowed(&config, str_of(other)) == 1);

    config.allowed_brokers_set = REX_TRUE;
    CHECK(broker_allowed(&config, str_of(primary)) == 0);

    rex_strlcpy(config.allowed_brokers, ", ,", sizeof(config.allowed_brokers));
    CHECK(broker_allowed(&config, str_of(primary)) == 0);

    rex_strlcpy(config.allowed_brokers, primary, sizeof(config.allowed_brokers));
    CHECK(broker_allowed(&config, str_of(primary)) == 1);
    CHECK(broker_allowed(&config, str_of(secondary)) == 0);
    snprintf(list, sizeof(list), "%s,%s", primary, secondary);
    rex_strlcpy(config.allowed_brokers, list, sizeof(config.allowed_brokers));
    CHECK(broker_allowed(&config, str_of(primary)) == 1);
    CHECK(broker_allowed(&config, str_of(secondary)) == 1);
    CHECK(broker_allowed(&config, str_of(other)) == 0);

    rex_strlcpy(config.expected_broker_id, primary, sizeof(config.expected_broker_id));
    CHECK(broker_allowed(&config, str_of(primary)) == 1);
    CHECK(broker_allowed(&config, str_of(secondary)) == 0);

    config.allowed_brokers_set = REX_FALSE;
    config.allowed_brokers[0] = '\0';
    CHECK(broker_allowed(&config, str_of(primary)) == 1);
    CHECK(broker_allowed(&config, str_of(other)) == 0);

    config.expected_broker_id[0] = '\0';
    CHECK(broker_allowed(&config, str_of(other)) == 1);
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

    CHECK(next_backoff(0U) == 0U);
    CHECK(next_backoff(1U) == 2U);
    CHECK(next_backoff(REVERSE_RECONNECT_MIN_MS - 1U) == (REVERSE_RECONNECT_MIN_MS - 1U) * 2U);
    CHECK(next_backoff(REVERSE_RECONNECT_MIN_MS) == REVERSE_RECONNECT_MIN_MS * 2U);
    CHECK(next_backoff(REVERSE_RECONNECT_MAX_MS / 2U - 1U) == REVERSE_RECONNECT_MAX_MS - 2U);
    CHECK(next_backoff(REVERSE_RECONNECT_MAX_MS / 2U) == REVERSE_RECONNECT_MAX_MS);
    CHECK(next_backoff(REVERSE_RECONNECT_MAX_MS - 1U) == REVERSE_RECONNECT_MAX_MS);
    CHECK(next_backoff(REVERSE_RECONNECT_MAX_MS) == REVERSE_RECONNECT_MAX_MS);

    memset(&core, 0, sizeof(core));
    core.stop_reason = REX_STOP_NONE;
    CHECK(stop_result(&core, REX_ERR_INTERRUPTED));
    CHECK(core.stop_reason == REX_STOP_SIGNAL);
    core.stop_reason = REX_STOP_NONE;
    CHECK(!stop_result(&core, REX_OK));
    CHECK(!stop_result(&core, REX_ERR_IO));
    CHECK(core.stop_reason == REX_STOP_NONE);
}

int main(void)
{
    test_capture_event_order();
    test_abandoned_source_late_events();
    test_cleanup_survives_detach();
    test_capture_failed_release();
    test_exec_error_spec();
    test_exec_control_rejections();
    test_exec_lifecycle_rejections_and_spawn_errors();
    test_reverse_control_rejections();
    test_transfer_stream_isolation();
    test_release_fin_then_reply_backpressure();
    test_cancelled_releases_do_not_exhaust_waiters();
    test_release_reset_before_event_dispatch();
    test_release_waiter_does_not_survive_link();
    test_release_source_reset_keeps_cleanup();
    test_reply_retries_do_not_repeat_operation();
    test_reply_expiry();
    test_input_reply_backpressure();
    test_terminal_fin_on_full_queue();
    test_activate_reply_backpressure();
    test_credit_waits_for_network();
    test_transport_partial_progress();
    test_registration_send_timeout();
    test_liveness_probe_timeout();
    test_broker_allowed();
    test_exec_continues_without_input();
    test_window_event_requests_next_turn();
    test_transport_releases_reply_capacity();
    test_export_continues_without_input();
    test_cached_import_continues_without_input();
    test_direct_candidate_timeout();
    test_direct_candidate_transport_failure();
    test_direct_candidate_setup_failure();
    test_retire_after_candidate_turn();
    test_source_output_after_candidate_turn();
    test_detached_source_maintenance();
    test_candidate_activated_then_disconnected();
    test_activate_rejections();
    test_transfer_owner_cleanup();
    test_protocol_minor_negotiation();
    test_coalesced_source_failure();
    test_resume_eviction_while_blocked();
    test_output_utf8_boundaries();
    test_resume_rejects_split_character();
    test_transfer_data_credit_once();
    test_shutdown_releases_source_ownership();
    test_hello_rejections();
    test_backoff_and_stop_mapping();
    puts("runtime tests passed");
    return 0;
}
