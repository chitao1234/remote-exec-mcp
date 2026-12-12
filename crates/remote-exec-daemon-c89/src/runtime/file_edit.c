#include "file_ops_internal.h"

#include <stdlib.h>
#include <string.h>

static void load_source(rex_file_op *op, rex_size *budget)
{
    rex_size count;
    file_text_read(op, budget);
    if (op->terminal)
        return;
    count = op->input_len - op->input_at;
    if (count != 0U) {
        rex_size needed = op->work.edit.source_len + count;
        if (needed < count) {
            file_fail(op, "internal_error", "read", "edit source length overflow", NULL);
            return;
        }
        if (needed > op->work.edit.source_cap) {
            rex_size capacity = REX_MAX(needed, op->work.edit.source_cap * 2U);
            rex_u8 *next = (rex_u8 *)realloc(op->work.edit.source, capacity);
            if (next == NULL) {
                file_fail(op, "internal_error", "read", "file source allocation failed", NULL);
                return;
            }
            op->work.edit.source = next;
            op->work.edit.source_cap = capacity;
        }
        memcpy(op->work.edit.source + op->work.edit.source_len, op->input + op->input_at, count);
        op->work.edit.source_len += count;
        op->input_at = op->input_len = 0U;
        ++op->progress;
    }
    if (op->text.invalid) {
        file_fail(
            op,
            "file_decode_failed",
            "decode",
            "edit source is not valid in the requested encoding",
            NULL
        );
        return;
    }
    if (op->text.finished && file_close(op, "read")) {
        rex_text_codec_free(op->decoder);
        op->decoder = NULL;
        if (!file_text_reset(op))
            return;
        op->phase = FILE_EDIT_MATCH;
    }
}

/* A rolling fingerprint skips unequal windows with constant auxiliary
   storage. Matching fingerprints are always verified byte for byte, including
   embedded NUL. Initialization and verification yield under the same budget. */
static int find_match(rex_file_op *op, rex_size *budget)
{
    rex_size source_len = op->work.edit.source_len;
    rex_size old_len = op->work.edit.old_len;
    if (old_len > source_len)
        return -1;
    while (*budget != 0U && op->work.edit.hash_at < old_len * 2U) {
        rex_size index = op->work.edit.hash_at / 2U;
        if (op->work.edit.hash_at == 0U)
            op->work.edit.power = 1U;
        if (op->work.edit.hash_at % 2U == 0U) {
            op->work.edit.needle_hash =
                op->work.edit.needle_hash * 257U + op->work.edit.old_text[index];
            if (index + 1U < old_len)
                op->work.edit.power *= 257U;
        } else
            op->work.edit.window_hash =
                op->work.edit.window_hash * 257U + op->work.edit.source[index];
        ++op->work.edit.hash_at;
        ++op->progress;
        --*budget;
    }
    while (*budget != 0U && op->work.edit.scan_at <= source_len - old_len) {
        rex_size at = op->work.edit.scan_at;
        if (op->work.edit.search_advance) {
            if (at + old_len == source_len) {
                op->work.edit.scan_at = source_len + 1U;
                return -1;
            }
            op->work.edit.window_hash = (op->work.edit.window_hash
                                         - (rex_u64)op->work.edit.source[at] * op->work.edit.power)
                                            * 257U
                                        + op->work.edit.source[at + old_len];
            ++op->work.edit.scan_at;
            op->work.edit.search_advance = REX_FALSE;
            --*budget;
            ++op->progress;
            continue;
        }
        if (op->work.edit.scan_at < op->work.edit.match_at
            || op->work.edit.window_hash != op->work.edit.needle_hash) {
            op->work.edit.search_advance = REX_TRUE;
            continue;
        }
        --*budget;
        ++op->progress;
        if (op->work.edit.source[at + op->work.edit.checked]
            == op->work.edit.old_text[op->work.edit.checked]) {
            if (++op->work.edit.checked == old_len) {
                op->work.edit.match_at = at + old_len;
                op->work.edit.checked = 0U;
                op->work.edit.search_advance = REX_TRUE;
                return 1;
            }
        } else {
            op->work.edit.checked = 0U;
            op->work.edit.search_advance = REX_TRUE;
        }
    }
    return op->work.edit.scan_at > source_len - old_len ? -1 : 0;
}

