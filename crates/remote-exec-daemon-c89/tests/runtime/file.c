#include "../support/runtime_fixture.h"
#include "../../src/runtime/reverse_file_internal.h"
#include "../../src/runtime/patch_internal.h"
#include "rex/rex_fs.h"

static void file_fixture_write(const char *path, const void *data, rex_size length)
{
    rex_fs_file *file = NULL;
    const rex_u8 *cursor = (const rex_u8 *)data;
    CHECK(rex_fs_open_write(path, &file, NULL) == REX_OK);
    while (length != 0U) {
        rex_size written = 0U;
        CHECK(rex_fs_write(file, cursor, length, &written, NULL) == REX_OK);
        CHECK(written != 0U && written <= length);
        cursor += written;
        length -= written;
    }
    CHECK(rex_fs_close_file(file, NULL) == REX_OK);
}

static rex_size file_fixture_read(const char *path, void *data, rex_size capacity)
{
    rex_fs_file *file = NULL;
    rex_size copied = 0U;
    CHECK(rex_fs_open_read(path, &file, NULL) == REX_OK);
    while (copied < capacity) {
        rex_size got = 0U;
        CHECK(rex_fs_read(file, (rex_u8 *)data + copied, capacity - copied, &got, NULL) == REX_OK);
        if (got == 0U)
            break;
        copied += got;
    }
    CHECK(rex_fs_close_file(file, NULL) == REX_OK);
    return copied;
}

static rex_u32 file_stream(runtime_fixture *fixture, rex_u32 window)
{
    rex_u32 id;
    fixture->link.state = REVERSE_DONE;
    if (window != 0U) {
        rex_yamux_config config;
        rex_yamux_default_config(&config);
        config.initial_window = window;
        rex_yamux_destroy(fixture->link.mux);
        fixture->link.mux = rex_yamux_create(REX_YAMUX_MODE_CLIENT, &config, NULL);
        CHECK(fixture->link.mux != NULL);
    }
    CHECK(rex_yamux_open_stream(fixture->link.mux, &id, NULL) == REX_OK);
    CHECK(open_stream(&fixture->link, id) != NULL);
    rex_yamux_discard_output(fixture->link.mux);
    return id;
}

static void file_peer_frame(
    runtime_fixture *fixture,
    rex_u32 id,
    rex_u8 type,
    rex_u16 flags,
    const void *data,
    rex_size length,
    rex_u32 value
)
{
    rex_yamux_header header;
    rex_u8 encoded[REX_YAMUX_HEADER_LEN];
    rex_buf wire;
    unsigned processed;
    memset(&header, 0, sizeof(header));
    header.type = type;
    header.flags = flags;
    header.stream_id = id;
    header.length = type == REX_YAMUX_DATA ? (rex_u32)length : value;
    rex_yamux_encode_header(encoded, &header);
    rex_buf_init(&wire);
    CHECK(rex_buf_append(&wire, encoded, sizeof(encoded), NULL) == REX_OK);
    if (type == REX_YAMUX_DATA)
        CHECK(rex_buf_append(&wire, data, length, NULL) == REX_OK);
    CHECK(feed_yamux(fixture->link.mux, wire.data, wire.len) == REX_OK);
    rex_buf_free(&wire);
    CHECK(
        reverse_link_process_yamux_events(&fixture->daemon, &fixture->link, &processed, NULL)
        == REX_OK
    );
}

static void file_message(
    runtime_fixture *fixture,
    rex_u32 id,
    rex_message_kind kind,
    rex_buf *body,
    int fragmented
)
{
    rex_buf envelope;
    rex_size offset = 0U;
    rex_buf_init(&envelope);
    CHECK(rex_envelope_encode(&envelope, kind, view_of(body->data, body->len), NULL) == REX_OK);
    while (offset < envelope.len) {
        rex_size length = fragmented ? 1U : envelope.len - offset;
        rex_bool progress;
        file_peer_frame(fixture, id, REX_YAMUX_DATA, 0U, envelope.data + offset, length, 0U);
        offset += length;
        CHECK(reverse_link_pump(&fixture->daemon, &fixture->link, &progress, NULL) == REX_OK);
    }
    rex_buf_free(&envelope);
}

