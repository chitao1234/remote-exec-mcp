#include "rex/rex_transfer.h"
#include "rex/rex_wire.h"

static int fail_error_encoding;
static rex_result test_write_error(rex_buf *, const rex_wire_Error *, rex_u16, rex_error *);

/* Inject only the terminal encoding failure; production codecs are unchanged. */
#define rex_wire_Error_write test_write_error
#include "../src/runtime/transfer.c"
#undef rex_wire_Error_write

#define CHECK(condition)                                                        \
    do {                                                                        \
        if (!(condition)) {                                                     \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition); \
            exit(1);                                                            \
        }                                                                       \
    } while (0)

static rex_result test_write_error(
    rex_buf *out,
    const rex_wire_Error *value,
    rex_u16 minor,
    rex_error *err
)
{
    if (fail_error_encoding) {
        rex_error_set(err, REX_ERR_NOMEM, "injected error encoding failure");
        return REX_ERR_NOMEM;
    }
    return rex_wire_Error_write(out, value, minor, err);
}

typedef struct {
    int blocked;
    unsigned sent;
    rex_message_kind kind;
} test_io;

static rex_result send_frame(
    void *ctx,
    rex_u32 stream_id,
    rex_message_kind kind,
    const void *data,
    rex_size len,
    rex_error *err
)
{
    test_io *io = (test_io *)ctx;

    REX_UNUSED(stream_id);
    REX_UNUSED(data);
    REX_UNUSED(len);
    REX_UNUSED(err);
    if (io->blocked)
        return REX_ERR_AGAIN;
    ++io->sent;
    io->kind = kind;
    return REX_OK;
}

static rex_transfer *open_failed_export(test_io *state)
{
    rex_transfer *transfer = NULL;
    rex_transfer_io io;
    rex_transfer_limits limits;
    rex_wire_ExportOpen open;

    memset(&io, 0, sizeof(io));
    io.ctx = state;
    io.send = send_frame;
    memset(&limits, 0, sizeof(limits));
    limits.max_path_bytes = 512U;
    limits.max_entries = 64U;
    memset(&open, 0, sizeof(open));
    open.compression = REX_WIRE_TRANSFER_COMPRESSION_NONE;
    CHECK(rex_transfer_export_open(&transfer, &io, 1U, "daemon", "instance",
        &open, &limits, NULL) == REX_OK);
    CHECK(transfer != NULL);
    return transfer;
}

static void test_error_delivery(void)
{
    test_io io;
    rex_transfer *transfer;

    memset(&io, 0, sizeof(io));
    io.blocked = 1;
    transfer = open_failed_export(&io);
    CHECK(rex_transfer_failed(transfer));
    CHECK(!rex_transfer_finished(transfer));
    CHECK(rex_transfer_flush(transfer, 65536U, 1U, NULL) == REX_OK);
    CHECK(rex_transfer_failed(transfer));
    CHECK(!rex_transfer_finished(transfer));
    CHECK(io.sent == 0U);
    io.blocked = 0;
    CHECK(rex_transfer_flush(transfer, 65536U, 2U, NULL) == REX_OK);
    CHECK(io.sent == 1U);
    CHECK(io.kind == REX_MSG_ERROR);
    CHECK(rex_transfer_finished(transfer));
    CHECK(rex_transfer_failed(transfer));
    CHECK(rex_transfer_flush(transfer, 65536U, 3U, NULL) == REX_OK);
    CHECK(io.sent == 1U);
    rex_transfer_abort(transfer);
    CHECK(rex_transfer_failed(transfer));
    rex_transfer_free(transfer);
}

static void test_unsendable_error(void)
{
    test_io io;
    rex_transfer *transfer;
    rex_error error;

    memset(&io, 0, sizeof(io));
    fail_error_encoding = 1;
    transfer = open_failed_export(&io);
    fail_error_encoding = 0;
    CHECK(rex_transfer_failed(transfer));
    CHECK(!rex_transfer_finished(transfer));
    CHECK(rex_transfer_flush(transfer, 65536U, 1U, &error) == REX_ERR_NOMEM);
    CHECK(error.code == REX_ERR_NOMEM);
    CHECK(io.sent == 0U);
    rex_transfer_free(transfer);
}

static void test_import_peer_error_encoding_failure(void)
{
    rex_transfer transfer;
    rex_wire_Error error;
    rex_buf body;
    rex_view view;

    memset(&transfer, 0, sizeof(transfer));
    transfer.side = RT_SIDE_IMPORT;
    transfer.phase = RT_PHASE_STREAM;
    rex_buf_init(&transfer.pending_body);
    rex_buf_init(&body);
    memset(&error, 0, sizeof(error));
    error.kind = rt_str("internal");
    error.code = rt_str("internal_error");
    error.message = rt_str("peer failed");
    CHECK(rex_wire_Error_write(&body, &error, 0U, NULL) == REX_OK);
    view.data = body.data;
    view.len = body.len;
    fail_error_encoding = 1;
    CHECK(rt_import_peer_error(&transfer, view, NULL) == REX_OK);
    fail_error_encoding = 0;
    CHECK(rex_transfer_failed(&transfer));
    CHECK(rex_transfer_flush(&transfer, 65536U, 1U, NULL) == REX_ERR_NOMEM);
    CHECK(!rex_transfer_finished(&transfer));
    rex_buf_free(&transfer.pending_body);
    rex_buf_free(&body);
}