static void preflight(rex_file_op *op, rex_size *budget)
{
    int found = find_match(op, budget);
    if (found == 1) {
        ++op->work.edit.result.replacements;
        if (!op->work.edit.replace_all && op->work.edit.result.replacements > 1U)
            file_fail(
                op,
                "file_old_string_ambiguous",
                "match",
                "old_string matched more than once; use replace_all",
                NULL
            );
    } else if (found < 0) {
        if (op->work.edit.result.replacements == 0U)
            file_fail(op, "file_old_string_not_found", "match", "old_string was not found", NULL);
        else {
            op->work.edit.scan_at = op->work.edit.checked = op->work.edit.hash_at = 0U;
            op->work.edit.needle_hash = op->work.edit.window_hash = 0U;
            op->work.edit.match_at = 0U;
            op->work.edit.search_advance = REX_FALSE;
            op->phase = op->encoder != NULL ? FILE_EDIT_VALIDATE : FILE_OPEN_OUTPUT;
            ++op->progress;
        }
    }
}

/* Validate only replacement text before truncation, using the same encoder
   implementation as the write path. Retained source stays one UTF-8 owner. */
static void validate_replacement(rex_file_op *op, rex_size *budget)
{
    rex_size used = 0U, written = 0U;
    rex_size at = op->work.edit.validate_at;
    rex_text_status status = rex_text_codec_step(
        op->encoder,
        op->work.edit.new_text + at,
        op->work.edit.new_len - at,
        &used,
        op->text.bytes,
        sizeof(op->text.bytes),
        &written,
        REX_TRUE
    );
    op->work.edit.validate_at += used;
    *budget -= REX_MIN(*budget, REX_MAX(used, 1U));
    ++op->progress;
    if (status == REX_TEXT_INVALID)
        file_fail(
            op,
            "file_write_failed",
            "encode",
            "replacement cannot be represented in the requested encoding",
            NULL
        );
    else if (status == REX_TEXT_DONE) {
        if (!file_text_reset(op))
            return;
        op->phase = FILE_OPEN_OUTPUT;
    }
}

static void
write_piece(rex_file_op *op, const rex_u8 *bytes, rex_size len, rex_size *budget, rex_size *cursor)
{
    rex_size used = 0U;
    file_text_write(op, bytes, len, &used, REX_FALSE, budget);
    if (op->terminal)
        return;
    if (used != 0U)
        op->work.edit.has_output = REX_TRUE;
    file_count_lines(bytes, used, &op->work.edit.result.line_count, &op->work.edit.last_newline);
    *cursor += used;
}

static void write_result(rex_file_op *op, rex_size *budget)
{
    if (op->work.edit.segment == 0U) {
        int found = find_match(op, budget);
        if (found == 1) {
            op->work.edit.segment = 1U;
            ++op->progress;
        } else if (found < 0) {
            op->work.edit.segment = 3U;
            ++op->progress;
        }
        return;
    }
    if (op->work.edit.segment == 1U) {
        if (op->work.edit.emit_at < op->work.edit.match_at - op->work.edit.old_len)
            write_piece(
                op,
                op->work.edit.source + op->work.edit.emit_at,
                op->work.edit.match_at - op->work.edit.old_len - op->work.edit.emit_at,
                budget,
                &op->work.edit.emit_at
            );
        else {
            op->work.edit.segment = 2U;
            op->work.edit.replacement_at = 0U;
            ++op->progress;
        }
    } else if (op->work.edit.segment == 2U) {
        if (op->work.edit.replacement_at < op->work.edit.new_len)
            write_piece(
                op,
                op->work.edit.new_text + op->work.edit.replacement_at,
                op->work.edit.new_len - op->work.edit.replacement_at,
                budget,
                &op->work.edit.replacement_at
            );
        else {
            op->work.edit.emit_at = op->work.edit.match_at;
            op->work.edit.segment = 0U;
            ++op->progress;
        }
    } else if (op->work.edit.emit_at < op->work.edit.source_len) {
        write_piece(
            op,
            op->work.edit.source + op->work.edit.emit_at,
            op->work.edit.source_len - op->work.edit.emit_at,
            budget,
            &op->work.edit.emit_at
        );
    } else {
        rex_size used = 0U;
        file_text_write(op, NULL, 0U, &used, REX_TRUE, budget);
        if (op->terminal || !file_text_write_finished(op))
            return;
        if (op->work.edit.has_output && !op->work.edit.last_newline)
            ++op->work.edit.result.line_count;
        file_complete(op);
    }
}

void file_edit_step(rex_file_op *op, rex_size *budget)
{
    if (op->phase == FILE_EDIT_LOAD)
        load_source(op, budget);
    else if (op->phase == FILE_EDIT_MATCH)
        preflight(op, budget);
    else if (op->phase == FILE_EDIT_VALIDATE)
        validate_replacement(op, budget);
    else if (op->phase == FILE_EDIT_OUTPUT)
        write_result(op, budget);
}
