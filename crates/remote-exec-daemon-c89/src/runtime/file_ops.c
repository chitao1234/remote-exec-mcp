#include "file_ops_internal.h"

#include <stdlib.h>
#include <string.h>

#include "rex/rex_platform.h"
#include "rex/rex_log.h"
#if defined(REX_PLATFORM_OS2)
#include "rex/rex_encoding.h"
#endif

static rex_bool absolute_path(const char *path)
{
#if defined(REX_PLATFORM_OS2)
    return path[0] == '/' || path[0] == '\\' || (path[0] != '\0' && path[1] == ':');
#else
    return path[0] == '/';
#endif
}

static rex_result copy_bytes(rex_str text, rex_u8 **out, rex_error *err)
{
    *out = NULL;
    if (text.len > REX_SIZE_MAX - 1U || (text.len != 0U && text.data == NULL)
        || !rex_utf8_valid((const rex_u8 *)text.data, text.len)) {
        rex_error_set(err, REX_ERR_INVALID, "invalid UTF-8 file request");
        return REX_ERR_INVALID;
    }
    *out = (rex_u8 *)malloc(text.len + 1U);
    if (*out == NULL) {
        rex_error_set(err, REX_ERR_NOMEM, "file request allocation failed");
        return REX_ERR_NOMEM;
    }
    if (text.len != 0U)
        memcpy(*out, text.data, text.len);
    (*out)[text.len] = 0U;
    return REX_OK;
}

static void dispose_file(rex_file_op *op)
{
    rex_fs_file *file = op->file;
    rex_fs_error error;
    rex_result result;
    op->file = NULL;
    if (file == NULL)
        return;
    result = rex_fs_close_file(file, &error);
    if (result != REX_OK) {
        rex_log_line line;
        rex_log_begin(&line, REX_LOG_WARN, "file", "cleanup close failed");
        rex_log_str(&line, "path", op->path != NULL ? op->path : "");
        rex_log_result(&line, result);
        rex_log_uint(&line, "native", (unsigned long)error.native);
        rex_log_flush(&line);
    }
}

static rex_result
open_operation(rex_file_op **out, file_kind kind, rex_str path, const char *workdir, rex_error *err)
{
    rex_file_op *op;
    rex_u8 *utf8 = NULL;
    char *native = NULL;
    rex_result result;
    rex_size base_len, path_len;

    if (out == NULL)
        return REX_ERR_INVALID;
    *out = NULL;
    result = copy_bytes(path, &utf8, err);
    if (result != REX_OK)
        return result;
    op = (rex_file_op *)calloc(1U, sizeof(*op));
    if (op == NULL) {
        free(utf8);
        rex_error_set(err, REX_ERR_NOMEM, "file operation allocation failed");
        return REX_ERR_NOMEM;
    }
    op->kind = kind;
    op->phase = FILE_PREPARE;
    rex_utf8_validator_init(&op->utf8);
    *out = op;
    if (path.len == 0U || memchr(utf8, 0, path.len) != NULL) {
        free(utf8);
        file_fail(op, "bad_request", "prepare", "file path is empty or contains NUL", NULL);
        return REX_OK;
    }
#if defined(REX_PLATFORM_OS2)
    result = rex_encoding_input((const char *)utf8, &native, err);
    free(utf8);
    if (result != REX_OK) {
        free(native);
        file_fail(
            op,
            result == REX_ERR_NOMEM ? "internal_error" : "bad_request",
            "prepare",
            "file path cannot be represented in the host encoding",
            NULL
        );
        return REX_OK;
    }
#else
    native = (char *)utf8;
#endif
    if (workdir == NULL || workdir[0] == '\0' || absolute_path(native)) {
        op->path = native;
        return REX_OK;
    }
    base_len = strlen(workdir);
    path_len = strlen(native);
    if (path_len > REX_SIZE_MAX - 2U || base_len > REX_SIZE_MAX - path_len - 2U) {
        free(native);
        file_fail(op, "internal_error", "prepare", "file path length overflows", NULL);
        return REX_OK;
    }
    op->path = (char *)malloc(base_len + path_len + 2U);
    if (op->path == NULL) {
        free(native);
        rex_file_op_free(op);
        *out = NULL;
        rex_error_set(err, REX_ERR_NOMEM, "file path allocation failed");
        return REX_ERR_NOMEM;
    }
    memcpy(op->path, workdir, base_len);
    op->path[base_len] = '/';
    memcpy(op->path + base_len + 1U, native, path_len + 1U);
    free(native);
    return REX_OK;
}

