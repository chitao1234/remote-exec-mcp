#include "transfer_fixture.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rex/rex_envelope.h"
#include "rex/rex_fs.h"
#include "rex/rex_fs_test.h"
#include "rex/rex_platform.h"
#include "rex/rex_time_raw.h"
#include "rex/rex_transfer_test.h"
#include "rex/rex_wire_test.h"

void tf_reset_faults(void)
{
    rex_fs_test_transfer_reset();
    rex_fs_test_fail_close_dir(0);
    rex_transfer_test_reset();
    rex_arena_test_fail_alloc(0);
    rex_buf_test_fail_alloc(0);
}

void tf_begin_file_import(tf_peer *peer, const char *path, rex_u64 size)
{
    tf_import(peer, path, REX_WIRE_TRANSFER_OVERWRITE_FAIL, 1U, REX_WIRE_ROOT_KIND_FILE);
    CHECK(!rex_transfer_failed(peer->transfer));
    CHECK(tf_start_root(peer, 0U) == REX_OK);
    CHECK(tf_entry(peer, 0U, "", REX_WIRE_ENTRY_KIND_FILE, size) == REX_OK);
}

rex_wire_ErrorReply tf_source_error(void)
{
    rex_wire_ErrorReply error;
    memset(&error, 0, sizeof(error));
    error.kind = tf_str("future_source_kind");
    error.code = tf_str("future_source_error");
    error.message = tf_str("original source failure");
    error.retryable = REX_TRUE;
    error.has_retry_after_ms = REX_TRUE;
    error.retry_after_ms = 77U;
    error.has_operation = REX_TRUE;
    error.operation = tf_str("source-read");
    error.has_target = REX_TRUE;
    error.target = tf_str("original-target");
    error.has_system = REX_TRUE;
    error.system.kind = tf_str("future_system_kind");
    error.system.has_os_code = REX_TRUE;
    error.system.os_code = 123;
    error.system.has_endpoint = REX_TRUE;
    error.system.endpoint = tf_str("source-endpoint");
    return error;
}

void tf_check_failed(const char *file, unsigned line, const char *condition)
{
    fprintf(stderr, "FAIL %s:%u: %s\n", file, line, condition);
    exit(1);
}

rex_str tf_str(const char *text)
{
    rex_str value;
    value.data = (char *)text;
    value.len = strlen(text);
    return value;
}

int tf_text_is(rex_str text, const char *expected)
{
    return text.len == strlen(expected) && memcmp(text.data, expected, text.len) == 0;
}

int tf_path_is(rex_str text, const char *expected)
{
    char left[1024], right[1024];
    rex_size index;

    if (text.len >= sizeof(left) || strlen(expected) >= sizeof(right))
        return 0;
    memcpy(left, text.data, text.len);
    left[text.len] = '\0';
    strcpy(right, expected);
    for (index = 0U; left[index] != '\0'; ++index)
        if (left[index] == '\\')
            left[index] = '/';
    for (index = 0U; right[index] != '\0'; ++index)
        if (right[index] == '\\')
            right[index] = '/';
    return rex_fs_name_equal(left, right);
}

int tf_details_contain(rex_extensions details, const char *text)
{
    rex_size index, len = strlen(text);
    for (index = 0U; index + len <= details.len; ++index)
        if (memcmp(details.data + index, text, len) == 0)
            return 1;
    return 0;
}

static rex_result tf_send(
    void *ctx,
    rex_u32 stream,
    rex_message_kind kind,
    const void *data,
    rex_size len,
    rex_error *err
)
{
    tf_peer *peer = (tf_peer *)ctx;
    tf_frame *frame;

    REX_UNUSED(err);
    CHECK(stream == 1U);
    if (peer->blocked)
        return REX_ERR_AGAIN;
    if (peer->send_result != REX_OK)
        return peer->send_result;
    CHECK(peer->count < REX_ARRAY_SIZE(peer->frames));
    CHECK(len <= peer->bytes.cap - peer->bytes.len);
    frame = &peer->frames[peer->count++];
    frame->kind = kind;
    frame->offset = peer->bytes.len;
    frame->len = len;
    if (len != 0U)
        memcpy(peer->bytes.data + peer->bytes.len, data, len);
    peer->bytes.len += len;
    if (peer->after_frame != NULL)
        peer->after_frame(peer->frame_ctx, kind);
    return REX_OK;
}

