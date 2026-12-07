#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "reverse_internal.h"
#include "reverse_link_internal.h"
#include "reverse_transfer_internal.h"

rex_result reverse_transfer_send_link(
    void *ctx,
    rex_u32 stream_id,
    rex_message_kind kind,
    const void *data,
    rex_size len,
    rex_error *err
)
{
    link_state *link = (link_state *)ctx;
    rex_buf envelope;
    rex_size expected;
    rex_size accepted = 0U;
    rex_result result;

    if (link == NULL || link->mux == NULL) {
        rex_error_set(err, REX_ERR_CLOSED, "transfer link is closed");
        return REX_ERR_CLOSED;
    }
    rex_buf_init(&envelope);
    result = rex_envelope_encode(&envelope, kind, view_of(data, len), err);
    expected = envelope.len;
    if (result == REX_OK) {
        result = rex_yamux_write_stream(
            link->mux,
            stream_id,
            envelope.data,
            envelope.len,
            &accepted,
            err
        );
        if (result == REX_OK && accepted != expected) {
            rex_error_set(err, REX_ERR_IO, "yamux accepted a partial transfer message");
            result = REX_ERR_IO;
        }
    }
    rex_buf_free(&envelope);
    return result;
}

rex_u32 reverse_transfer_window_link(void *ctx, rex_u32 stream_id)
{
    link_state *link = (link_state *)ctx;

    if (link == NULL || link->mux == NULL)
        return 0U;
    return rex_yamux_send_window(link->mux, stream_id);
}

void reverse_transfer_abort_slots(link_state *link)
{
    unsigned index;

    if (link == NULL)
        return;
    for (index = 0U; index < REVERSE_MAX_TRANSFERS; ++index) {
        if (link->transfer.slots[index].transfer != NULL) {
            rex_transfer_abort(link->transfer.slots[index].transfer);
            rex_transfer_free(link->transfer.slots[index].transfer);
        }
        link->transfer.slots[index].transfer = NULL;
        link->transfer.slots[index].stream_id = 0U;
    }
    link->transfer.count = 0U;
}

int reverse_transfer_active(const link_state *link)
{
    return link != NULL && link->transfer.count != 0U;
}

rex_transfer *reverse_transfer_find(link_state *link, rex_u32 stream_id)
{
    unsigned index;

    if (link == NULL || stream_id == 0U)
        return NULL;
    for (index = 0U; index < REVERSE_MAX_TRANSFERS; ++index) {
        if (link->transfer.slots[index].transfer != NULL
            && link->transfer.slots[index].stream_id == stream_id)
            return link->transfer.slots[index].transfer;
    }
    return NULL;
}

static rex_result
transfer_finish_slot(link_state *link, unsigned slot, int finish_stream, rex_error *err)
{
    rex_transfer *transfer = link->transfer.slots[slot].transfer;
    rex_u32 stream_id = link->transfer.slots[slot].stream_id;
    rex_result result = REX_OK;

    if (transfer == NULL)
        return REX_OK;
    if (finish_stream && link->mux != NULL && stream_id != 0U)
        result = rex_yamux_finish_stream(link->mux, stream_id, err);
    reverse_link_clear_transfer_stream(link, stream_id);
    rex_transfer_free(transfer);
    link->transfer.slots[slot].transfer = NULL;
    link->transfer.slots[slot].stream_id = 0U;
    if (link->transfer.count > 0U)
        --link->transfer.count;
    return result;
}

rex_result reverse_transfer_abort_stream(link_state *link, rex_u32 stream_id, rex_error *err)
{
    unsigned index;

    for (index = 0U; index < REVERSE_MAX_TRANSFERS; ++index) {
        if (link->transfer.slots[index].transfer != NULL
            && link->transfer.slots[index].stream_id == stream_id)
            return transfer_finish_slot(link, index, 0, err);
    }
    /* Never free a borrowed stream pointer without its owning slot. The
       link owner still tears down every registered transfer on hard errors. */
    rex_error_set(err, REX_ERR_INTERNAL, "transfer stream has no owning slot");
    return REX_ERR_INTERNAL;
}