static void test_completion_delivery(void)
{
    rex_transfer transfer;
    test_io io;

    memset(&transfer, 0, sizeof(transfer));
    memset(&io, 0, sizeof(io));
    io.blocked = 1;
    transfer.side = RT_SIDE_IMPORT;
    transfer.phase = RT_PHASE_STREAM;
    transfer.io.ctx = &io;
    transfer.io.send = send_frame;
    rex_buf_init(&transfer.pending_body);
    rt_queue_complete(&transfer, 0U, 0U, 0U, 0U, REX_WIRE_DESTINATION_STATE_MERGED);
    CHECK(!rex_transfer_finished(&transfer));
    CHECK(!rex_transfer_failed(&transfer));
    CHECK(rex_transfer_flush(&transfer, 65536U, 1U, NULL) == REX_OK);
    CHECK(io.sent == 0U);
    io.blocked = 0;
    CHECK(rex_transfer_flush(&transfer, 65536U, 3U, NULL) == REX_OK);
    CHECK(io.sent == 1U);
    CHECK(io.kind == REX_MSG_TRANSFER_COMPLETE);
    CHECK(rex_transfer_finished(&transfer));
    CHECK(!rex_transfer_failed(&transfer));
    rex_transfer_abort(&transfer);
    CHECK(transfer.outcome == RT_OUTCOME_COMPLETE);
    rex_buf_free(&transfer.pending_body);
}

static void test_peer_failure_during_completion(void)
{
    unsigned importing;

    for (importing = 0U; importing < 2U; ++importing) {
        rex_transfer transfer;
        test_io io;
        rex_wire_Error error;
        rex_buf body;
        rex_buf input;
        rex_view view;

        memset(&transfer, 0, sizeof(transfer));
        memset(&io, 0, sizeof(io));
        memset(&error, 0, sizeof(error));
        transfer.side = importing ? RT_SIDE_IMPORT : RT_SIDE_EXPORT;
        transfer.phase = RT_PHASE_STREAM;
        transfer.io.ctx = &io;
        transfer.io.send = send_frame;
        rex_buf_init(&transfer.pending_body);
        rex_buf_init(&body);
        rex_buf_init(&input);
        rt_queue_complete(&transfer, 0U, 0U, 0U, 0U,
            REX_WIRE_DESTINATION_STATE_MERGED);
        error.kind = rt_str("internal");
        error.code = rt_str("internal_error");
        error.message = rt_str("peer failed");
        CHECK(rex_wire_Error_write(&body, &error, 0U, NULL) == REX_OK);
        view.data = body.data;
        view.len = body.len;
        CHECK(rex_envelope_encode(&input, REX_MSG_ERROR, view, NULL) == REX_OK);
        CHECK(rex_transfer_process(&transfer, &input, 4U, 1U, NULL) == REX_OK);
        CHECK(input.len == 0U);
        CHECK(rex_transfer_failed(&transfer));
        CHECK(rex_transfer_flush(&transfer, 65536U, 2U, NULL) == REX_OK);
        CHECK(rex_transfer_finished(&transfer));
        CHECK(rex_transfer_failed(&transfer));
        /* Import replies with its partial snapshot; Export stops sending. */
        CHECK(io.sent == importing);
        if (importing)
            CHECK(io.kind == REX_MSG_ERROR);
        rex_buf_free(&transfer.pending_body);
        rex_buf_free(&body);
        rex_buf_free(&input);
    }
}

static void test_completion_timeout(void)
{
    rex_transfer transfer;
    test_io io;
    rex_wire_Error error;
    rex_arena arena;
    rex_view body;

    memset(&transfer, 0, sizeof(transfer));
    memset(&io, 0, sizeof(io));
    transfer.side = RT_SIDE_IMPORT;
    transfer.phase = RT_PHASE_STREAM;
    transfer.io.ctx = &io;
    transfer.io.send = send_frame;
    transfer.deadline_ms = 100U;
    rex_buf_init(&transfer.pending_body);
    rt_queue_complete(&transfer, 0U, 0U, 0U, 0U, REX_WIRE_DESTINATION_STATE_MERGED);
    CHECK(rex_transfer_expire(&transfer, 99U, NULL) == REX_OK);
    CHECK(!rex_transfer_failed(&transfer));
    CHECK(rex_transfer_expire(&transfer, 100U, NULL) == REX_OK);
    CHECK(rex_transfer_failed(&transfer));
    CHECK(!rex_transfer_finished(&transfer));
    rex_arena_init(&arena);
    body.data = transfer.pending_body.data;
    body.len = transfer.pending_body.len;
    CHECK(rex_wire_Error_decode(body, &error, &arena, 0U, NULL) == REX_OK);
    CHECK(error.code.len == strlen("request_timeout"));
    CHECK(memcmp(error.code.data, "request_timeout", error.code.len) == 0);
    rex_arena_reset(&arena);
    CHECK(rex_transfer_flush(&transfer, 65536U, 100U, NULL) == REX_OK);
    CHECK(io.sent == 1U);
    CHECK(io.kind == REX_MSG_ERROR);
    CHECK(rex_transfer_finished(&transfer));
    CHECK(rex_transfer_failed(&transfer));
    rex_buf_free(&transfer.pending_body);
}

int main(void)
{
    test_error_delivery();
    test_unsendable_error();
    test_import_peer_error_encoding_failure();
    test_completion_delivery();
    test_peer_failure_during_completion();
    test_completion_timeout();
    puts("transfer tests passed");
    return 0;
}
