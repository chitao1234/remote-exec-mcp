#include "reverse_file_internal.h"
#include "reverse_link_internal.h"
#include "patch_internal.h"
#include "rex/rex_file_ops.h"
#include "rex/rex_time_raw.h"

#include <stdlib.h>
#include <string.h>

#define FILE_STEP_BYTES (16U * 1024U)
/* Uncredited DATA can fill the mux receive window, plus one decoded frame.
   File bodies are streamed into the operation's small accepted-input buffer. */
#define FILE_INPUT_BYTES (REX_YAMUX_INITIAL_WINDOW + REX_YAMUX_MAX_FRAME_DATA)
#define FILE_FRAMES_PER_TURN 4U

struct reverse_file_request {
    rex_file_op *operation;
    rex_message_kind kind;
    rex_buf output;
    rex_message_kind output_kind;
    rex_size output_bytes;
    rex_size precredited;
    rex_u64 raw_remaining;
    int peer_fin;
    int input_ended;
    int terminal_queued;
    int terminal_sent;
};

void reverse_file_release(exec_stream *stream)
{
    reverse_file_request *request = stream->file;
    if (request == NULL)
        return;
    stream->file = NULL;
    rex_file_op_free(request->operation);
    rex_buf_free(&request->output);
    free(request);
}

int reverse_file_active(const link_state *link)
{
    unsigned index;
    if (link == NULL)
        return 0;
    for (index = 0U; index < REVERSE_MAX_STREAMS; ++index) {
        if (link->streams[index].file != NULL)
            return 1;
    }
    return 0;
}

static rex_result file_reset(link_state *link, exec_stream *stream, rex_error *err)
{
    rex_result result = reverse_link_reset_stream_id(link, stream->id, err);
    clear_stream(stream);
    return result;
}

static void file_touch(daemon_state *daemon, exec_stream *stream)
{
    stream->deadline =
        rex_time_add(rex_time_now(), rex_duration_ms(daemon->core->config.request_timeout_ms));
}

rex_result reverse_file_open(
    daemon_state *daemon,
    link_state *link,
    exec_stream *stream,
    rex_message_kind kind,
    rex_view body,
    rex_error *err
)
{
    reverse_file_request *request;
    rex_result result;
    rex_arena_reset(&link->arena);
    request = (reverse_file_request *)calloc(1U, sizeof(*request));
    if (request == NULL)
        return file_reset(link, stream, err);
    request->kind = kind;
    rex_buf_init(&request->output);
    if (kind == REX_MSG_FILE_READ_REQUEST) {
        rex_wire_FileReadRequest open;
        result =
            rex_wire_FileReadRequest_decode(body, &open, &link->arena, link->protocol_minor, err);
        if (result == REX_OK)
            result = rex_file_op_read_open(
                &request->operation,
                &open,
                daemon->core->config.workdir,
                err
            );
    } else if (kind == REX_MSG_FILE_WRITE_START) {
        rex_wire_FileWriteStart open;
        result =
            rex_wire_FileWriteStart_decode(body, &open, &link->arena, link->protocol_minor, err);
        if (result == REX_OK)
            result = rex_file_op_write_open(
                &request->operation,
                &open,
                daemon->core->config.workdir,
                err
            );
    } else if (kind == REX_MSG_PATCH_APPLY_REQUEST) {
        rex_wire_PatchApplyRequest open;

        result =
            rex_wire_PatchApplyRequest_decode(body, &open, &link->arena, link->protocol_minor, err);
        if (result == REX_OK)
            result = rex_file_op_patch_open(
                &request->operation,
                &open,
                daemon->core->config.workdir,
                daemon->core->config.max_envelope_bytes,
                daemon->core->config.allow_apply_patch,
                err
            );
    } else {
        rex_wire_FileEditRequest open;
        result =
            rex_wire_FileEditRequest_decode(body, &open, &link->arena, link->protocol_minor, err);
        if (result == REX_OK)
            result = rex_file_op_edit_open(
                &request->operation,
                &open,
                daemon->core->config.workdir,
                err
            );
    }
    rex_arena_reset(&link->arena);
    if (result != REX_OK) {
        rex_file_op_free(request->operation);
        free(request);
        if (result != REX_ERR_INVALID)
            return file_reset(link, stream, err);
        return finish_stream_error(
            daemon,
            link,
            stream,
            "invalid_input",
            "bad_request",
            "invalid file request",
            err
        );
    }
    stream->role = REVERSE_STREAM_FILE;
    stream->file = request;
    file_touch(daemon, stream);
    return REX_OK;
}

void reverse_file_precredited(exec_stream *stream)
{
    if (stream->file != NULL)
        stream->file->precredited = stream->input.len;
}