rex_result reverse_transfer_stream_failed(
    daemon_state *daemon,
    link_state *link,
    rex_u32 stream_id,
    rex_error *err
)
{
    rex_log_line line;
    rex_result result;

    REX_UNUSED(daemon);
    rex_log_begin(&line, REX_LOG_WARN, "transfer", "stream failed");
    rex_log_uint(&line, "stream", stream_id);
    rex_log_str(&line, "message", err != NULL ? err->message : "");
    rex_log_flush(&line);
    /* An operation/encoding/send failure ends this transfer. If even RST
       cannot be queued, leave connection teardown to the link owner. */
    result = rex_yamux_reset_stream(link->mux, stream_id, err);
    {
        rex_result cleanup = reverse_transfer_abort_stream(link, stream_id, err);
        if (cleanup != REX_OK)
            return cleanup;
    }
    return result;
}

rex_result reverse_transfer_process_input(
    daemon_state *daemon,
    link_state *link,
    exec_stream *stream,
    rex_error *err
)
{
    rex_transfer *transfer = reverse_transfer_find(link, stream->id);
    rex_result result;

    if (transfer == NULL) {
        rex_error_set(err, REX_ERR_INTERNAL, "transfer stream has no owning slot");
        return REX_ERR_INTERNAL;
    }
    result = rex_transfer_process(
        transfer,
        &stream->input,
        REVERSE_TRANSFER_FRAMES_PER_TURN,
        rex_time_now(),
        err
    );

    if (result != REX_OK)
        return reverse_transfer_stream_failed(daemon, link, stream->id, err);
    return REX_OK;
}

rex_result reverse_transfer_expire(link_state *link, rex_time now, rex_error *err)
{
    unsigned index;

    if (link == NULL)
        return REX_OK;
    for (index = 0U; index < REVERSE_MAX_TRANSFERS; ++index) {
        rex_transfer *transfer = link->transfer.slots[index].transfer;

        if (transfer != NULL && rex_transfer_expire(transfer, now, err) != REX_OK)
            return REX_ERR_INTERNAL;
    }
    return REX_OK;
}

rex_result reverse_transfer_flush(
    daemon_state *daemon,
    link_state *link,
    rex_bool *made_progress,
    rex_error *err
)
{
    unsigned index;
    rex_time now = rex_time_now();

    *made_progress = REX_FALSE;
    if (link == NULL)
        return REX_OK;
    for (index = 0U; index < REVERSE_MAX_TRANSFERS; ++index) {
        rex_transfer *transfer = link->transfer.slots[index].transfer;
        rex_u32 transfer_stream = link->transfer.slots[index].stream_id;
        rex_result result;

        if (transfer == NULL)
            continue;
        /* Input removes a reset mux stream before its RESET event is
           dispatched. Do not send pending transfer frames in that gap. */
        if (!rex_yamux_has_stream(link->mux, link->transfer.slots[index].stream_id)) {
            result = transfer_finish_slot(link, index, 0, NULL);
            if (result != REX_OK) {
                rex_log_line line;

                rex_log_begin(&line, REX_LOG_WARN, "transfer", "slot cleanup failed");
                rex_log_uint(&line, "stream", transfer_stream);
                rex_log_result(&line, result);
                rex_log_flush(&line);
            }
            *made_progress = REX_TRUE;
            continue;
        }
        {
            exec_stream *stream = find_stream(link, link->transfer.slots[index].stream_id);

            if (stream != NULL && stream->input.len != 0U) {
                rex_size before = stream->input.len;

                result = rex_transfer_process(
                    transfer,
                    &stream->input,
                    REVERSE_TRANSFER_FRAMES_PER_TURN,
                    now,
                    err
                );
                if (result != REX_OK) {
                    result = reverse_transfer_stream_failed(
                        daemon,
                        link,
                        link->transfer.slots[index].stream_id,
                        err
                    );
                    if (result != REX_OK)
                        return result;
                    *made_progress = REX_TRUE;
                    continue;
                }
                if (stream->input.len < before)
                    *made_progress = REX_TRUE;
            }
        }
        result = rex_transfer_flush(transfer, REVERSE_TRANSFER_FLUSH_BYTES, now, err);
        if (result != REX_OK) {
            result = reverse_transfer_stream_failed(
                daemon,
                link,
                link->transfer.slots[index].stream_id,
                err
            );
            if (result != REX_OK)
                return result;
            *made_progress = REX_TRUE;
            continue;
        }
        if (rex_transfer_finished(transfer)) {
            result = transfer_finish_slot(link, index, 1, err);
            if (result != REX_OK)
                return result;
            *made_progress = REX_TRUE;
        }
    }
    return REX_OK;
}