void file_fail(
    rex_file_op *op,
    const char *code,
    const char *phase,
    const char *message,
    const rex_fs_error *cause
)
{
    if (op->terminal)
        return;
    op->failure.code = code;
    op->failure.phase = phase;
    rex_strlcpy(op->failure.message, message, sizeof(op->failure.message));
    if (cause != NULL) {
        op->failure.cause = *cause;
        op->failure.has_cause = REX_TRUE;
    }
    /* Cleanup cannot replace the operation's already determined cause. */
    dispose_file(op);
    if (op->kind == FILE_READ)
        op->work.read.output_at = op->work.read.output_len = 0U;
    op->failed = op->terminal = REX_TRUE;
    op->phase = FILE_TERMINAL;
    ++op->progress;
}

int file_close(rex_file_op *op, const char *phase)
{
    rex_fs_error error;
    rex_fs_file *file = op->file;
    rex_result result;
    op->file = NULL;
    result = rex_fs_close_file(file, &error);
    ++op->progress;
    if (result != REX_OK) {
        file_fail(
            op,
            op->kind == FILE_READ ? "file_read_failed" : "file_write_failed",
            phase,
            "unable to close file",
            &error
        );
        return 0;
    }
    return 1;
}

void file_complete(rex_file_op *op)
{
    if (!file_close(op, "close"))
        return;
    op->phase = FILE_TERMINAL;
    op->terminal = REX_TRUE;
    ++op->progress;
}

static int label_equals(const char *data, rex_size len, const char *expected)
{
    rex_size index;
    rex_size expected_len = strlen(expected);

    if (data == NULL || len != expected_len)
        return 0;
    for (index = 0U; index < len; ++index) {
        char value = data[index];
        if (value >= 'A' && value <= 'Z')
            value = (char)(value - 'A' + 'a');
        if (value != expected[index])
            return 0;
    }
    return 1;
}

static rex_bool encoding_is_utf8(rex_str label)
{
    rex_size begin = 0U;
    rex_size end = label.len;

    if (label.data == NULL)
        return REX_FALSE;
    while (begin < end && (unsigned char)label.data[begin] <= 0x20U)
        ++begin;
    while (end > begin && (unsigned char)label.data[end - 1U] <= 0x20U)
        --end;
    label.data += begin;
    label.len = end - begin;
    return label_equals(label.data, label.len, "utf-8")
           || label_equals(label.data, label.len, "utf8")
           || label_equals(label.data, label.len, "ascii")
           || label_equals(label.data, label.len, "us-ascii");
}

static void file_fail_unsupported_encoding(rex_file_op *op, rex_str label)
{
    rex_size length = label.len;

    if (length >= sizeof(op->failure.encoding_storage))
        length = sizeof(op->failure.encoding_storage) - 1U;
    if (length != 0U && label.data != NULL)
        memcpy(op->failure.encoding_storage, label.data, length);
    op->failure.encoding_storage[length] = '\0';
    op->failure.reason = "unsupported_text_encoding";
    op->failure.encoding = op->failure.encoding_storage;
    file_fail(op, "bad_request", "prepare", "unsupported text encoding", NULL);
}

static rex_bool apply_encoding(rex_file_op *op, rex_bool has_encoding, rex_str encoding)
{
    if (!has_encoding || encoding_is_utf8(encoding))
        return REX_TRUE;
    file_fail_unsupported_encoding(op, encoding);
    return REX_FALSE;
}