static rex_u32 tf_window(void *ctx, rex_u32 stream)
{
    CHECK(stream == 1U);
    return ((tf_peer *)ctx)->window;
}

void tf_peer_init(tf_peer *peer)
{
    memset(peer, 0, sizeof(*peer));
    peer->window = 1024U * 1024U;
    peer->limits.max_path_bytes = 4095U;
    peer->limits.max_entries = 64U;
    peer->limits.max_archive_bytes = peer->limits.max_entry_bytes = 1024U * 1024U;
    peer->limits.max_envelope_bytes = 1024U * 1024U;
    rex_buf_init(&peer->bytes);
    /* Capture never allocates while the operation's allocation faults are armed. */
    CHECK(rex_buf_reserve(&peer->bytes, 256U * 1024U, NULL) == REX_OK);
}

void tf_peer_free(tf_peer *peer)
{
    rex_transfer_free(peer->transfer);
    rex_buf_free(&peer->bytes);
    peer->transfer = NULL;
}

unsigned tf_count(const tf_peer *peer, rex_message_kind kind)
{
    unsigned index, count = 0U;
    for (index = 0U; index < peer->count; ++index)
        if (peer->frames[index].kind == kind)
            ++count;
    return count;
}

rex_view tf_last(const tf_peer *peer, rex_message_kind kind)
{
    unsigned index = peer->count;
    rex_view view;

    while (index != 0U) {
        const tf_frame *frame = &peer->frames[--index];
        if (frame->kind == kind) {
            view.data = peer->bytes.data + frame->offset;
            view.len = frame->len;
            return view;
        }
    }
    tf_check_failed(__FILE__, __LINE__, "expected frame was not delivered");
    view.data = NULL;
    view.len = 0U;
    return view;
}

static rex_transfer_io tf_io(tf_peer *peer)
{
    rex_transfer_io io;
    io.ctx = peer;
    io.send = tf_send;
    io.window = tf_window;
    return io;
}

rex_result tf_open_import(tf_peer *peer, const rex_wire_ImportOpen *open)
{
    rex_transfer_io io = tf_io(peer);
    return rex_transfer_import_open(
        &peer->transfer,
        &io,
        1U,
        peer->minor,
        "daemon",
        "instance",
        open,
        &peer->limits,
        NULL
    );
}

rex_result tf_open_export(tf_peer *peer, const rex_wire_ExportOpen *open)
{
    rex_transfer_io io = tf_io(peer);
    return rex_transfer_export_open(
        &peer->transfer,
        &io,
        1U,
        peer->minor,
        "daemon",
        "instance",
        open,
        &peer->limits,
        NULL
    );
}

static void copy_name(char *out, rex_str text)
{
    CHECK(text.len < 256U);
    memcpy(out, text.data, text.len);
    out[text.len] = '\0';
}

void tf_read_accept(tf_peer *peer, rex_wire_TransferAccept *accept, rex_arena *arena)
{
    unsigned index;
    CHECK(
        rex_wire_TransferAccept_decode(
            tf_last(peer, REX_MSG_TRANSFER_ACCEPT),
            accept,
            arena,
            peer->minor,
            NULL
        )
        == REX_OK
    );
    CHECK(accept->root_plan.count <= REX_ARRAY_SIZE(peer->root_names));
    peer->roots = (unsigned)accept->root_plan.count;
    for (index = 0U; index < peer->roots; ++index)
        copy_name(peer->root_names[index], ((rex_str *)accept->root_plan.items)[index]);
}