rex_result reverse_transfer_open(
    daemon_state *daemon,
    link_state *link,
    exec_stream *stream,
    rex_view body,
    int importing,
    rex_error *err
)
{
    rex_core *core = daemon->core;
    rex_transfer_limits limits;
    rex_transfer_io io;
    rex_transfer *transfer = NULL;
    rex_result result;
    unsigned slot;
    if (link->transfer.count >= REVERSE_MAX_TRANSFERS)
        return finish_stream_error(
            daemon,
            link,
            stream,
            "unavailable",
            "busy",
            "transfer capacity reached",
            err
        );
    limits.max_archive_bytes = core->config.transfer_max_archive_bytes;
    limits.max_entry_bytes = core->config.transfer_max_entry_bytes;
    limits.max_entries = core->config.transfer_max_entries;
    limits.max_path_bytes = core->config.transfer_max_path_bytes;
    limits.max_envelope_bytes = core->config.max_envelope_bytes;
    limits.request_timeout_ms = core->config.request_timeout_ms;
    memset(&io, 0, sizeof(io));
    io.ctx = link;
    io.send = reverse_transfer_send_link;
    io.window = reverse_transfer_window_link;
    rex_arena_reset(&link->arena);
    if (importing) {
        rex_wire_ImportOpen open;

        memset(&open, 0, sizeof(open));
        result = rex_wire_ImportOpen_decode(body, &open, &link->arena, link->protocol_minor, err);
        if (result == REX_OK)
            result = rex_transfer_import_open(
                &transfer,
                &io,
                stream->id,
                link->protocol_minor,
                core->config.daemon_id,
                daemon->instance,
                &open,
                &limits,
                err
            );
    } else {
        rex_wire_ExportOpen open;

        memset(&open, 0, sizeof(open));
        result = rex_wire_ExportOpen_decode(body, &open, &link->arena, link->protocol_minor, err);
        if (result == REX_OK)
            result = rex_transfer_export_open(
                &transfer,
                &io,
                stream->id,
                link->protocol_minor,
                core->config.daemon_id,
                daemon->instance,
                &open,
                &limits,
                err
            );
    }
    rex_arena_reset(&link->arena);
    if (result != REX_OK || transfer == NULL) {
        rex_log_line log;

        rex_log_begin(&log, REX_LOG_ERROR, "transfer", "open failed");
        rex_log_uint(&log, "stream", stream->id);
        rex_log_result(&log, result);
        rex_log_str(&log, "message", err != NULL ? err->message : "");
        rex_log_flush(&log);
        if (transfer != NULL)
            rex_transfer_free(transfer);
        if (result == REX_ERR_INVALID) {
            return finish_stream_error(
                daemon,
                link,
                stream,
                "invalid_input",
                "bad_request",
                "invalid transfer open",
                err
            );
        }
        if (result == REX_OK) {
            result = REX_ERR_INTERNAL;
            rex_error_set(err, result, "transfer open returned no state");
        } else if (err == NULL || err->message[0] == '\0') {
            rex_error_set(err, result, "transfer initialization failed");
        }
        return finish_stream_error(
            daemon,
            link,
            stream,
            "internal",
            "internal_error",
            (err != NULL && err->message[0] != '\0') ? err->message
                                                     : "transfer initialization failed",
            err
        );
    }
    for (slot = 0U; slot < REVERSE_MAX_TRANSFERS; ++slot) {
        if (link->transfer.slots[slot].transfer == NULL)
            break;
    }
    if (slot == REVERSE_MAX_TRANSFERS) {
        rex_transfer_free(transfer);
        return finish_stream_error(
            daemon,
            link,
            stream,
            "unavailable",
            "busy",
            "transfer capacity reached",
            err
        );
    }
    link->transfer.slots[slot].transfer = transfer;
    link->transfer.slots[slot].stream_id = stream->id;
    ++link->transfer.count;
    stream->role = REVERSE_STREAM_TRANSFER;
    stream->deadline =
        rex_time_add(rex_time_now(), rex_duration_ms((rex_u64)(core->config.request_timeout_ms)));
    rex_transfer_touch(transfer, rex_time_now());
    return REX_OK;
}
