#define _XOPEN_SOURCE 700
#include <unistd.h>
#include <sys/stat.h>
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
    CHECK(rex_transfer_export_open(&transfer, &io, 1U, 0U, "daemon", "instance",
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


static rex_transfer *import_destination(
    const char *destination,
    unsigned policy,
    rex_wire_TransferOverwrite overwrite,
    rex_wire_TransferMode mode,
    rex_wire_RootKind root_kind
)
{
    rex_transfer *transfer = NULL;
    rex_transfer_io io;
    rex_transfer_limits limits;
    rex_wire_ImportOpen open;
    rex_wire_Root root;

    memset(&io, 0, sizeof(io));
    io.send = send_frame;
    memset(&limits, 0, sizeof(limits));
    limits.max_path_bytes = 4095U;
    limits.max_entries = 64U;
    limits.max_archive_bytes = limits.max_entry_bytes = 1024U * 1024U;
    limits.max_envelope_bytes = 1024U * 1024U;
    memset(&open, 0, sizeof(open));
    memset(&root, 0, sizeof(root));
    root.name = rt_str("source");
    root.kind = root_kind;
    open.transfer_id = rt_str("symlink-test");
    open.destination = rt_str(destination);
    open.mode = mode;
    open.overwrite = overwrite;
    open.create_parent = REX_TRUE;
    open.roots.items = &root;
    open.roots.count = 1U;
    open.source_endpoint_id = rt_str("other/instance");
    open.compression = REX_WIRE_TRANSFER_COMPRESSION_NONE;
    open.has_destination_symlink_mode = policy != 0U;
    open.destination_symlink_mode = policy;
    CHECK(rex_transfer_import_open(&transfer, &io, 1U, policy == 0U ? 0U : 1U,
        "daemon", "instance", &open, &limits, NULL) == REX_OK);
    CHECK(transfer != NULL);
    return transfer;
}

static void check_import_error(rex_transfer *transfer, const char *code)
{
    rex_wire_Error error;
    rex_arena arena;
    rex_view body;

    CHECK(rex_transfer_failed(transfer));
    CHECK(transfer->pending_kind == REX_MSG_ERROR);
    rex_arena_init(&arena);
    body.data = transfer->pending_body.data;
    body.len = transfer->pending_body.len;
    CHECK(rex_wire_Error_decode(body, &error, &arena, transfer->protocol_minor, NULL) == REX_OK);
    CHECK(error.code.len == strlen(code));
    CHECK(memcmp(error.code.data, code, error.code.len) == 0);
    CHECK(!transfer->work.import.destination_changed);
    CHECK(transfer->bytes == 0U && transfer->work.import.committed_count == 0U);
    rex_arena_reset(&arena);
}

static void test_destination_symlink_policy(void)
{
    char directory[] = "/tmp/c89-import-XXXXXX";
    char target[256];
    char link[256];
    char fifo[256];
    rex_fs_meta meta;
    rex_wire_RootStart start;
    rex_wire_EntryStart entry;
    rex_transfer *transfer;
    FILE *file;
    char data[8];
    unsigned policy;
    unsigned overwrite;
    unsigned dangling;

    CHECK(mkdtemp(directory) != NULL);
    snprintf(target, sizeof(target), "%s/actual", directory);
    snprintf(link, sizeof(link), "%s/link", directory);
    snprintf(fifo, sizeof(fifo), "%s/fifo", directory);
    for (policy = 0U; policy <= 2U; ++policy) {
        for (overwrite = 1U; overwrite <= 3U; ++overwrite) {
            for (dangling = 0U; dangling < 2U; ++dangling) {
                if (!dangling) {
                    file = fopen(target, "wb");
                    CHECK(file != NULL && fwrite("old", 1U, 3U, file) == 3U);
                    CHECK(fclose(file) == 0);
                }
                CHECK(symlink("actual", link) == 0);
                transfer = import_destination(link, policy, overwrite,
                    REX_WIRE_TRANSFER_MODE_EXACT, REX_WIRE_ROOT_KIND_FILE);
                if (policy == REX_WIRE_TRANSFER_DESTINATION_SYMLINK_MODE_FOLLOW
                    && (overwrite == REX_WIRE_TRANSFER_OVERWRITE_FAIL || dangling)) {
                    check_import_error(transfer, overwrite == REX_WIRE_TRANSFER_OVERWRITE_FAIL
                        ? "transfer_destination_exists" : "transfer_destination_unsupported");
                } else {
                    CHECK(!rex_transfer_failed(transfer));
                    CHECK(strcmp(transfer->root_plan[0], policy == 1U ? "actual" : "link") == 0);
                    memset(&start, 0, sizeof(start));
                    start.name = rt_str(transfer->root_plan[0]);
                    CHECK(rt_import_root_start(transfer, &start) == REX_OK);
                    memset(&entry, 0, sizeof(entry));
                    entry.rel_path = rt_str("");
                    entry.kind = REX_WIRE_ENTRY_KIND_FILE;
                    entry.size = 3U;
                    CHECK(rt_import_begin_entry(transfer, &entry) == REX_OK);
                    if (overwrite == REX_WIRE_TRANSFER_OVERWRITE_FAIL) {
                        check_import_error(transfer, "transfer_destination_exists");
                    } else {
                        rex_view body;
                        body.data = (const rex_u8 *)"new";
                        body.len = 3U;
                        CHECK(rt_import_write_data(transfer, body) == REX_OK);
                        CHECK(rt_import_end_entry(transfer) == REX_OK);
                        CHECK(!rex_transfer_failed(transfer));
                        file = fopen(link, "rb");
                        CHECK(file != NULL && fread(data, 1U, sizeof(data), file) == 3U);
                        CHECK(fclose(file) == 0 && memcmp(data, "new", 3U) == 0);
                    }
                }
                CHECK(rex_fs_lstat(link, &meta, NULL) == REX_OK);
                CHECK((meta.kind == REX_FS_KIND_SYMLINK)
                    == (policy == 1U || overwrite == REX_WIRE_TRANSFER_OVERWRITE_FAIL));
                if (!dangling) {
                    file = fopen(target, "rb");
                    CHECK(file != NULL && fread(data, 1U, sizeof(data), file) == 3U);
                    CHECK(fclose(file) == 0);
                    CHECK(memcmp(data, policy == 1U && overwrite != 1U ? "new" : "old", 3U) == 0);
                    CHECK(unlink(target) == 0);
                } else {
                    CHECK(access(target, F_OK) != 0);
                }
                rex_transfer_free(transfer);
                CHECK(unlink(link) == 0);
            }
        }
    }

    file = fopen(target, "wb");
    CHECK(file != NULL && fclose(file) == 0);
    CHECK(symlink("actual", link) == 0);
    transfer = import_destination(link, 1U, REX_WIRE_TRANSFER_OVERWRITE_REPLACE,
        REX_WIRE_TRANSFER_MODE_AUTO, REX_WIRE_ROOT_KIND_DIRECTORY);
    check_import_error(transfer, "transfer_destination_unsupported");
    rex_transfer_free(transfer);
    transfer = import_destination(link, 1U, REX_WIRE_TRANSFER_OVERWRITE_MERGE,
        REX_WIRE_TRANSFER_MODE_INTO_DIRECTORY, REX_WIRE_ROOT_KIND_FILE);
    check_import_error(transfer, "transfer_destination_unsupported");
    rex_transfer_free(transfer);
    CHECK(unlink(link) == 0 && unlink(target) == 0);
    CHECK(mkdir(target, 0700) == 0 && symlink("actual", link) == 0);
    transfer = import_destination(link, 1U, REX_WIRE_TRANSFER_OVERWRITE_MERGE,
        REX_WIRE_TRANSFER_MODE_AUTO, REX_WIRE_ROOT_KIND_DIRECTORY);
    CHECK(!rex_transfer_failed(transfer));
    CHECK(transfer->work.import.dest_mode == REX_WIRE_TRANSFER_MODE_INTO_DIRECTORY);
    CHECK(strcmp(transfer->root_plan[0], "source") == 0);
    rex_transfer_free(transfer);
    transfer = import_destination(link, 2U, REX_WIRE_TRANSFER_OVERWRITE_MERGE,
        REX_WIRE_TRANSFER_MODE_INTO_DIRECTORY, REX_WIRE_ROOT_KIND_FILE);
    check_import_error(transfer, "transfer_destination_unsupported");
    rex_transfer_free(transfer);
    CHECK(unlink(link) == 0 && rmdir(target) == 0);
    CHECK(mkfifo(fifo, 0600) == 0);
    CHECK(symlink("fifo", link) == 0);
    transfer = import_destination(link, 1U, REX_WIRE_TRANSFER_OVERWRITE_MERGE,
        REX_WIRE_TRANSFER_MODE_AUTO, REX_WIRE_ROOT_KIND_FILE);
    check_import_error(transfer, "transfer_destination_unsupported");
    rex_transfer_free(transfer);
    CHECK(unlink(link) == 0 && unlink(fifo) == 0);
    CHECK(symlink("link", link) == 0);
    transfer = import_destination(link, 1U, REX_WIRE_TRANSFER_OVERWRITE_MERGE,
        REX_WIRE_TRANSFER_MODE_AUTO, REX_WIRE_ROOT_KIND_FILE);
    check_import_error(transfer, "transfer_destination_unsupported");
    rex_transfer_free(transfer);
    CHECK(unlink(link) == 0);
    CHECK(rmdir(directory) == 0);
}


static void test_import_does_not_traverse_inner_symlink(void)
{
    char directory[] = "/tmp/c89-inner-link-XXXXXX";
    char root[256];
    char outside[256];
    char subdir[256];
    char link[256];
    char escaped[256];
    rex_transfer *transfer;
    rex_wire_RootStart start;
    rex_wire_EntryStart entry;

    CHECK(mkdtemp(directory) != NULL);
    snprintf(root, sizeof(root), "%s/root", directory);
    snprintf(outside, sizeof(outside), "%s/outside", directory);
    snprintf(subdir, sizeof(subdir), "%s/outside/sub", directory);
    snprintf(link, sizeof(link), "%s/root/link", directory);
    snprintf(escaped, sizeof(escaped), "%s/outside/sub/file", directory);
    CHECK(mkdir(root, 0700) == 0 && mkdir(outside, 0700) == 0 && mkdir(subdir, 0700) == 0);
    CHECK(symlink("../outside", link) == 0);
    transfer = import_destination(root, 1U, REX_WIRE_TRANSFER_OVERWRITE_MERGE,
        REX_WIRE_TRANSFER_MODE_EXACT, REX_WIRE_ROOT_KIND_DIRECTORY);
    CHECK(!rex_transfer_failed(transfer));
    memset(&start, 0, sizeof(start));
    start.name = rt_str(transfer->root_plan[0]);
    CHECK(rt_import_root_start(transfer, &start) == REX_OK);
    memset(&entry, 0, sizeof(entry));
    entry.rel_path = rt_str("link/sub/file");
    entry.kind = REX_WIRE_ENTRY_KIND_FILE;
    entry.size = 3U;
    CHECK(rt_import_begin_entry(transfer, &entry) == REX_OK);
    check_import_error(transfer, "bad_request");
    CHECK(access(escaped, F_OK) != 0);
    rex_transfer_free(transfer);
    CHECK(unlink(link) == 0 && rmdir(subdir) == 0 && rmdir(outside) == 0
        && rmdir(root) == 0 && rmdir(directory) == 0);
}

static void test_resolve_destination_entry(void)
{
    char directory[] = "/tmp/c89-entry-XXXXXX";
    char target[256];
    char parent[256];
    char link[256];
    char path[512];
    char resolved[512];
    char expected[512];

    CHECK(mkdtemp(directory) != NULL);
    snprintf(parent, sizeof(parent), "%s/actual", directory);
    CHECK(mkdir(parent, 0700) == 0);
    snprintf(target, sizeof(target), "%s/actual/nested", directory);
    CHECK(mkdir(target, 0700) == 0);
    snprintf(link, sizeof(link), "%s/link", directory);
    CHECK(symlink("actual/nested", link) == 0);
    snprintf(path, sizeof(path), "%s/link/../missing", directory);
    snprintf(expected, sizeof(expected), "%s/missing", parent);
    CHECK(rex_fs_resolve_entry(path, resolved, sizeof(resolved), NULL) == REX_OK);
    CHECK(strcmp(resolved, expected) == 0);
    snprintf(path, sizeof(path), "%s/link/missing/../leaf", directory);
    snprintf(expected, sizeof(expected), "%s/leaf", target);
    CHECK(rex_fs_resolve_entry(path, resolved, sizeof(resolved), NULL) == REX_OK);
    CHECK(strcmp(resolved, expected) == 0);
    snprintf(path, sizeof(path), "%s/missing/../link/leaf", directory);
    CHECK(rex_fs_resolve_entry(path, resolved, sizeof(resolved), NULL) == REX_OK);
    CHECK(strcmp(resolved, expected) == 0);
    CHECK(rex_fs_resolve_absolute(path, resolved, sizeof(resolved), NULL) == REX_OK);
    CHECK(strcmp(resolved, expected) == 0);
    strcpy(resolved, path);
    CHECK(rex_fs_resolve_entry(resolved, resolved, sizeof(resolved), NULL) == REX_OK);
    CHECK(strcmp(resolved, expected) == 0);
    CHECK(rex_fs_resolve_entry(link, resolved, sizeof(resolved), NULL) == REX_OK);
    CHECK(strcmp(resolved, link) == 0);
    CHECK(rex_fs_resolve_absolute("/", resolved, 2U, NULL) == REX_OK);
    CHECK(strcmp(resolved, "/") == 0);
    CHECK(rex_fs_resolve_absolute("/.", resolved, 3U, NULL) == REX_OK);
    CHECK(rex_fs_resolve_entry("/.", resolved, 3U, NULL) == REX_OK);
    CHECK(rex_fs_resolve_absolute("/a", resolved, 3U, NULL) == REX_OK);
    CHECK(strcmp(resolved, "/a") == 0);
    CHECK(rex_fs_resolve_entry("/a", resolved, 3U, NULL) == REX_OK);
    CHECK(strcmp(resolved, "/a") == 0);
    CHECK(rex_fs_resolve_entry("/a", resolved, 2U, NULL) != REX_OK);
    CHECK(unlink(link) == 0 && rmdir(target) == 0
        && rmdir(parent) == 0 && rmdir(directory) == 0);
}

int main(void)
{
    test_error_delivery();
    test_unsendable_error();
    test_import_peer_error_encoding_failure();
    test_completion_delivery();
    test_peer_failure_during_completion();
    test_completion_timeout();
    test_destination_symlink_policy();
    test_resolve_destination_entry();
    test_import_does_not_traverse_inner_symlink();
    puts("transfer tests passed");
    return 0;
}