void tf_import(
    tf_peer *peer,
    const char *destination,
    rex_wire_TransferOverwrite overwrite,
    unsigned roots,
    rex_wire_RootKind kind
)
{
    rex_wire_ImportOpen open;
    rex_wire_Root items[2];
    rex_wire_TransferAccept accept;
    rex_arena arena;
    unsigned index;

    CHECK(roots == 1U || roots == 2U);
    memset(items, 0, sizeof(items));
    for (index = 0U; index < roots; ++index) {
        items[index].name = tf_str(index == 0U ? "first" : "second");
        items[index].kind = kind;
    }
    memset(&open, 0, sizeof(open));
    open.transfer_id = tf_str("transfer-test");
    open.destination = tf_str(destination);
    open.mode = roots == 1U ? REX_WIRE_TRANSFER_MODE_EXACT : REX_WIRE_TRANSFER_MODE_INTO_DIRECTORY;
    open.overwrite = overwrite;
    open.create_parent = REX_TRUE;
    open.roots.items = items;
    open.roots.count = roots;
    open.source_endpoint_id = tf_str("other/instance");
    open.compression = REX_WIRE_TRANSFER_COMPRESSION_NONE;
    CHECK(tf_open_import(peer, &open) == REX_OK);
    CHECK(tf_flush(peer) == REX_OK);
    if (rex_transfer_failed(peer->transfer))
        return;
    rex_arena_init(&arena);
    tf_read_accept(peer, &accept, &arena);
    CHECK(accept.root_plan.count == roots);
    rex_arena_reset(&arena);
}

void tf_export(tf_peer *peer, const char *source)
{
    rex_wire_ExportOpen open;
    rex_wire_Roots roots;
    rex_str item = tf_str(source);
    rex_arena arena;

    memset(&open, 0, sizeof(open));
    open.sources.items = &item;
    open.sources.count = 1U;
    open.compression = REX_WIRE_TRANSFER_COMPRESSION_NONE;
    CHECK(tf_open_export(peer, &open) == REX_OK);
    CHECK(tf_flush(peer) == REX_OK);
    if (rex_transfer_failed(peer->transfer))
        return;
    rex_arena_init(&arena);
    CHECK(
        rex_wire_Roots_decode(tf_last(peer, REX_MSG_ROOTS), &roots, &arena, peer->minor, NULL)
        == REX_OK
    );
    CHECK(roots.roots.count == 1U);
    peer->roots = 1U;
    copy_name(peer->root_names[0], ((rex_wire_Root *)roots.roots.items)[0].name);
    rex_arena_reset(&arena);
}

void tf_accept_export(tf_peer *peer)
{
    rex_wire_TransferAccept accept;
    rex_str name = tf_str(peer->root_names[0]);
    rex_buf body;

    memset(&accept, 0, sizeof(accept));
    accept.destination_mode = REX_WIRE_TRANSFER_MODE_EXACT;
    accept.resolved_destination = tf_str("destination");
    accept.root_plan.items = &name;
    accept.root_plan.count = 1U;
    accept.compression = REX_WIRE_TRANSFER_COMPRESSION_NONE;
    rex_buf_init(&body);
    CHECK(rex_wire_TransferAccept_write(&body, &accept, peer->minor, NULL) == REX_OK);
    CHECK(tf_process_body(peer, REX_MSG_TRANSFER_ACCEPT, &body) == REX_OK);
    rex_buf_free(&body);
}

rex_result tf_flush(tf_peer *peer)
{
    rex_bool made_progress = REX_FALSE;

    return rex_transfer_flush(peer->transfer, 65536U, rex_time_from_ms(1U), &made_progress, NULL);
}

void tf_drain(tf_peer *peer)
{
    unsigned round;
    for (round = 0U; round < 128U && !rex_transfer_finished(peer->transfer); ++round)
        CHECK(tf_flush(peer) == REX_OK);
    CHECK(rex_transfer_finished(peer->transfer));
}

rex_result tf_process_body(tf_peer *peer, rex_message_kind kind, const rex_buf *body)
{
    rex_buf input;
    rex_view view;
    rex_result result;
    unsigned turn;

    view.data = body->data;
    view.len = body->len;
    rex_buf_init(&input);
    CHECK(rex_envelope_encode(&input, kind, view, NULL) == REX_OK);
    result = REX_OK;
    for (turn = 0U; turn < 4096U && input.len != 0U; ++turn) {
        rex_bool made_progress = REX_FALSE;

        result = rex_transfer_process(
            peer->transfer,
            &input,
            4U,
            rex_time_from_ms(1U),
            &made_progress,
            NULL
        );
        if (result != REX_OK || input.len == 0U)
            break;
        if (!made_progress)
            break;
    }
    rex_buf_free(&input);
    return result;
}