static void file_write_start(
    runtime_fixture *fixture,
    rex_u32 id,
    const char *path,
    rex_u64 length,
    int fragmented
)
{
    rex_wire_FileWriteStart request;
    rex_buf body;
    memset(&request, 0, sizeof(request));
    request.path = str_of(path);
    request.content_bytes = length;
    rex_buf_init(&body);
    CHECK(rex_wire_FileWriteStart_write(&body, &request, 0U, NULL) == REX_OK);
    file_message(fixture, id, REX_MSG_FILE_WRITE_START, &body, fragmented);
    rex_buf_free(&body);
    CHECK(find_stream(&fixture->link, id)->role == REVERSE_STREAM_FILE);
}

static void file_read_start(runtime_fixture *fixture, rex_u32 id, const char *path)
{
    rex_wire_FileReadRequest request;
    rex_buf body;
    memset(&request, 0, sizeof(request));
    request.path = str_of(path);
    request.limit = 20U;
    rex_buf_init(&body);
    CHECK(rex_wire_FileReadRequest_write(&body, &request, 0U, NULL) == REX_OK);
    file_message(fixture, id, REX_MSG_FILE_READ_REQUEST, &body, 0);
    rex_buf_free(&body);
}

static void file_drain(runtime_fixture *fixture)
{
    unsigned turns;
    for (turns = 0U; turns < 2048U && reverse_file_active(&fixture->link); ++turns) {
        rex_bool progress;
        CHECK(reverse_file_flush(&fixture->daemon, &fixture->link, &progress, NULL) == REX_OK);
        CHECK(reverse_link_pump(&fixture->daemon, &fixture->link, &progress, NULL) == REX_OK);
    }
    CHECK(!reverse_file_active(&fixture->link));
    {
        rex_bool progress;
        CHECK(reverse_link_pump(&fixture->daemon, &fixture->link, &progress, NULL) == REX_OK);
    }
}

static void file_reply(
    runtime_fixture *fixture,
    rex_u32 id,
    rex_message_kind expected,
    const char *error_code,
    rex_buf *raw
)
{
    rex_buf output;
    unsigned terminals = 0U;
    rex_buf_init(&output);
    captured_stream(fixture, id, &output);
    while (output.len != 0U) {
        rex_message_kind kind;
        rex_view body;
        rex_size consumed;
        CHECK(
            rex_envelope_decode(view_of(output.data, output.len), &kind, &body, &consumed, NULL)
            == REX_ENVELOPE_OK
        );
        if (kind == REX_MSG_RAW_DATA) {
            CHECK(raw != NULL);
            CHECK(rex_buf_append(raw, body.data, body.len, NULL) == REX_OK);
        } else {
            CHECK(kind == expected);
            ++terminals;
            if (error_code != NULL) {
                rex_arena arena;
                rex_wire_ErrorReply error;
                rex_arena_init(&arena);
                CHECK(rex_wire_ErrorReply_decode(body, &error, &arena, 0U, NULL) == REX_OK);
                CHECK(text_is(error.code, error_code));
                rex_arena_reset(&arena);
            }
        }
        rex_buf_consume(&output, consumed);
    }
    CHECK(terminals == 1U);
    rex_buf_free(&output);
}

