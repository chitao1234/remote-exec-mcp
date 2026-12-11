#include "file_ops_internal.h"

#include <string.h>

/* Decimal formatting stays independent of compiler-specific 64-bit printf. */
static rex_size number(char *out, rex_u64 value)
{
    char reversed[20];
    rex_size len = 0U, index;
    do {
        reversed[len++] = (char)('0' + value % 10U);
        value /= 10U;
    } while (value != 0U);
    for (index = 0U; index < len; ++index)
        out[index] = reversed[len - index - 1U];
    return len;
}

static void append(rex_file_op *op, const void *bytes, rex_size len)
{
    memcpy(op->work.read.output + op->work.read.output_len, bytes, len);
    op->work.read.output_len += len;
}

static void text(rex_file_op *op, const char *value)
{
    append(op, value, strlen(value));
}

static void append_number(rex_file_op *op, rex_u64 value)
{
    char digits[20];
    rex_size len = number(digits, value);
    append(op, digits, len);
}

static void finish(rex_file_op *op, rex_bool eof)
{
    rex_u64 total = op->work.read.line - 1U + op->work.read.active;
    rex_wire_FileReadComplete *result = &op->work.read.result;
    if (op->work.read.pending_cr)
        text(op, "\r");
    if (result->lines_returned == 0U) {
        if (total == 0U)
            text(op, "(file is empty)");
        else {
            text(op, "(offset out of range, file only has ");
            append_number(op, total);
            text(op, " lines)");
        }
    } else if (eof) {
        text(op, "\n\n(EOF reached, file has ");
        append_number(op, total);
        text(op, " lines)");
    } else {
        text(op, "\n\n(showing lines ");
        append_number(op, op->work.read.start);
        text(op, "-");
        append_number(op, op->work.read.start + result->lines_returned - 1U);
        text(op, "; total lines unknown)");
    }
    result->eof = eof;
    result->has_total_lines = eof;
    result->total_lines = eof ? total : 0U;
    file_complete(op);
}

static void character(rex_file_op *op)
{
    rex_bool selected = op->work.read.line >= op->work.read.start;
    rex_u8 first = op->work.read.character[0];
    if (!op->work.read.active) {
        op->work.read.active = REX_TRUE;
        if (selected) {
            char prefix[24];
            rex_size len = number(prefix, op->work.read.line);
            if (op->work.read.result.lines_returned != 0U)
                append(op, "\n", 1U);
            prefix[len++] = ':';
            prefix[len++] = ' ';
            append(op, prefix, len);
            ++op->work.read.result.lines_returned;
        }
    }
    if (first == '\n') {
        op->work.read.pending_cr = REX_FALSE;
        op->work.read.active = REX_FALSE;
        ++op->work.read.line;
    } else if (selected) {
        if (op->work.read.pending_cr)
            append(op, "\r", 1U);
        op->work.read.pending_cr = first == '\r';
        if (!op->work.read.pending_cr)
            append(op, op->work.read.character, op->work.read.character_len);
    }
    op->work.read.character_len = 0U;
}

void file_read_step(rex_file_op *op, rex_size *budget)
{
    /* An existing block is immutable until the stream owner consumes it. */
    if (op->work.read.output_len != 0U)
        return;
    while (*budget != 0U && !op->terminal) {
        rex_u8 byte;
        if (op->work.read.output_len > REX_FILE_OP_INPUT_BYTES - 160U)
            break;
        if (op->work.read.line > op->work.read.end && op->input_at < op->input_len) {
            finish(op, REX_FALSE);
            --*budget;
            break;
        }
        if (op->input_at == op->input_len) {
            rex_size got = 0U, capacity = REX_MIN(*budget, (rex_size)REX_FILE_OP_INPUT_BYTES);
            rex_fs_error error;
            rex_result result = rex_fs_read(op->file, op->input, capacity, &got, &error);
            if (result == REX_ERR_INTERRUPTED)
                return;
            *budget -= capacity;
            ++op->progress;
            if (result != REX_OK) {
                file_fail(op, "file_read_failed", "read", "unable to read file", &error);
                return;
            }
            op->input_at = 0U;
            op->input_len = got;
            if (got == 0U) {
                if (!rex_utf8_validator_finish(&op->utf8))
                    file_fail(
                        op,
                        "file_decode_failed",
                        "decode",
                        "file ends in incomplete UTF-8",
                        NULL
                    );
                else
                    finish(op, REX_TRUE);
                return;
            }
            continue;
        }
        byte = op->input[op->input_at++];
        --*budget;
        ++op->progress;
        if (!rex_utf8_validator_feed(&op->utf8, &byte, 1U)) {
            file_fail(op, "file_decode_failed", "decode", "file is not valid UTF-8", NULL);
            return;
        }
        op->work.read.character[op->work.read.character_len++] = byte;
        if (rex_utf8_validator_finish(&op->utf8))
            character(op);
    }
}