static rex_result
file_consume(link_state *link, exec_stream *stream, rex_size length, rex_error *err)
{
    reverse_file_request *request = stream->file;
    rex_size credited = REX_MIN(length, request->precredited);
    rex_result result = REX_OK;
    if (length > credited)
        result = rex_yamux_consume_stream(link->mux, stream->id, length - credited, err);
    if (result == REX_OK) {
        request->precredited -= credited;
        rex_buf_consume(&stream->input, length);
    }
    return result;
}

/* At most ten varint bytes and one kind may wait for a fragmented header.
   Accept that bounded prefix before asking for more credit, even with a mux
   window smaller than the header. Body credit waits for operation acceptance. */
static rex_result file_header_prefix(link_state *link, exec_stream *stream, rex_error *err)
{
    reverse_file_request *request = stream->file;
    rex_size length = stream->input.len - request->precredited;
    rex_result result = REX_OK;
    if (length != 0U)
        result = rex_yamux_consume_stream(link->mux, stream->id, length, err);
    if (result == REX_OK)
        request->precredited = stream->input.len;
    return result;
}

static void file_bad_input(reverse_file_request *request, const char *message)
{
    if (request->terminal_queued)
        return;
    rex_buf_free(&request->output);
    request->output_kind = 0;
    request->output_bytes = 0U;
    rex_file_op_cancel(request->operation, "bad_request", message);
}

rex_result
reverse_file_input(daemon_state *daemon, link_state *link, exec_stream *stream, rex_error *err)
{
    reverse_file_request *request = stream->file;
    rex_size budget = FILE_STEP_BYTES;
    unsigned frames = 0U;
    rex_result result;
    if (request == NULL || request->terminal_queued)
        return REX_OK;
    if (request->kind != REX_MSG_FILE_WRITE_START) {
        if (stream->input.len != 0U)
            file_bad_input(request, "unexpected file request data");
        return REX_OK;
    }
    while (stream->input.len != 0U && budget != 0U && frames < FILE_FRAMES_PER_TURN
           && !rex_file_op_failed(request->operation)) {
        if (request->raw_remaining == 0U) {
            rex_size offset = 0U;
            rex_u64 length;
            rex_message_kind kind;
            rex_uvarint_status status = rex_uvarint_read_incremental(
                stream->input.data,
                stream->input.len,
                &offset,
                &length,
                err
            );
            if (status == REX_UVARINT_NEED_MORE
                || (status == REX_UVARINT_OK && offset == stream->input.len)) {
                result = file_header_prefix(link, stream, err);
                if (result != REX_OK)
                    return file_reset(link, stream, err);
                break;
            }
            if (status != REX_UVARINT_OK || length == 0U || length > REX_MAX_MESSAGE_BYTES
                || (daemon->core->config.max_envelope_bytes != 0U
                    && length > daemon->core->config.max_envelope_bytes)
                || !rex_message_kind_from_id(stream->input.data[offset], &kind)
                || kind != REX_MSG_RAW_DATA || length > rex_message_max_envelope_bytes(kind)) {
                file_bad_input(request, "invalid file write envelope");
                break;
            }
            request->raw_remaining = length - 1U;
            result = file_consume(link, stream, offset + 1U, err);
            if (result != REX_OK)
                return file_reset(link, stream, err);
            ++frames;
            file_touch(daemon, stream);
            if (request->raw_remaining == 0U)
                continue;
        }
        {
            rex_size length = stream->input.len;
            rex_size accepted = 0U;
            if ((rex_u64)length > request->raw_remaining)
                length = (rex_size)request->raw_remaining;
            if (length > budget)
                length = budget;
            result =
                rex_file_op_write_input(request->operation, stream->input.data, length, &accepted);
            if (result != REX_OK)
                return file_reset(link, stream, err);
            if (accepted == 0U)
                break;
            result = file_consume(link, stream, accepted, err);
            if (result != REX_OK)
                return file_reset(link, stream, err);
            request->raw_remaining -= accepted;
            budget -= accepted;
            file_touch(daemon, stream);
        }
    }
    if (request->peer_fin && stream->input.len == 0U && !request->input_ended) {
        if (request->raw_remaining != 0U)
            file_bad_input(request, "truncated file write body");
        else {
            request->input_ended = 1;
            rex_file_op_input_end(request->operation);
            file_touch(daemon, stream);
        }
    } else if (request->peer_fin && request->raw_remaining == 0U && stream->input.len != 0U
               && stream->input.len <= 11U) {
        /* A final incomplete envelope header cannot wait for another frame. */
        rex_size offset = 0U;
        rex_u64 length;
        rex_uvarint_status status = rex_uvarint_read_incremental(
            stream->input.data,
            stream->input.len,
            &offset,
            &length,
            NULL
        );
        if (status == REX_UVARINT_NEED_MORE
            || (status == REX_UVARINT_OK && offset == stream->input.len))
            file_bad_input(request, "truncated file write envelope");
    }
    return REX_OK;
}

