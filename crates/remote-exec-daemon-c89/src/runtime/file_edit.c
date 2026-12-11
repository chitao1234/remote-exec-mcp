#include "file_ops_internal.h"

#include <stdlib.h>

static void load_source(rex_file_op *op, rex_size *budget)
{
    rex_size got = 0U, capacity;
    rex_fs_error error;
    rex_result result;
    if (op->work.edit.source_len == op->work.edit.source_cap) {
        rex_size cap = op->work.edit.source_cap;
        rex_u8 *next;
        if (cap >= REX_FILE_OP_MAX_SOURCE_BYTES + 1U) {
            file_fail(op, "file_too_large", "read", "source file exceeds the 4 MiB limit", NULL);
            return;
        }
        cap = cap < (REX_FILE_OP_MAX_SOURCE_BYTES + 1U) / 2U ? cap * 2U
                                                             : REX_FILE_OP_MAX_SOURCE_BYTES + 1U;
        next = (rex_u8 *)realloc(op->work.edit.source, cap);
        if (next == NULL) {
            file_fail(op, "internal_error", "read", "file source allocation failed", NULL);
            return;
        }
        op->work.edit.source = next;
        op->work.edit.source_cap = cap;
    }
    capacity = REX_MIN(*budget, op->work.edit.source_cap - op->work.edit.source_len);
    result = rex_fs_read(
        op->file,
        op->work.edit.source + op->work.edit.source_len,
        capacity,
        &got,
        &error
    );
    if (result == REX_ERR_INTERRUPTED)
        return;
    *budget -= capacity;
    ++op->progress;
    if (result != REX_OK) {
        file_fail(op, "file_read_failed", "read", "unable to read edit source", &error);
        return;
    }
    if (!rex_utf8_validator_feed(&op->utf8, op->work.edit.source + op->work.edit.source_len, got)
        || (got == 0U && !rex_utf8_validator_finish(&op->utf8))) {
        file_fail(op, "file_decode_failed", "decode", "edit source is not valid UTF-8", NULL);
        return;
    }
    op->work.edit.source_len += got;
    if (op->work.edit.source_len > REX_FILE_OP_MAX_SOURCE_BYTES) {
        file_fail(op, "file_too_large", "read", "source file exceeds the 4 MiB limit", NULL);
        return;
    }
    if (got == 0U && file_close(op, "read"))
        op->phase = FILE_EDIT_MATCH;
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
            op->phase = FILE_OPEN_OUTPUT;
            ++op->progress;
        }
    }
}

static void
write_piece(rex_file_op *op, const rex_u8 *bytes, rex_size len, rex_size *budget, rex_size *cursor)
{
    rex_size count = REX_MIN(*budget, len), written = 0U;
    rex_fs_error error;
    rex_result result;
    if (count == 0U)
        return;
    result = rex_fs_write(op->file, bytes, count, &written, &error);
    if (result == REX_ERR_INTERRUPTED)
        return;
    *budget -= count;
    ++op->progress;
    if (result != REX_OK || written == 0U) {
        file_fail(op, "file_write_failed", "write", "unable to write edited file", &error);
        return;
    }
    op->work.edit.has_output = REX_TRUE;
    file_count_lines(bytes, written, &op->work.edit.result.line_count, &op->work.edit.last_newline);
    *cursor += written;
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
        if (op->work.edit.has_output && !op->work.edit.last_newline)
            ++op->work.edit.result.line_count;
        file_complete(op);
        --*budget;
    }
}

void file_edit_step(rex_file_op *op, rex_size *budget)
{
    if (op->phase == FILE_EDIT_LOAD)
        load_source(op, budget);
    else if (op->phase == FILE_EDIT_MATCH)
        preflight(op, budget);
    else if (op->phase == FILE_EDIT_OUTPUT)
        write_result(op, budget);
}