rex_result tf_start_root(tf_peer *peer, unsigned index)
{
    rex_wire_RootStart start;
    rex_buf body;
    rex_result result;

    CHECK(index < peer->roots);
    memset(&start, 0, sizeof(start));
    start.root_index = index;
    start.name = tf_str(peer->root_names[index]);
    rex_buf_init(&body);
    CHECK(rex_wire_RootStart_write(&body, &start, peer->minor, NULL) == REX_OK);
    result = tf_process_body(peer, REX_MSG_ROOT_START, &body);
    rex_buf_free(&body);
    return result;
}

rex_result
tf_entry(tf_peer *peer, unsigned root, const char *relative, rex_wire_EntryKind kind, rex_u64 size)
{
    rex_wire_EntryStart entry;
    rex_buf body;
    rex_result result;

    memset(&entry, 0, sizeof(entry));
    entry.root_index = root;
    entry.rel_path = tf_str(relative);
    entry.kind = kind;
    entry.size = size;
    rex_buf_init(&body);
    CHECK(rex_wire_EntryStart_write(&body, &entry, peer->minor, NULL) == REX_OK);
    result = tf_process_body(peer, REX_MSG_ENTRY_START, &body);
    rex_buf_free(&body);
    return result;
}

rex_result tf_data(tf_peer *peer, const char *text)
{
    rex_buf body;
    body.base = body.data = (rex_u8 *)text;
    body.len = body.cap = strlen(text);
    return tf_process_body(peer, REX_MSG_RAW_DATA, &body);
}

rex_result tf_end_entry(tf_peer *peer)
{
    rex_wire_EntryEnd end;
    rex_buf body;
    rex_result result;

    memset(&end, 0, sizeof(end));
    rex_buf_init(&body);
    CHECK(rex_wire_EntryEnd_write(&body, &end, peer->minor, NULL) == REX_OK);
    result = tf_process_body(peer, REX_MSG_ENTRY_END, &body);
    rex_buf_free(&body);
    return result;
}

rex_result tf_complete(tf_peer *peer)
{
    rex_wire_TransferComplete complete;
    rex_buf body;
    rex_result result;

    memset(&complete, 0, sizeof(complete));
    complete.destination_state = REX_WIRE_DESTINATION_STATE_CREATED;
    rex_buf_init(&body);
    CHECK(rex_wire_TransferComplete_write(&body, &complete, peer->minor, NULL) == REX_OK);
    result = tf_process_body(peer, REX_MSG_TRANSFER_COMPLETE, &body);
    rex_buf_free(&body);
    return result;
}

rex_result tf_peer_error(tf_peer *peer, const rex_wire_ErrorReply *error)
{
    rex_buf body;
    rex_result result;

    rex_buf_init(&body);
    CHECK(rex_wire_ErrorReply_write(&body, error, peer->minor, NULL) == REX_OK);
    result = tf_process_body(peer, REX_MSG_ERROR, &body);
    rex_buf_free(&body);
    return result;
}

void tf_error(tf_peer *peer, const char *code, rex_wire_ErrorReply *error, rex_arena *arena)
{
    tf_drain(peer);
    CHECK(rex_transfer_failed(peer->transfer));
    CHECK(
        rex_wire_ErrorReply_decode(tf_last(peer, REX_MSG_ERROR), error, arena, peer->minor, NULL)
        == REX_OK
    );
    if (!tf_text_is(error->code, code))
        fprintf(stderr, "expected %s, got %.*s\n", code, (int)error->code.len, error->code.data);
    CHECK(tf_text_is(error->code, code));
    CHECK(tf_count(peer, REX_MSG_ERROR) == 1U);
    CHECK(tf_count(peer, REX_MSG_TRANSFER_COMPLETE) == 0U);
}