void file_count_lines(const rex_u8 *bytes, rex_size len, rex_u64 *lines, rex_bool *last_newline)
{
    rex_size index;
    for (index = 0U; index < len; ++index) {
        if (bytes[index] == '\n')
            ++*lines;
        *last_newline = bytes[index] == '\n';
    }
}

rex_result rex_file_op_read_open(
    rex_file_op **out,
    const rex_wire_FileReadRequest *request,
    const char *workdir,
    rex_error *err
)
{
    rex_result result;
    rex_u64 start;
    if (request == NULL)
        return REX_ERR_INVALID;
    result = open_operation(out, FILE_READ, request->path, workdir, err);
    if (result != REX_OK || (*out)->terminal)
        return result;
    if (request->limit == 0U) {
        file_fail(*out, "bad_request", "prepare", "read.limit must be greater than zero", NULL);
        return REX_OK;
    }
    if (!apply_encoding(*out, request->has_encoding, request->encoding))
        return REX_OK;
    start = request->has_offset && request->offset != 0U ? request->offset : 1U;
    (*out)->work.read.start = start;
    (*out)->work.read.end =
        request->limit - 1U > (rex_u64)-1 - start ? (rex_u64)-1 : start + request->limit - 1U;
    (*out)->work.read.line = 1U;
    return REX_OK;
}

rex_result rex_file_op_write_open(
    rex_file_op **out,
    const rex_wire_FileWriteStart *request,
    const char *workdir,
    rex_error *err
)
{
    rex_result result;
    if (request == NULL)
        return REX_ERR_INVALID;
    result = open_operation(out, FILE_WRITE, request->path, workdir, err);
    if (result != REX_OK || (*out)->terminal)
        return result;
    if (!apply_encoding(*out, request->has_encoding, request->encoding))
        return REX_OK;
    (*out)->work.write.expected = request->content_bytes;
    if (request->content_bytes > REX_FILE_OP_MAX_SOURCE_BYTES)
        file_fail(*out, "file_too_large", "receive", "file content exceeds the 4 MiB limit", NULL);
    return REX_OK;
}

rex_result rex_file_op_edit_open(
    rex_file_op **out,
    const rex_wire_FileEditRequest *request,
    const char *workdir,
    rex_error *err
)
{
    rex_result result;
    rex_file_op *op;
    if (request == NULL)
        return REX_ERR_INVALID;
    result = open_operation(out, FILE_EDIT, request->path, workdir, err);
    if (result != REX_OK || (*out)->terminal)
        return result;
    op = *out;
    if (!apply_encoding(op, request->has_encoding, request->encoding))
        return REX_OK;
    op->work.edit.old_len = request->old_string.len;
    op->work.edit.new_len = request->new_string.len;
    op->work.edit.replace_all = request->replace_all;
    result = copy_bytes(request->old_string, &op->work.edit.old_text, err);
    if (result == REX_OK)
        result = copy_bytes(request->new_string, &op->work.edit.new_text, err);
    if (result != REX_OK) {
        rex_file_op_free(op);
        *out = NULL;
        return result;
    }
    if (request->old_string.len == 0U)
        file_fail(op, "bad_request", "prepare", "edit.old_string must not be empty", NULL);
    return REX_OK;
}