static void test_write_fragmented_credit_and_fin(void)
{
    runtime_fixture fixture;
    rex_buf body;
    rex_buf envelope;
    rex_u8 input[65];
    rex_u8 actual[sizeof(input)];
    rex_u32 id;
    rex_size offset;
    unsigned mode;
    memset(input, 'x', sizeof(input));
    for (mode = 0U; mode < 2U; ++mode) {
        unsigned stalls = 0U;
        fixture_open(&fixture);
        /* One byte of credit is smaller than the RawData envelope header. */
        id = file_stream(&fixture, mode == 0U ? 1U : 0U);
        rex_buf_init(&body);
        rex_buf_init(&envelope);
        if (mode == 0U) {
            file_write_start(&fixture, id, "fwflow.txt", sizeof(input), 1);
        } else {
            rex_wire_FileWriteStart request;
            memset(&request, 0, sizeof(request));
            request.path = str_of("fwflow.txt");
            request.content_bytes = sizeof(input);
            CHECK(rex_wire_FileWriteStart_write(&body, &request, 0U, NULL) == REX_OK);
            CHECK(
                rex_envelope_encode(
                    &envelope,
                    REX_MSG_FILE_WRITE_START,
                    view_of(body.data, body.len),
                    NULL
                )
                == REX_OK
            );
            rex_buf_clear(&body);
        }
        CHECK(rex_buf_append(&body, input, sizeof(input), NULL) == REX_OK);
        CHECK(
            rex_envelope_encode(&envelope, REX_MSG_RAW_DATA, view_of(body.data, body.len), NULL)
            == REX_OK
        );
        if (mode != 0U) {
            /* The request and RawData tail share one mux event. Their credit
               is consumed once before file dispatch, but the small delta
               remains batched until the mux window-update threshold. */
            file_peer_frame(&fixture, id, REX_YAMUX_DATA, 0U, envelope.data, envelope.len, 0U);
            CHECK(
                rex_yamux_recv_window(fixture.link.mux, id)
                == REX_YAMUX_INITIAL_WINDOW - envelope.len
            );
        } else
            for (offset = 0U; offset < envelope.len; ++offset) {
                rex_bool progress;
                unsigned turns = 0U;
                while (rex_yamux_recv_window(fixture.link.mux, id) == 0U) {
                    CHECK(++turns < 8U);
                    CHECK(
                        reverse_file_flush(&fixture.daemon, &fixture.link, &progress, NULL)
                        == REX_OK
                    );
                    CHECK(progress);
                    ++stalls;
                }
                CHECK(rex_yamux_recv_window(fixture.link.mux, id) == 1U);
                file_peer_frame(&fixture, id, REX_YAMUX_DATA, 0U, envelope.data + offset, 1U, 0U);
                CHECK(reverse_link_pump(&fixture.daemon, &fixture.link, &progress, NULL) == REX_OK);
            }
        CHECK(mode != 0U || stalls != 0U);
        file_peer_frame(&fixture, id, REX_YAMUX_DATA, REX_YAMUX_FLAG_FIN, NULL, 0U, 0U);
        file_peer_frame(&fixture, id, REX_YAMUX_WINDOW_UPDATE, 0U, NULL, 0U, 256U);
        file_drain(&fixture);
        CHECK(file_fixture_read("fwflow.txt", actual, sizeof(actual)) == sizeof(actual));
        CHECK(memcmp(actual, input, sizeof(input)) == 0);
        file_reply(&fixture, id, REX_MSG_FILE_WRITE_RESPONSE, NULL, NULL);
        CHECK(!rex_yamux_has_stream(fixture.link.mux, id));
        rex_buf_free(&body);
        rex_buf_free(&envelope);
        fixture_close(&fixture);
        CHECK(rex_fs_unlink("fwflow.txt", NULL) == REX_OK);
    }
}

static void test_read_fin_and_response_backpressure(void)
{
    runtime_fixture fixture;
    rex_u32 id;
    rex_buf raw;
    rex_bool progress;
    unsigned turns;
    rex_size captured_before;
    file_fixture_write("frflow.txt", "alpha\nbeta\n", 11U);
    fixture_open(&fixture);
    id = file_stream(&fixture, 64U);
    file_read_start(&fixture, id, "frflow.txt");
    file_peer_frame(&fixture, id, REX_YAMUX_DATA, REX_YAMUX_FLAG_FIN, NULL, 0U, 0U);
    captured_before = fixture.network->output.len;
    fixture.network->send_allowance = 0U;
    for (turns = 0U; turns < 8U; ++turns)
        CHECK(reverse_file_flush(&fixture.daemon, &fixture.link, &progress, NULL) == REX_OK);
    CHECK(fixture.network->output.len == captured_before);
    fixture.network->send_allowance = REX_SIZE_MAX;
    file_drain(&fixture);
    rex_buf_init(&raw);
    file_reply(&fixture, id, REX_MSG_FILE_READ_COMPLETE, NULL, &raw);
    CHECK(raw.len != 0U);
    CHECK(rex_buf_append_u8(&raw, 0U, NULL) == REX_OK);
    CHECK(strstr((char *)raw.data, "alpha") != NULL);
    CHECK(strstr((char *)raw.data, "beta") != NULL);
    rex_buf_free(&raw);
    fixture_close(&fixture);
    CHECK(rex_fs_unlink("frflow.txt", NULL) == REX_OK);
}

static void file_edit_start(runtime_fixture *fixture, rex_u32 id, const char *path)
{
    rex_wire_FileEditRequest request;
    rex_buf body;
    memset(&request, 0, sizeof(request));
    request.path = str_of(path);
    request.old_string = str_of("needle");
    request.new_string = str_of("edited");
    request.replace_all = REX_TRUE;
    rex_buf_init(&body);
    CHECK(rex_wire_FileEditRequest_write(&body, &request, 0U, NULL) == REX_OK);
    file_message(fixture, id, REX_MSG_FILE_EDIT_REQUEST, &body, 0);
    rex_buf_free(&body);
}