rex_result reverse_file_data(
    daemon_state *daemon,
    link_state *link,
    exec_stream *stream,
    const void *data,
    rex_size length,
    rex_error *err
)
{
    if (stream->file->terminal_queued)
        return rex_yamux_consume_stream(link->mux, stream->id, length, err);
    if (length > FILE_INPUT_BYTES || stream->input.len > FILE_INPUT_BYTES - length) {
        file_bad_input(stream->file, "file input buffer limit exceeded");
        return REX_OK;
    }
    if (rex_buf_append(&stream->input, data, length, err) != REX_OK)
        return file_reset(link, stream, err);
    return reverse_file_input(daemon, link, stream, err);
}

rex_result
reverse_file_fin(daemon_state *daemon, link_state *link, exec_stream *stream, rex_error *err)
{
    stream->file->peer_fin = 1;
    return reverse_file_input(daemon, link, stream, err);
}

static const char *file_system_kind(rex_fs_reason reason)
{
    switch (reason) {
    case REX_FS_REASON_NOT_FOUND:
        return "not_found";
    case REX_FS_REASON_EXISTS:
        return "already_exists";
    case REX_FS_REASON_DENIED:
        return "permission_denied";
    case REX_FS_REASON_NO_SPACE:
        return "storage_full";
    case REX_FS_REASON_NOT_DIRECTORY:
        return "not_a_directory";
    case REX_FS_REASON_IS_DIRECTORY:
        return "is_a_directory";
    case REX_FS_REASON_NOMEM:
        return "out_of_memory";
    case REX_FS_REASON_UNSUPPORTED:
        return "unsupported";
    case REX_FS_REASON_INVALID:
    case REX_FS_REASON_NAME_TOO_LONG:
        return "invalid_input";
    default:
        return "other";
    }
}

/* Extension maps are a count followed by key/value entries. Only string
   values are needed: unsupported encoding reports use reason and encoding. */
static rex_result
append_string_detail(rex_buf *out, const char *key, const char *value, rex_error *err)
{
    rex_size key_len = strlen(key);
    rex_size value_len = strlen(value);
    rex_result result = rex_uvarint_write(out, (rex_u64)key_len, err);

    if (result == REX_OK)
        result = rex_buf_append(out, key, key_len, err);
    if (result == REX_OK)
        result = rex_buf_append_u8(out, 5U, err);
    if (result == REX_OK)
        result = rex_uvarint_write(out, (rex_u64)value_len, err);
    if (result == REX_OK)
        result = rex_buf_append(out, value, value_len, err);
    return result;
}

static rex_result
build_error_details(const rex_file_failure *failure, rex_buf *details, rex_error *err)
{
    rex_u64 count = 0U;
    rex_result result;

    if (failure->reason != NULL)
        ++count;
    if (failure->encoding != NULL)
        ++count;
    rex_buf_init(details);
    if (count == 0U)
        return REX_OK;
    result = rex_uvarint_write(details, count, err);
    if (result == REX_OK && failure->reason != NULL)
        result = append_string_detail(details, "reason", failure->reason, err);
    if (result == REX_OK && failure->encoding != NULL)
        result = append_string_detail(details, "encoding", failure->encoding, err);
    if (result != REX_OK)
        rex_buf_free(details);
    return result;
}

