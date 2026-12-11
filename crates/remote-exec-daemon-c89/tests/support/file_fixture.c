#include "file_fixture.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "rex/rex_fs_test.h"

void ff_fail(const char *file, unsigned line, const char *condition)
{
    fprintf(stderr, "FAIL %s:%u: %s\n", file, line, condition);
    exit(1);
}
rex_str ff_bytes(const void *bytes, rex_size len)
{
    rex_str text;
    text.data = (char *)bytes;
    text.len = len;
    return text;
}
rex_str ff_str(const char *text)
{
    return ff_bytes(text, strlen(text));
}
void ff_directory(char *path, rex_size capacity)
{
    static unsigned counter;
    char base[512];
    unsigned attempt;
    rex_fs_test_transfer_reset();
    CHECK(rex_fs_realpath(".", base, sizeof(base), NULL) == REX_OK);
    for (attempt = 0U; attempt < 100U; ++attempt) {
        int length = snprintf(path, capacity, "%s/rex-file-%u", base, counter++);
        CHECK(length > 0 && (rex_size)length < capacity);
        if (rex_fs_mkdir(path, 0755U, NULL) == REX_OK)
            return;
    }
    CHECK(0);
}
void ff_write(const char *path, const void *bytes, rex_size len)
{
    rex_fs_file *file = NULL;
    rex_size at = 0U;
    CHECK(rex_fs_open_write(path, &file, NULL) == REX_OK);
    while (at < len) {
        rex_size written = 0U;
        CHECK(rex_fs_write(file, (const rex_u8 *)bytes + at, len - at, &written, NULL) == REX_OK);
        CHECK(written != 0U);
        at += written;
    }
    CHECK(rex_fs_close_file(file, NULL) == REX_OK);
}
void ff_expect(const char *path, const void *bytes, rex_size len)
{
    rex_fs_file *file = NULL;
    rex_u8 buffer[4096];
    rex_size at = 0U, got = 0U;
    CHECK(rex_fs_open_read(path, &file, NULL) == REX_OK);
    do {
        CHECK(rex_fs_read(file, buffer, sizeof(buffer), &got, NULL) == REX_OK);
        if (got > len - at)
            fprintf(
                stderr,
                "file %s: expected %lu bytes, got at least %lu\n",
                path,
                (unsigned long)len,
                (unsigned long)(at + got)
            );
        CHECK(got <= len - at);
        CHECK(got == 0U || memcmp(buffer, (const rex_u8 *)bytes + at, got) == 0);
        at += got;
    } while (got != 0U);
    CHECK(at == len);
    CHECK(rex_fs_close_file(file, NULL) == REX_OK);
}
void ff_remove(const char *directory, const char *path)
{
    rex_fs_meta meta;
    rex_fs_test_transfer_reset();
    if (path != NULL && rex_fs_stat(path, &meta, NULL) == REX_OK)
        CHECK(rex_fs_unlink(path, NULL) == REX_OK);
    CHECK(rex_fs_rmdir(directory, NULL) == REX_OK);
}
void ff_step(rex_file_op *op, rex_size budget)
{
    CHECK(rex_file_op_step(op, budget, NULL) == REX_OK);
}
void ff_finish(rex_file_op *op, rex_size budget)
{
    unsigned round = 0U;
    while (!rex_file_op_done(op) && round++ < 10000000U)
        ff_step(op, budget);
    CHECK(rex_file_op_done(op));
}
void ff_failure(rex_file_op *op, const char *code)
{
    CHECK(rex_file_op_done(op) && rex_file_op_failed(op));
    if (strcmp(rex_file_op_failure(op)->code, code) != 0)
        fprintf(stderr, "expected %s got %s\n", code, rex_file_op_failure(op)->code);
    CHECK(strcmp(rex_file_op_failure(op)->code, code) == 0);
}
rex_file_op *ff_read_encoding(
    const char *path,
    const char *base,
    rex_u64 offset,
    rex_u64 limit,
    const char *encoding
)
{
    rex_wire_FileReadRequest request;
    rex_file_op *op = NULL;
    memset(&request, 0, sizeof(request));
    request.path = ff_str(path);
    request.has_offset = REX_TRUE;
    request.offset = offset;
    request.limit = limit;
    if (encoding != NULL) {
        request.has_encoding = REX_TRUE;
        request.encoding = ff_str(encoding);
    }
    CHECK(rex_file_op_read_open(&op, &request, base, NULL) == REX_OK && op != NULL);
    return op;
}
rex_file_op *ff_read(const char *path, const char *base, rex_u64 offset, rex_u64 limit)
{
    return ff_read_encoding(path, base, offset, limit, NULL);
}
rex_file_op *
ff_write_open_encoding(const char *path, const char *base, rex_u64 length, const char *encoding)
{
    rex_wire_FileWriteStart request;
    rex_file_op *op = NULL;
    memset(&request, 0, sizeof(request));
    request.path = ff_str(path);
    request.content_bytes = length;
    if (encoding != NULL) {
        request.has_encoding = REX_TRUE;
        request.encoding = ff_str(encoding);
    }
    CHECK(rex_file_op_write_open(&op, &request, base, NULL) == REX_OK && op != NULL);
    return op;
}
rex_file_op *ff_write_open(const char *path, const char *base, rex_u64 length)
{
    return ff_write_open_encoding(path, base, length, NULL);
}
rex_file_op *ff_edit_encoding(
    const char *path,
    const void *old,
    rex_size old_len,
    const void *replacement,
    rex_size new_len,
    rex_bool all,
    const char *encoding
)
{
    rex_wire_FileEditRequest request;
    rex_file_op *op = NULL;
    memset(&request, 0, sizeof(request));
    request.path = ff_str(path);
    request.old_string = ff_bytes(old, old_len);
    request.new_string = ff_bytes(replacement, new_len);
    request.replace_all = all;
    if (encoding != NULL) {
        request.has_encoding = REX_TRUE;
        request.encoding = ff_str(encoding);
    }
    CHECK(rex_file_op_edit_open(&op, &request, NULL, NULL) == REX_OK && op != NULL);
    return op;
}
rex_file_op *ff_edit(
    const char *path,
    const void *old,
    rex_size old_len,
    const void *replacement,
    rex_size new_len,
    rex_bool all
)
{
    return ff_edit_encoding(path, old, old_len, replacement, new_len, all, NULL);
}
void ff_failure_encoding(rex_file_op *op, const char *encoding)
{
    const rex_file_failure *failure;
    ff_failure(op, "bad_request");
    failure = rex_file_op_failure(op);
    CHECK(failure->reason != NULL && strcmp(failure->reason, "unsupported_text_encoding") == 0);
    CHECK(failure->encoding != NULL && strcmp(failure->encoding, encoding) == 0);
}
void ff_feed(rex_file_op *op, const void *bytes, rex_size len, rex_size budget)
{
    rex_size at = 0U;
    unsigned round = 0U;
    while (at < len && !rex_file_op_done(op) && round++ < 10000000U) {
        rex_size accepted = 0U;
        CHECK(
            rex_file_op_write_input(op, (const rex_u8 *)bytes + at, len - at, &accepted) == REX_OK
        );
        at += accepted;
        ff_step(op, budget);
    }
    CHECK(at == len || rex_file_op_failed(op));
}
void ff_collect(rex_file_op *op, rex_buf *output, rex_size budget)
{
    unsigned round = 0U;
    while (!rex_file_op_done(op) && round++ < 10000000U) {
        rex_view view;
        ff_step(op, budget);
        view = rex_file_op_output(op);
        CHECK(rex_buf_append(output, view.data, view.len, NULL) == REX_OK);
        rex_file_op_output_consume(op, view.len);
    }
    CHECK(rex_file_op_done(op));
}