static void test_interleaved_edits_and_stream_isolation(void)
{
    runtime_fixture fixture;
    rex_u8 contents[40000];
    rex_u8 prefix[6];
    rex_u32 first;
    rex_u32 second;
    rex_u32 reset;
    rex_u32 timeout;
    rex_u32 control;
    rex_bool progress;
    exec_stream *stream;
    memset(contents, 'x', sizeof(contents));
    memcpy(contents, "needle", 6U);
    file_fixture_write("feone.txt", contents, sizeof(contents));
    file_fixture_write("fetwo.txt", contents, sizeof(contents));
    fixture_open(&fixture);
    first = file_stream(&fixture, 0U);
    file_edit_start(&fixture, first, "feone.txt");
    second = file_stream(&fixture, 0U);
    file_edit_start(&fixture, second, "fetwo.txt");
    file_peer_frame(&fixture, first, REX_YAMUX_DATA, REX_YAMUX_FLAG_FIN, NULL, 0U, 0U);
    file_peer_frame(&fixture, second, REX_YAMUX_DATA, REX_YAMUX_FLAG_FIN, NULL, 0U, 0U);
    CHECK(reverse_file_flush(&fixture.daemon, &fixture.link, &progress, NULL) == REX_OK);
    CHECK(
        progress && find_stream(&fixture.link, first)->file != NULL
        && find_stream(&fixture.link, second)->file != NULL
    );
    CHECK(rex_yamux_open_stream(fixture.link.mux, &control, NULL) == REX_OK);
    stream = open_stream(&fixture.link, control);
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
    check_response(&fixture, control, REX_MSG_EXEC_RELEASED);
    file_drain(&fixture);
    file_reply(&fixture, first, REX_MSG_FILE_EDIT_RESPONSE, NULL, NULL);
    file_reply(&fixture, second, REX_MSG_FILE_EDIT_RESPONSE, NULL, NULL);
    CHECK(file_fixture_read("feone.txt", prefix, sizeof(prefix)) == sizeof(prefix));
    CHECK(memcmp(prefix, "edited", sizeof(prefix)) == 0);
    CHECK(file_fixture_read("fetwo.txt", prefix, sizeof(prefix)) == sizeof(prefix));
    CHECK(memcmp(prefix, "edited", sizeof(prefix)) == 0);

    reset = file_stream(&fixture, 0U);
    file_write_start(&fixture, reset, "freset.txt", 3U, 0);
    file_peer_frame(&fixture, reset, REX_YAMUX_DATA, REX_YAMUX_FLAG_RST, NULL, 0U, 0U);
    CHECK(find_stream(&fixture.link, reset) == NULL);
    timeout = file_stream(&fixture, 0U);
    file_write_start(&fixture, timeout, "ftime.txt", 3U, 0);
    CHECK(reverse_file_flush(&fixture.daemon, &fixture.link, &progress, NULL) == REX_OK);
    runtime_test_set_time(find_stream(&fixture.link, timeout)->deadline);
    CHECK(
        reverse_link_expire_timers(&fixture.daemon, &fixture.link, rex_time_now(), NULL) == REX_OK
    );
    file_drain(&fixture);
    file_reply(&fixture, timeout, REX_MSG_ERROR, "request_timeout", NULL);
    CHECK(!rex_yamux_failed(fixture.link.mux));
    fixture_close(&fixture);
    CHECK(rex_fs_unlink("feone.txt", NULL) == REX_OK);
    CHECK(rex_fs_unlink("fetwo.txt", NULL) == REX_OK);
    CHECK(rex_fs_unlink("ftime.txt", NULL) == REX_OK);
}

static void test_malformed_write_is_a_stream_error(void)
{
    runtime_fixture fixture;
    rex_u32 id;
    rex_u32 healthy;
    rex_buf body;
    exec_stream *stream;
    fixture_open(&fixture);
    id = file_stream(&fixture, 0U);
    file_write_start(&fixture, id, "fbad.txt", 2U, 0);
    rex_buf_init(&body);
    CHECK(rex_buf_append(&body, "wrong", 5U, NULL) == REX_OK);
    file_message(&fixture, id, REX_MSG_FILE_READ_REQUEST, &body, 0);
    file_drain(&fixture);
    file_reply(&fixture, id, REX_MSG_ERROR, "bad_request", NULL);
    CHECK(!rex_yamux_failed(fixture.link.mux));
    healthy = file_stream(&fixture, 0U);
    stream = find_stream(&fixture.link, healthy);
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
    check_response(&fixture, healthy, REX_MSG_EXEC_RELEASED);
    rex_buf_free(&body);
    fixture_close(&fixture);
}