static rex_result
file_terminal(daemon_state *daemon, link_state *link, reverse_file_request *request, rex_error *err)
{
    rex_result result;
    rex_size size;
    if (rex_file_op_failed(request->operation)) {
        const rex_file_failure *failure = rex_file_op_failure(request->operation);
        const rex_error_spec *spec = rex_error_spec_by_wire(failure->code);
        rex_wire_ErrorReply reply;
        rex_buf details;
        memset(&reply, 0, sizeof(reply));
        reply.kind = str_of(spec != NULL ? rex_error_kind_name(spec->kind) : "internal");
        reply.code = str_of(failure->code);
        reply.message = str_of(failure->message);
        reply.retryable = spec != NULL && spec->retryable;
        reply.has_system = failure->has_cause;
        if (reply.has_system) {
            reply.system.kind = str_of(file_system_kind(failure->cause.reason));
            reply.system.has_os_code = failure->cause.native != 0;
            reply.system.os_code = failure->cause.native;
        }
        if (request->kind == REX_MSG_PATCH_APPLY_REQUEST)
            result = patch_build_error_details(request->operation, &details, err);
        else
            result = build_error_details(failure, &details, err);
        if (result != REX_OK)
            return result;
        reply.details.data = details.data;
        reply.details.len = details.len;
        request->output_kind = REX_MSG_ERROR;
        size = rex_wire_ErrorReply_size(&reply, link->protocol_minor);
        result = reverse_link_begin_message(&request->output, size, err);
        if (result == REX_OK)
            result = rex_wire_ErrorReply_write(&request->output, &reply, link->protocol_minor, err);
        rex_buf_free(&details);
    } else if (request->kind == REX_MSG_FILE_READ_REQUEST) {
        const rex_wire_FileReadComplete *reply = rex_file_op_read_result(request->operation);
        request->output_kind = REX_MSG_FILE_READ_COMPLETE;
        size = rex_wire_FileReadComplete_size(reply, link->protocol_minor);
        result = reverse_link_begin_message(&request->output, size, err);
        if (result == REX_OK)
            result =
                rex_wire_FileReadComplete_write(&request->output, reply, link->protocol_minor, err);
    } else if (request->kind == REX_MSG_FILE_WRITE_START) {
        const rex_wire_FileWriteResponse *reply = rex_file_op_write_result(request->operation);
        request->output_kind = REX_MSG_FILE_WRITE_RESPONSE;
        size = rex_wire_FileWriteResponse_size(reply, link->protocol_minor);
        result = reverse_link_begin_message(&request->output, size, err);
        if (result == REX_OK)
            result = rex_wire_FileWriteResponse_write(
                &request->output,
                reply,
                link->protocol_minor,
                err
            );
    } else if (request->kind == REX_MSG_PATCH_APPLY_REQUEST) {
        const rex_wire_PatchApplyResponse *source = rex_file_op_patch_result(request->operation);
        rex_wire_PatchApplyResponse reply;

        if (source == NULL) {
            rex_error_set(err, REX_ERR_INTERNAL, "patch result is missing");
            return REX_ERR_INTERNAL;
        }
        reply = *source;
        reply.has_daemon_instance_id = REX_TRUE;
        reply.daemon_instance_id = str_of(daemon->instance_text);
        request->output_kind = REX_MSG_PATCH_APPLY_RESPONSE;
        size = rex_wire_PatchApplyResponse_size(&reply, link->protocol_minor);
        result = reverse_link_begin_message(&request->output, size, err);
        if (result == REX_OK)
            result = rex_wire_PatchApplyResponse_write(
                &request->output,
                &reply,
                link->protocol_minor,
                err
            );
    } else {
        const rex_wire_FileEditResponse *reply = rex_file_op_edit_result(request->operation);
        request->output_kind = REX_MSG_FILE_EDIT_RESPONSE;
        size = rex_wire_FileEditResponse_size(reply, link->protocol_minor);
        result = reverse_link_begin_message(&request->output, size, err);
        if (result == REX_OK)
            result =
                rex_wire_FileEditResponse_write(&request->output, reply, link->protocol_minor, err);
    }
    if (result == REX_OK && daemon->core->config.max_envelope_bytes != 0U
        && (rex_u64)request->output.len + 1U > daemon->core->config.max_envelope_bytes) {
        rex_error_set(err, REX_ERR_INVALID, "file terminal exceeds the envelope limit");
        result = REX_ERR_INVALID;
    }
    if (result == REX_OK) {
        request->terminal_queued = 1;
        rex_file_op_free(request->operation);
        request->operation = NULL;
    }
    return result;
}

