#include "../support/runtime_fixture.h"
#include "rex/rex_fs.h"

static rex_fs_file *progress_file(char *path, rex_size capacity);
static exec_stream *progress_transfer_stream(runtime_fixture *fixture);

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

static rex_fs_file *progress_file(char *path, rex_size capacity)
{
    rex_fs_file *file = NULL;
    CHECK(rex_fs_open_write("rxprog.bin", &file, NULL) == REX_OK);
    CHECK(rex_fs_realpath("rxprog.bin", path, capacity, NULL) == REX_OK);
    return file;
}

static void write_bytes(rex_fs_file *file, const void *data, rex_size len)
{
    const rex_u8 *cursor = (const rex_u8 *)data;
    while (len != 0U) {
        rex_size written = 0U;
        CHECK(rex_fs_write(file, cursor, len, &written, NULL) == REX_OK);
        CHECK(written != 0U && written <= len);
        cursor += written;
        len -= written;
    }
}

static rex_size read_bytes(rex_fs_file *file, void *data, rex_size capacity)
{
    rex_size total = 0U;
    while (total < capacity) {
        rex_size got = 0U;
        CHECK(rex_fs_read(file, (rex_u8 *)data + total, capacity - total, &got, NULL) == REX_OK);
        if (got == 0U)
            break;
        total += got;
    }
    return total;
}

static const char *path_leaf(const char *path)
{
    const char *leaf = path;
    for (; *path != '\0'; ++path) {
        if (*path == '/' || *path == '\\')
            leaf = path + 1;
    }
    return leaf;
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
    rex_fs_file *file = progress_file(path, sizeof(path));

    memset(data, 'x', sizeof(data));
    for (index = 0U; index < 64U; ++index)
        write_bytes(file, data, sizeof(data));
    CHECK(rex_fs_close_file(file, NULL) == REX_OK);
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
    name = str_of(path_leaf(path));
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
    captured_stream(&fixture, id, &output);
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
    CHECK(rex_fs_unlink(path, NULL) == REX_OK);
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
    rex_fs_file *file = progress_file(path, sizeof(path));

    CHECK(rex_fs_close_file(file, NULL) == REX_OK);
    CHECK(rex_fs_unlink(path, NULL) == REX_OK);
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
    start.name = str_of(path_leaf(path));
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
    fixture.network->send_allowance = 0U;
    run_until_wait(&fixture);
    CHECK(!rex_transfer_failed(reverse_transfer_find(&fixture.link, stream->id)));
    CHECK(stream->input.len == 1U && stream->input.data[0] == truncated);
    CHECK(fixture.network->output.len == 0U);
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
    CHECK(rex_fs_open_read(path, &file, NULL) == REX_OK);
    CHECK(read_bytes(file, data, sizeof(data)) == 9U);
    CHECK(memcmp(data, "xxxxxxxxx", 9U) == 0);
    CHECK(rex_fs_close_file(file, NULL) == REX_OK);
    rex_buf_free(&body);
    fixture_close(&fixture);
    CHECK(rex_fs_unlink(path, NULL) == REX_OK);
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
    reverse_direct_process_link(&fixture.daemon, &other, &progress, &lost);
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
    rex_fs_file *file = progress_file(path, sizeof(path));

    CHECK(rex_fs_close_file(file, NULL) == REX_OK);
    CHECK(rex_fs_unlink(path, NULL) == REX_OK);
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
    root_start.name = str_of(path_leaf(path));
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
        CHECK(reverse_link_handle_event(&fixture.daemon, &fixture.link, &event, NULL) == REX_OK);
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
    CHECK(rex_fs_open_read(path, &file, NULL) == REX_OK);
    CHECK(read_bytes(file, actual, sizeof(actual)) == 9U * sizeof(raw));
    for (index = 0U; index < 9U; ++index) {
        memset(raw, (int)('a' + index), sizeof(raw));
        CHECK(memcmp(actual + index * sizeof(raw), raw, sizeof(raw)) == 0);
    }
    CHECK(rex_fs_close_file(file, NULL) == REX_OK);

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
    CHECK(
        reverse_link_handle_event(&fixture.daemon, &fixture.link, &event, NULL) == REX_ERR_INVALID
    );
    rex_yamux_event_release(&event);
    CHECK(rejected->input.len == limit);
    CHECK(rex_yamux_recv_window(fixture.link.mux, rejected_id) == config.initial_window - 1U);
    CHECK(!rex_yamux_next_frame(fixture.link.mux, &frame));
    rex_buf_free(&wire);
    rex_buf_free(&requests);
    rex_buf_free(&body);
    fixture_close(&fixture);
    CHECK(rex_fs_unlink(path, NULL) == REX_OK);
}

static const test_case cases[] = {
    {"transfer.transfer_stream_isolation", test_transfer_stream_isolation},
    {"transfer.export_continues_without_input", test_export_continues_without_input},
    {"transfer.cached_import_continues_without_input", test_cached_import_continues_without_input},
    {"transfer.transfer_owner_cleanup", test_transfer_owner_cleanup},
    {"transfer.transfer_data_credit_once", test_transfer_data_credit_once}
};
const test_case_group runtime_transfer_cases = {cases, sizeof(cases) / sizeof(cases[0])};