static int file_bytes_contain(const rex_buf *buffer, const char *text)
{
    rex_size length = strlen(text), index;

    if (length > buffer->len)
        return 0;
    for (index = 0U; index <= buffer->len - length; ++index)
        if (memcmp(buffer->data + index, text, length) == 0)
            return 1;
    return 0;
}

static void test_patch_decode_failure_and_request_validation(void)
{
    static const rex_u8 invalid[] = {0xffU};
    static const char patch_text[] =
        "*** Begin Patch\n*** Update File: PINVAL.TXT\n@@\n-old\n+new\n*** End Patch\n";
    static const rex_u8 nul_workdir[] = {'x', 0U, 'y'};
    static const rex_u8 nul_encoding[] = {'u', 't', 'f', '-', '8', 0U, 'x'};
    rex_wire_PatchApplyRequest request;
    rex_file_op *operation = NULL;
    rex_buf details;
    rex_error error;
    unsigned turns;
    rex_bool progress;

    file_fixture_write("PINVAL.TXT", invalid, sizeof(invalid));
    memset(&request, 0, sizeof(request));
    request.patch = str_of(patch_text);
    request.has_encoding = REX_TRUE;
    request.encoding = str_of("utf-8");
    CHECK(rex_file_op_patch_open(&operation, &request, "", 0U, REX_TRUE, &error) == REX_OK);
    for (turns = 0U; turns < 64U && !rex_file_op_done(operation); ++turns)
        CHECK(rex_file_op_step(operation, 32U, &progress) == REX_OK);
    CHECK(turns < 64U && rex_file_op_done(operation));
    CHECK(rex_file_op_failed(operation));
    CHECK(strcmp(rex_file_op_failure(operation)->code, "file_decode_failed") == 0);
    rex_file_op_free(operation);
    CHECK(rex_fs_unlink("PINVAL.TXT", NULL) == REX_OK);

    memset(&request, 0, sizeof(request));
    request.patch = str_of("*** Begin Patch\n*** End Patch\n");
    request.has_encoding = REX_TRUE;
    request.encoding = str_of("");
    operation = NULL;
    CHECK(rex_file_op_patch_open(&operation, &request, "", 0U, REX_TRUE, &error) == REX_OK);
    CHECK(rex_file_op_done(operation) && rex_file_op_failed(operation));
    CHECK(strcmp(rex_file_op_failure(operation)->code, "bad_request") == 0);
    CHECK(strcmp(rex_file_op_failure(operation)->reason, "unsupported_text_encoding") == 0);
    CHECK(rex_file_op_failure(operation)->encoding != NULL);
    CHECK(strcmp(rex_file_op_failure(operation)->encoding, "") == 0);
    rex_buf_init(&details);
    CHECK(patch_build_error_details(operation, &details, &error) == REX_OK);
    CHECK(file_bytes_contain(&details, "reason"));
    CHECK(file_bytes_contain(&details, "encoding"));
    rex_buf_free(&details);
    rex_file_op_free(operation);

    memset(&request, 0, sizeof(request));
    request.patch = str_of("*** Begin Patch\n*** End Patch\n");
    request.has_workdir = REX_TRUE;
    request.workdir.data = (char *)nul_workdir;
    request.workdir.len = sizeof(nul_workdir);
    operation = NULL;
    CHECK(rex_file_op_patch_open(&operation, &request, "", 0U, REX_TRUE, &error) == REX_OK);
    CHECK(rex_file_op_done(operation) && rex_file_op_failed(operation));
    CHECK(strcmp(rex_file_op_failure(operation)->code, "bad_request") == 0);
    rex_file_op_free(operation);

    memset(&request, 0, sizeof(request));
    request.patch = str_of("*** Begin Patch\n*** End Patch\n");
    request.has_encoding = REX_TRUE;
    request.encoding.data = (char *)nul_encoding;
    request.encoding.len = sizeof(nul_encoding);
    operation = NULL;
    CHECK(rex_file_op_patch_open(&operation, &request, "", 0U, REX_TRUE, &error) == REX_OK);
    CHECK(rex_file_op_done(operation) && rex_file_op_failed(operation));
    CHECK(strcmp(rex_file_op_failure(operation)->reason, "unsupported_text_encoding") == 0);
    CHECK(strcmp(rex_file_op_failure(operation)->encoding, "utf-8") == 0);
    rex_file_op_free(operation);
}

