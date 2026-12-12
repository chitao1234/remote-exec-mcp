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

    return reverse_link_send_payload(link, stream_id, kind, data, len, err);
}

rex_u32 reverse_transfer_window_link(void *ctx, rex_u32 stream_id)
{
    return reverse_link_stream_send_window((const link_state *)ctx, stream_id);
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
    if (finish_stream && stream_id != 0U) {
        result = reverse_link_finish_stream(link, stream_id, err);
        if (result == REX_ERR_AGAIN)
            return result;
    }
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

rex_result reverse_transfer_stream_failed(link_state *link, rex_u32 stream_id, rex_error *err)
{
    rex_log_line line;
    rex_result result;

    rex_log_begin(&line, REX_LOG_WARN, "transfer", "stream failed");
    rex_log_uint(&line, "stream", stream_id);
    rex_log_str(&line, "message", err != NULL ? err->message : "");
    rex_log_flush(&line);
    /* An operation/encoding/send failure ends this transfer. If even RST
       cannot be queued, leave connection teardown to the link owner. */
    result = reverse_link_reset_stream_id(link, stream_id, err);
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
    rex_u32 stream_id,
    rex_error *err
)
{
    rex_transfer *transfer = reverse_transfer_find(link, stream_id);
    rex_buf *input = reverse_link_stream_input(link, stream_id);
    rex_result result;
    rex_bool made_progress = REX_FALSE;

    REX_UNUSED(daemon);
    if (transfer == NULL || input == NULL) {
        rex_error_set(err, REX_ERR_INTERNAL, "transfer stream has no owning slot");
        return REX_ERR_INTERNAL;
    }
    result = rex_transfer_process(
        transfer,
        input,
        REVERSE_TRANSFER_FRAMES_PER_TURN,
        rex_time_now(),
        &made_progress,
        err
    );

    if (result != REX_OK)
        return reverse_transfer_stream_failed(link, stream_id, err);
    REX_UNUSED(made_progress);
    return REX_OK;
}

rex_result reverse_transfer_expire(link_state *link, rex_time now, rex_error *err)
{
    unsigned index;

    if (link == NULL)
        return REX_OK;
    for (index = 0U; index < REVERSE_MAX_TRANSFERS; ++index) {
        rex_transfer *transfer = link->transfer.slots[index].transfer;
        rex_result result;

        if (transfer == NULL)
            continue;
        result = rex_transfer_expire(transfer, now, err);
        if (result != REX_OK) {
            result =
                reverse_transfer_stream_failed(link, link->transfer.slots[index].stream_id, err);
            if (result != REX_OK)
                return result;
        }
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

    REX_UNUSED(daemon);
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
        if (!reverse_link_stream_is_open(link, link->transfer.slots[index].stream_id)) {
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
            rex_buf *input = reverse_link_stream_input(link, transfer_stream);

            if (input != NULL) {
                rex_bool transfer_progress = REX_FALSE;

                result = rex_transfer_process(
                    transfer,
                    input,
                    REVERSE_TRANSFER_FRAMES_PER_TURN,
                    now,
                    &transfer_progress,
                    err
                );
                if (result == REX_ERR_INTERRUPTED)
                    return result;
                if (result != REX_OK) {
                    result = reverse_transfer_stream_failed(
                        link,
                        link->transfer.slots[index].stream_id,
                        err
                    );
                    if (result != REX_OK)
                        return result;
                    *made_progress = REX_TRUE;
                    continue;
                }
                if (transfer_progress)
                    *made_progress = REX_TRUE;
            }
        }
        {
            rex_bool transfer_progress = REX_FALSE;

            result = rex_transfer_flush(
                transfer,
                REVERSE_TRANSFER_FLUSH_BYTES,
                now,
                &transfer_progress,
                err
            );
            if (transfer_progress)
                *made_progress = REX_TRUE;
        }
        if (result == REX_ERR_INTERRUPTED)
            return result;
        if (result != REX_OK) {
            result =
                reverse_transfer_stream_failed(link, link->transfer.slots[index].stream_id, err);
            if (result != REX_OK)
                return result;
            *made_progress = REX_TRUE;
            continue;
        }
        if (rex_transfer_finished(transfer)) {
            result = transfer_finish_slot(link, index, 1, err);
            if (result == REX_ERR_AGAIN)
                continue;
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
    rex_u32 stream_id,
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
        return reverse_link_finish_stream_error(
            daemon,
            link,
            stream_id,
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
                stream_id,
                link->protocol_minor,
                core->config.daemon_id,
                daemon->instance_text,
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
                stream_id,
                link->protocol_minor,
                core->config.daemon_id,
                daemon->instance_text,
                &open,
                &limits,
                err
            );
    }
    rex_arena_reset(&link->arena);
    if (result != REX_OK && transfer != NULL) {
        /* Preparation already selected a typed error, but could not encode
           it. Do not replace its cause with a second generic reply. */
        rex_result reset = reverse_link_reset_stream_id(link, stream_id, err);

        rex_transfer_free(transfer);
        clear_stream(find_stream(link, stream_id));
        return reset;
    }
    if (result != REX_OK || transfer == NULL) {
        rex_log_line log;

        rex_log_begin(&log, REX_LOG_ERROR, "transfer", "open failed");
        rex_log_uint(&log, "stream", stream_id);
        rex_log_result(&log, result);
        rex_log_str(&log, "message", err != NULL ? err->message : "");
        rex_log_flush(&log);
        if (transfer != NULL)
            rex_transfer_free(transfer);
        if (result == REX_ERR_INVALID) {
            return reverse_link_finish_stream_error(
                daemon,
                link,
                stream_id,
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
        return reverse_link_finish_stream_error(
            daemon,
            link,
            stream_id,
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
        return reverse_link_finish_stream_error(
            daemon,
            link,
            stream_id,
            "unavailable",
            "busy",
            "transfer capacity reached",
            err
        );
    }
    link->transfer.slots[slot].transfer = transfer;
    link->transfer.slots[slot].stream_id = stream_id;
    ++link->transfer.count;
    result = reverse_link_attach_transfer(
        link,
        stream_id,
        rex_time_add(rex_time_now(), rex_duration_ms((rex_u64)(core->config.request_timeout_ms))),
        err
    );
    if (result != REX_OK) {
        transfer_finish_slot(link, slot, 0, NULL);
        return result;
    }
    rex_transfer_touch(transfer, rex_time_now());
    return REX_OK;
}