static void prepare(rex_file_op *op)
{
    rex_fs_meta meta;
    rex_fs_error error;
    rex_result result = rex_fs_stat(op->path, &meta, &error);
    ++op->progress;
    if (result != REX_OK) {
        if (op->kind == FILE_WRITE && error.reason == REX_FS_REASON_NOT_FOUND) {
            op->work.write.result.created = REX_TRUE;
            op->phase = FILE_OPEN_OUTPUT;
            return;
        }
        file_fail(
            op,
            error.reason == REX_FS_REASON_NOT_FOUND ? "file_missing"
            : op->kind == FILE_WRITE                ? "file_write_failed"
                                                    : "file_read_failed",
            "metadata",
            "unable to access file",
            &error
        );
        return;
    }
    if (meta.kind != REX_FS_KIND_FILE) {
        file_fail(op, "file_not_file", "metadata", "file path is not a regular file", NULL);
        return;
    }
    if (op->kind == FILE_WRITE) {
        /* A fixed UTF-8 overwrite discards the old bytes. Only the incoming
           content is validated, so the old size and encoding do not matter. */
        op->phase = FILE_OPEN_OUTPUT;
        return;
    }
    if (op->kind == FILE_EDIT && meta.size > REX_FILE_OP_MAX_SOURCE_BYTES) {
        file_fail(op, "file_too_large", "prepare", "source file exceeds the 4 MiB limit", NULL);
        return;
    }
    if (rex_fs_open_read(op->path, &op->file, &error) != REX_OK) {
        file_fail(op, "file_read_failed", "read", "unable to open file for reading", &error);
        return;
    }
    if (op->kind == FILE_EDIT) {
        op->work.edit.source_cap = (rex_size)meta.size + 1U;
        op->work.edit.source = (rex_u8 *)malloc(op->work.edit.source_cap);
        if (op->work.edit.source == NULL) {
            file_fail(op, "internal_error", "prepare", "file source allocation failed", NULL);
            return;
        }
    }
    op->phase = op->kind == FILE_READ ? FILE_READ_DATA : FILE_EDIT_LOAD;
}

static void write_data(rex_file_op *op, rex_size *budget)
{
    rex_size available = op->input_len - op->input_at;
    if (available != 0U) {
        rex_size count = REX_MIN(available, *budget), written = 0U;
        rex_fs_error error;
        rex_result result =
            rex_fs_write(op->file, op->input + op->input_at, count, &written, &error);
        if (result == REX_ERR_INTERRUPTED)
            return;
        *budget -= count;
        ++op->progress;
        if (result != REX_OK || written == 0U) {
            file_fail(op, "file_write_failed", "write", "unable to write file content", &error);
            return;
        }
        op->input_at += written;
        if (op->input_at == op->input_len)
            op->input_at = op->input_len = 0U;
    } else if (op->input_end) {
        if (op->work.write.received != op->work.write.expected
            || !rex_utf8_validator_finish(&op->utf8)) {
            file_fail(
                op,
                "bad_request",
                "receive",
                "file write length or UTF-8 tail is incomplete",
                NULL
            );
            return;
        }
        if (op->work.write.received != 0U && !op->work.write.last_newline)
            ++op->work.write.result.line_count;
        file_complete(op);
        --*budget;
    }
}

rex_result rex_file_op_step(rex_file_op *op, rex_size budget, rex_bool *made_progress)
{
    rex_u64 before;
    if (made_progress != NULL)
        *made_progress = REX_FALSE;
    if (op == NULL)
        return REX_ERR_INVALID;
    before = op->progress;
    while (budget != 0U && !op->terminal) {
        rex_u64 previous = op->progress;
        if (op->phase == FILE_PREPARE) {
            prepare(op);
            --budget;
        } else if (op->phase == FILE_READ_DATA)
            file_read_step(op, &budget);
        else if (op->phase == FILE_OPEN_OUTPUT) {
            rex_fs_error error;
            --budget;
            ++op->progress;
            if (rex_fs_open_write(op->path, &op->file, &error) != REX_OK)
                file_fail(
                    op,
                    "file_write_failed",
                    "open",
                    "unable to open file for writing",
                    &error
                );
            else
                op->phase = op->kind == FILE_WRITE ? FILE_WRITE_DATA : FILE_EDIT_OUTPUT;
        } else if (op->phase == FILE_WRITE_DATA)
            write_data(op, &budget);
        else
            file_edit_step(op, &budget);
        if (op->progress == previous)
            break;
    }
    if (made_progress != NULL)
        *made_progress = op->progress != before;
    return REX_OK;
}

