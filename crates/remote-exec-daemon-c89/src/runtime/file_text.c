#include "file_ops_internal.h"
#include <string.h>

/* The operation owns raw/encoded scratch and the converter. File content and
   edit matching always use UTF-8 above this boundary. */
void file_text_read(rex_file_op *op, rex_size *budget)
{
    file_text *text = &op->text;
    if (op->input_at != op->input_len || text->finished || text->invalid)
        return;
    op->input_at = op->input_len = 0U;
    while (*budget != 0U) {
        rex_size used = 0U, written = 0U;
        rex_text_status status;
        if (text->status != REX_TEXT_OUTPUT && !text->eof) {
            rex_size got = 0U;
            rex_fs_error error;
            rex_result result;
            text->len -= text->at;
            if (text->len != 0U)
                memmove(text->bytes, text->bytes + text->at, text->len);
            text->at = 0U;
            if (text->len == sizeof(text->bytes)) {
                text->invalid = REX_TRUE;
                return;
            }
            result = rex_fs_read(
                op->file,
                text->bytes + text->len,
                REX_MIN(*budget, sizeof(text->bytes) - text->len),
                &got,
                &error
            );
            if (result == REX_ERR_INTERRUPTED)
                return;
            ++op->progress;
            if (result != REX_OK) {
                file_fail(op, "file_read_failed", "read", "unable to read file", &error);
                return;
            }
            text->len += got;
            if (got == 0U)
                text->eof = REX_TRUE;
        }
        status = rex_text_codec_step(
            op->decoder,
            text->bytes + text->at,
            text->len - text->at,
            &used,
            op->input,
            sizeof(op->input),
            &written,
            text->eof
        );
        text->status = status;
        text->at += used;
        op->input_len = written;
        text->finished = status == REX_TEXT_DONE;
        text->invalid = status == REX_TEXT_INVALID;
        *budget -= REX_MIN(*budget, REX_MAX(used, 1U));
        ++op->progress;
        if (written != 0U || text->finished || text->invalid)
            return;
    }
}

static rex_bool drain(rex_file_op *op, rex_size *budget)
{
    file_text *text = &op->text;
    rex_size written = 0U, count;
    rex_fs_error error;
    rex_result result;
    if (text->at == text->len)
        return REX_TRUE;
    count = REX_MIN(*budget, text->len - text->at);
    if (count == 0U)
        return REX_FALSE;
    result = rex_fs_write(op->file, text->bytes + text->at, count, &written, &error);
    if (result == REX_ERR_INTERRUPTED)
        return REX_FALSE;
    *budget -= count;
    ++op->progress;
    if (result != REX_OK || written == 0U) {
        file_fail(op, "file_write_failed", "write", "unable to write file content", &error);
        return REX_FALSE;
    }
    text->at += written;
    if (text->at != text->len)
        return REX_FALSE;
    text->at = text->len = 0U;
    return REX_TRUE;
}

void file_text_write(
    rex_file_op *op,
    const rex_u8 *input,
    rex_size len,
    rex_size *used,
    rex_bool final,
    rex_size *budget
)
{
    file_text *text = &op->text;
    rex_text_status status;
    *used = 0U;
    if (!drain(op, budget) || *budget == 0U || text->finished)
        return;
    if (len == 0U && !final && text->status != REX_TEXT_OUTPUT)
        return;
    status = rex_text_codec_step(
        op->encoder,
        input,
        len,
        used,
        text->bytes,
        sizeof(text->bytes),
        &text->len,
        final
    );
    text->status = status;
    ++op->progress;
    *budget -= REX_MIN(*budget, REX_MAX(*used, 1U));
    if (status == REX_TEXT_INVALID) {
        file_fail(
            op,
            "file_write_failed",
            "encode",
            "text cannot be represented in the requested encoding",
            NULL
        );
        return;
    }
    text->finished = status == REX_TEXT_DONE;
    drain(op, budget);
}

rex_bool file_text_write_finished(const rex_file_op *op)
{
    return op->text.finished && op->text.at == op->text.len;
}

rex_bool file_text_reset(rex_file_op *op)
{
    memset(&op->text, 0, sizeof(op->text));
    op->text.status = REX_TEXT_INPUT;
    op->input_at = op->input_len = 0U;
    if (rex_text_codec_reset(op->encoder) != REX_OK) {
        file_fail(op, "internal_error", "encode", "unable to reset text encoder", NULL);
        return REX_FALSE;
    }
    return REX_TRUE;
}
