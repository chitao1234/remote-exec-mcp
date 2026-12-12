#ifndef FILE_FIXTURE_H
#define FILE_FIXTURE_H

#include "rex/rex_file_ops.h"
#include "../support/test_case.h"

#define CHECK(condition) \
    do { \
        if (!(condition)) \
            ff_fail(__FILE__, __LINE__, #condition); \
    } while (0)
void ff_fail(const char *file, unsigned line, const char *condition);
rex_str ff_str(const char *text);
rex_str ff_bytes(const void *text, rex_size len);
void ff_directory(char *path, rex_size capacity);
void ff_write(const char *path, const void *bytes, rex_size len);
void ff_expect(const char *path, const void *bytes, rex_size len);
void ff_remove(const char *directory, const char *path);
void ff_step(rex_file_op *op, rex_size budget);
void ff_finish(rex_file_op *op, rex_size budget);
void ff_failure(rex_file_op *op, const char *code);
rex_file_op *ff_read(const char *path, const char *base, rex_u64 offset, rex_u64 limit);
rex_file_op *ff_read_encoding(
    const char *path,
    const char *base,
    rex_u64 offset,
    rex_u64 limit,
    const char *encoding
);
rex_file_op *ff_write_open(const char *path, const char *base, rex_u64 length);
rex_file_op *
ff_write_open_encoding(const char *path, const char *base, rex_u64 length, const char *encoding);
rex_file_op *ff_edit(
    const char *path,
    const void *old,
    rex_size old_len,
    const void *replacement,
    rex_size new_len,
    rex_bool all
);
rex_file_op *ff_edit_encoding(
    const char *path,
    const void *old,
    rex_size old_len,
    const void *replacement,
    rex_size new_len,
    rex_bool all,
    const char *encoding
);
void ff_failure_encoding(rex_file_op *op, const char *encoding);
void ff_feed(rex_file_op *op, const void *bytes, rex_size len, rex_size budget);
void ff_collect(rex_file_op *op, rex_buf *output, rex_size budget);

extern const test_case_group file_read_cases;
extern const test_case_group file_write_cases;
extern const test_case_group file_edit_cases;
extern const test_case_group file_encoding_cases;
#endif
