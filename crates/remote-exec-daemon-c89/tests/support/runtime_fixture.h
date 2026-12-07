#ifndef C89_RUNTIME_FIXTURE_H
#define C89_RUNTIME_FIXTURE_H
#include "rex/rex_platform.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "rex/rex_time_raw.h"
#include "../../src/runtime/reverse_exec_internal.h"
#include "../../src/runtime/reverse_link_internal.h"
#include "../../src/runtime/reverse_transfer_internal.h"
#include "../../src/runtime/reverse_transport_internal.h"
#include "../../src/runtime/reverse_step_internal.h"
#include "runtime_backend.h"
#include "test_case.h"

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
    runtime_test_net *network;
    reverse_step_action last_wait;
} runtime_fixture;

typedef enum {
    TEST_CAPTURE_EOF,
    TEST_PROCESS_EXIT,
    TEST_CAPTURE_ERROR
} test_source_change;

int text_is(rex_str value, const char *expected);
rex_result feed_yamux(rex_yamux *connection, const rex_u8 *data, rex_size len);
void fixture_open(runtime_fixture *fixture);
void fixture_close(runtime_fixture *fixture);
exec_stream *open_stream(link_state *link, rex_u32 id);
rex_result
process_stream_input(daemon_state *daemon, link_state *link, exec_stream *stream, rex_error *err);
exec_session *fixture_session(runtime_fixture *fixture);
void post_event(runtime_fixture *fixture, rex_u64 token, test_source_change change, int code);
void append_output(exec_session *session, const void *data, rex_size len);
void post_output(runtime_fixture *fixture, rex_u64 token, const char *data);
rex_u32 issue_release(runtime_fixture *fixture, exec_session *session, int abandon);
void check_response(runtime_fixture *fixture, rex_u32 id, rex_message_kind expected);
rex_u32 blocked_stream(runtime_fixture *fixture);
void restore_window(runtime_fixture *fixture, rex_u32 id);
void run_until_wait(runtime_fixture *fixture);
void captured_stream(runtime_fixture *fixture, rex_u32 id, rex_buf *data);
void candidate_open(runtime_fixture *fixture, link_state *candidate);
#endif