static rex_result file_flush_one(
    daemon_state *daemon,
    link_state *link,
    exec_stream *stream,
    rex_bool *progress,
    rex_error *err
)
{
    reverse_file_request *request = stream->file;
    rex_result result;
    rex_view output;
    rex_bool stepped = REX_FALSE;
    rex_size before = stream->input.len;
    if (!reverse_link_stream_is_open(link, stream->id)) {
        clear_stream(stream);
        *progress = REX_TRUE;
        return REX_OK;
    }
    result = reverse_file_input(daemon, link, stream, err);
    if (result != REX_OK || stream->file == NULL)
        return result;
    if (stream->input.len < before)
        *progress = REX_TRUE;
    if (request->terminal_sent) {
        result = reverse_link_finish_stream(link, stream->id, err);
        if (result == REX_ERR_AGAIN)
            return REX_OK;
        /* The terminal frame is committed. FIN failure cannot turn that
           published outcome into a later RST or a second business error. */
        clear_stream(stream);
        if (result == REX_OK)
            *progress = REX_TRUE;
        return result;
    }
    if (request->output_kind == 0) {
        output = rex_file_op_output(request->operation);
        if (output.len == 0U && !rex_file_op_done(request->operation)) {
            result = rex_file_op_step(request->operation, FILE_STEP_BYTES, &stepped);
            if (result != REX_OK)
                return file_reset(link, stream, err);
            if (stepped) {
                *progress = REX_TRUE;
                file_touch(daemon, stream);
            }
            output = rex_file_op_output(request->operation);
        }
        if (output.len != 0U) {
            rex_size capacity = reverse_link_output_capacity(link, stream->id);
            rex_size length = output.len;
            rex_u64 envelope_limit = daemon->core->config.max_envelope_bytes;
            if (envelope_limit != 0U && envelope_limit <= 1U)
                return file_reset(link, stream, err);
            if (envelope_limit != 0U && (rex_u64)length >= envelope_limit)
                length = (rex_size)envelope_limit - 1U;
            if (capacity <= 2U)
                return REX_OK;
            if (length > capacity - 2U)
                length = capacity - 2U;
            while (length + 1U + rex_uvarint_size((rex_u64)length + 1U) > capacity)
                --length;
            result = reverse_link_begin_message(&request->output, length, err);
            if (result == REX_OK)
                result = rex_buf_append(&request->output, output.data, length, err);
            if (result != REX_OK)
                return file_reset(link, stream, err);
            request->output_kind = REX_MSG_RAW_DATA;
            request->output_bytes = length;
        } else if (rex_file_op_done(request->operation)) {
            result = file_terminal(daemon, link, request, err);
            if (result != REX_OK)
                return file_reset(link, stream, err);
            /* A fixed delivery window begins after resources and the final
               result have been settled, independently of operation time. */
            file_touch(daemon, stream);
        }
    }
    if (request->output_kind != 0) {
        result = reverse_link_send_message(
            link,
            stream->id,
            request->output_kind,
            &request->output,
            err
        );
        if (result == REX_ERR_AGAIN)
            return REX_OK;
        if (result != REX_OK)
            return file_reset(link, stream, err);
        *progress = REX_TRUE;
        file_touch(daemon, stream);
        if (request->terminal_queued) {
            request->terminal_sent = 1;
            result = reverse_link_finish_stream(link, stream->id, err);
            if (result == REX_ERR_AGAIN)
                return REX_OK;
            clear_stream(stream);
            return result;
        } else {
            rex_file_op_output_consume(request->operation, request->output_bytes);
            request->output_bytes = 0U;
        }
        request->output_kind = 0;
    }
    return REX_OK;
}

rex_result
reverse_file_flush(daemon_state *daemon, link_state *link, rex_bool *progress, rex_error *err)
{
    unsigned index;
    *progress = REX_FALSE;
    if (link == NULL)
        return REX_OK;
    for (index = 0U; index < REVERSE_MAX_STREAMS; ++index) {
        exec_stream *stream = &link->streams[index];
        rex_result result;
        if (stream->file == NULL)
            continue;
        result = file_flush_one(daemon, link, stream, progress, err);
        if (result != REX_OK)
            return result;
    }
    return REX_OK;
}

rex_result reverse_file_expire(daemon_state *daemon, link_state *link, rex_time now, rex_error *err)
{
    unsigned index;
    REX_UNUSED(daemon);
    if (link == NULL)
        return REX_OK;
    for (index = 0U; index < REVERSE_MAX_STREAMS; ++index) {
        exec_stream *stream = &link->streams[index];
        if (stream->file == NULL || rex_time_is_unset(stream->deadline)
            || rex_time_before(now, stream->deadline))
            continue;
        if (stream->file->terminal_sent) {
            clear_stream(stream);
            rex_error_set(err, REX_ERR_TIMEOUT, "file terminal FIN timed out");
            return REX_ERR_TIMEOUT;
        }
        if (stream->file->terminal_queued) {
            rex_result result = file_reset(link, stream, err);
            if (result != REX_OK)
                return result;
        } else if (rex_file_op_done(stream->file->operation)) {
            /* The physical result is fixed. Give its reply its own delivery
               window when it is encoded; do not cancel completed work. */
            stream->deadline = rex_time_from_ms(0U);
        } else {
            reverse_file_request *request = stream->file;
            rex_buf_free(&request->output);
            request->output_kind = 0;
            request->output_bytes = 0U;
            rex_file_op_cancel(request->operation, "request_timeout", "file request timed out");
            stream->deadline = rex_time_from_ms(0U);
        }
    }
    return REX_OK;
}