void tf_summary(tf_peer *peer, rex_wire_TransferComplete *complete, rex_arena *arena)
{
    tf_drain(peer);
    CHECK(!rex_transfer_failed(peer->transfer));
    CHECK(
        rex_wire_TransferComplete_decode(
            tf_last(peer, REX_MSG_TRANSFER_COMPLETE),
            complete,
            arena,
            peer->minor,
            NULL
        )
        == REX_OK
    );
    CHECK(tf_count(peer, REX_MSG_TRANSFER_COMPLETE) == 1U);
    CHECK(tf_count(peer, REX_MSG_ERROR) == 0U);
}

const rex_wire_TransferComplete *
tf_partial(const rex_wire_ErrorReply *error, rex_wire_DestinationState state, rex_size committed)
{
    const rex_wire_TransferComplete *partial;
    CHECK(error->has_transfer_result);
    CHECK(error->transfer_result.outcome.kind == REX_WIRE_TRANSFER_OUTCOME_KIND_SNAPSHOT);
    partial = &error->transfer_result.outcome.value.as_snapshot;
    CHECK(partial->destination_state == state);
    CHECK(partial->committed_roots.count == committed);
    return partial;
}

void tf_tempdir(char *path, rex_size capacity)
{
    static unsigned counter;
    char base[512];
    unsigned attempt;

    CHECK(rex_fs_realpath(".", base, sizeof(base), NULL) == REX_OK);
    for (attempt = 0U; attempt < 100U; ++attempt) {
        int len = snprintf(path, (size_t)capacity, "%s/rex-fs-%u", base, counter++);
        CHECK(len > 0 && (rex_size)len < capacity);
        if (rex_fs_mkdir(path, 0755U, NULL) == REX_OK)
            return;
    }
    tf_check_failed(__FILE__, __LINE__, "could not create fixture directory");
}

void tf_write_file(const char *path, const char *text)
{
    rex_fs_file *file = NULL;
    rex_size written = 0U, len = strlen(text);
    CHECK(rex_fs_open_write(path, &file, NULL) == REX_OK);
    CHECK(rex_fs_write(file, text, len, &written, NULL) == REX_OK && written == len);
    CHECK(rex_fs_close_file(file, NULL) == REX_OK);
}

void tf_read_file(const char *path, char *data, rex_size capacity, rex_size *got)
{
    rex_fs_file *file = NULL;
    CHECK(rex_fs_open_read(path, &file, NULL) == REX_OK);
    CHECK(rex_fs_read(file, data, capacity, got, NULL) == REX_OK);
    CHECK(rex_fs_close_file(file, NULL) == REX_OK);
}

int tf_exists(const char *path)
{
    rex_fs_meta meta;
    return rex_fs_lstat(path, &meta, NULL) == REX_OK;
}

void tf_mkdir(const char *path)
{
    CHECK(rex_fs_mkdir(path, 0755U, NULL) == REX_OK);
}

void tf_remove_tree(const char *path)
{
    rex_fs_meta meta;
    rex_fs_dir *dir = NULL;
    char name[512], child[1024];
    int has_entry;

    if (!tf_exists(path))
        return;
    CHECK(rex_fs_lstat(path, &meta, NULL) == REX_OK);
    if (meta.kind != REX_FS_KIND_DIRECTORY) {
        CHECK(rex_fs_unlink(path, NULL) == REX_OK);
        return;
    }
    CHECK(rex_fs_opendir(path, &dir, NULL) == REX_OK);
    for (;;) {
        int len;
        CHECK(rex_fs_readdir(dir, name, sizeof(name), &meta, &has_entry, NULL) == REX_OK);
        if (!has_entry)
            break;
        len = snprintf(child, sizeof(child), "%s/%s", path, name);
        CHECK(len > 0 && (rex_size)len < sizeof(child));
        tf_remove_tree(child);
    }
    CHECK(rex_fs_close_dir(dir, NULL) == REX_OK);
    CHECK(rex_fs_rmdir(path, NULL) == REX_OK);
}

int tf_has_symlinks(void)
{
#if defined(REX_PLATFORM_OS2)
    return 0;
#else
    return 1;
#endif
}