static void test_patch_repeated_prefix_matching_is_stepped_linearly(void)
{
    enum {
        SOURCE_LINES = 2048U,
        PATTERN_LINES = 1024U
    };
    static const char patch_head[] = "*** Begin Patch\n*** Update File: PKMP.TXT\n@@\n";
    static const char patch_tail[] = "-b\n+x\n*** End Patch\n";
    rex_u8 source[SOURCE_LINES * 2U];
    rex_wire_PatchApplyRequest request;
    rex_file_op *operation = NULL;
    rex_buf patch;
    rex_error error;
    rex_size index;
    unsigned turns;
    rex_bool progress;

    for (index = 0U; index < SOURCE_LINES; ++index) {
        source[index * 2U] = (rex_u8)'a';
        source[index * 2U + 1U] = (rex_u8)'\n';
    }
    file_fixture_write("PKMP.TXT", source, sizeof(source));
    rex_buf_init(&patch);
    CHECK(rex_buf_append(&patch, patch_head, sizeof(patch_head) - 1U, NULL) == REX_OK);
    for (index = 1U; index < PATTERN_LINES; ++index)
        CHECK(rex_buf_append(&patch, "-a\n", 3U, NULL) == REX_OK);
    CHECK(rex_buf_append(&patch, patch_tail, sizeof(patch_tail) - 1U, NULL) == REX_OK);
    memset(&request, 0, sizeof(request));
    request.patch.data = (char *)patch.data;
    request.patch.len = patch.len;
    CHECK(rex_file_op_patch_open(&operation, &request, "", 0U, REX_TRUE, &error) == REX_OK);
    for (turns = 0U; turns < 512U && !rex_file_op_done(operation); ++turns)
        CHECK(rex_file_op_step(operation, 256U, &progress) == REX_OK);
    CHECK(rex_file_op_done(operation));
    CHECK(rex_file_op_failed(operation));
    CHECK(strcmp(rex_file_op_failure(operation)->reason, "hunk_not_found") == 0);
    CHECK(turns < 512U);
    rex_file_op_free(operation);
    rex_buf_free(&patch);
    CHECK(rex_fs_unlink("PKMP.TXT", NULL) == REX_OK);
}

static void test_patch_response_paths_are_normalized(void)
{
    static const char patch_text[] =
        "*** Begin Patch\n*** Add File: ./PVIEW.TXT\n+created\n*** End Patch\n";
    rex_wire_PatchApplyRequest request;
    rex_file_op *operation = NULL;
    const rex_wire_PatchApplyResponse *response;
    rex_str *updated;
    rex_error error;
    rex_bool progress;
    unsigned turns;

    memset(&request, 0, sizeof(request));
    request.patch = str_of(patch_text);
    CHECK(rex_file_op_patch_open(&operation, &request, "", 0U, REX_TRUE, &error) == REX_OK);
    for (turns = 0U; turns < 64U && !rex_file_op_done(operation); ++turns)
        CHECK(rex_file_op_step(operation, 64U, &progress) == REX_OK);
    CHECK(rex_file_op_done(operation) && !rex_file_op_failed(operation));
    response = rex_file_op_patch_result(operation);
    CHECK(response != NULL && response->updated_paths.count == 1U);
    updated = (rex_str *)response->updated_paths.items;
    CHECK(text_is(updated[0], "PVIEW.TXT"));
    rex_file_op_free(operation);
    CHECK(rex_fs_unlink("PVIEW.TXT", NULL) == REX_OK);
}

static const test_case cases[] = {
    {"file.write_fragmented_credit_and_fin", test_write_fragmented_credit_and_fin},
    {"file.read_fin_and_response_backpressure", test_read_fin_and_response_backpressure},
    {"file.interleaved_edits_and_stream_isolation", test_interleaved_edits_and_stream_isolation},
    {"file.malformed_write_is_a_stream_error", test_malformed_write_is_a_stream_error},
    {"file.patch_decode_failure_and_request_validation",
     test_patch_decode_failure_and_request_validation},
    {"file.patch_repeated_prefix_matching_is_stepped_linearly",
     test_patch_repeated_prefix_matching_is_stepped_linearly},
    {"file.patch_response_paths_are_normalized", test_patch_response_paths_are_normalized}
};
const test_case_group runtime_file_cases = {cases, sizeof(cases) / sizeof(cases[0])};