rex_result
rex_file_op_write_input(rex_file_op *op, const void *bytes, rex_size len, rex_size *accepted)
{
    rex_size count;
    if (accepted == NULL || op == NULL || op->kind != FILE_WRITE || (len != 0U && bytes == NULL))
        return REX_ERR_INVALID;
    *accepted = 0U;
    if (op->terminal)
        return REX_OK;
    if (op->input_end || (rex_u64)len > op->work.write.expected - op->work.write.received) {
        file_fail(op, "bad_request", "receive", "file write exceeds its declared length", NULL);
        return REX_OK;
    }
    if (op->phase != FILE_WRITE_DATA || op->input_len != 0U)
        return REX_OK;
    count = REX_MIN(len, (rex_size)REX_FILE_OP_INPUT_BYTES - op->work.write.carry_len);
    if (!rex_utf8_validator_feed(&op->utf8, (const rex_u8 *)bytes, count)) {
        file_fail(op, "file_write_failed", "encode", "file content is not valid UTF-8", NULL);
        return REX_OK;
    }
    if (op->work.write.carry_len != 0U)
        memcpy(op->input, op->work.write.carry, op->work.write.carry_len);
    if (count != 0U)
        memcpy(op->input + op->work.write.carry_len, bytes, count);
    op->input_len = op->work.write.carry_len + count - op->utf8.offset;
    op->work.write.carry_len = op->utf8.offset;
    if (op->work.write.carry_len != 0U)
        memcpy(op->work.write.carry, op->input + op->input_len, op->work.write.carry_len);
    op->work.write.received += count;
    file_count_lines(
        (const rex_u8 *)bytes,
        count,
        &op->work.write.result.line_count,
        &op->work.write.last_newline
    );
    *accepted = count;
    if (count != 0U)
        ++op->progress;
    return REX_OK;
}

void rex_file_op_input_end(rex_file_op *op)
{
    if (op != NULL && !op->terminal && op->kind == FILE_WRITE && !op->input_end) {
        op->input_end = REX_TRUE;
        ++op->progress;
    }
}

rex_view rex_file_op_output(const rex_file_op *op)
{
    rex_view view;
    view.data = NULL;
    view.len = 0U;
    if (op != NULL && op->kind == FILE_READ && !op->failed) {
        view.data = op->work.read.output + op->work.read.output_at;
        view.len = op->work.read.output_len - op->work.read.output_at;
    }
    return view;
}

void rex_file_op_output_consume(rex_file_op *op, rex_size len)
{
    if (op == NULL || op->kind != FILE_READ)
        return;
    if (len > op->work.read.output_len - op->work.read.output_at)
        len = op->work.read.output_len - op->work.read.output_at;
    op->work.read.output_at += len;
    if (op->work.read.output_at == op->work.read.output_len)
        op->work.read.output_at = op->work.read.output_len = 0U;
    if (len != 0U)
        ++op->progress;
}

int rex_file_op_done(const rex_file_op *op)
{
    return op != NULL && op->terminal && (op->kind != FILE_READ || op->work.read.output_len == 0U);
}
int rex_file_op_failed(const rex_file_op *op)
{
    return op != NULL && op->failed;
}
const rex_file_failure *rex_file_op_failure(const rex_file_op *op)
{
    return &op->failure;
}
const rex_wire_FileReadComplete *rex_file_op_read_result(const rex_file_op *op)
{
    return &op->work.read.result;
}
const rex_wire_FileWriteResponse *rex_file_op_write_result(const rex_file_op *op)
{
    return &op->work.write.result;
}
const rex_wire_FileEditResponse *rex_file_op_edit_result(const rex_file_op *op)
{
    return &op->work.edit.result;
}
void rex_file_op_cancel(rex_file_op *op, const char *code, const char *message)
{
    if (op != NULL)
        file_fail(op, code, "cancel", message, NULL);
}
void rex_file_op_free(rex_file_op *op)
{
    if (op == NULL)
        return;
    dispose_file(op);
    if (op->kind == FILE_EDIT) {
        free(op->work.edit.source);
        free(op->work.edit.old_text);
        free(op->work.edit.new_text);
    }
    free(op->path);
    free(op);
}
