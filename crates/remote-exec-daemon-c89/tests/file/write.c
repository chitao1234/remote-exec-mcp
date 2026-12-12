#include <stdio.h>
#include <string.h>
#include "rex/rex_fs_test.h"
#include "../support/file_fixture.h"

static void write_split_utf8_and_fin(void)
{
    static const rex_u8 content[] = {'a', 0U, 0xe2U, 0x82U, 0xacU, '\r', '\n', 'b'};
    char directory[256], path[300];
    rex_file_op *op;
    rex_bool progress;
    rex_size index;
    ff_directory(directory, sizeof(directory));
    snprintf(path, sizeof(path), "%s/file", directory);
    op = ff_write_open("file", directory, sizeof(content));
    for (index = 0U; index < sizeof(content); ++index)
        ff_feed(op, content + index, 1U, 1U);
    ff_step(op, 4096U);
    CHECK(!rex_file_op_done(op));
    CHECK(rex_file_op_step(op, 4096U, &progress) == REX_OK && !progress);
    rex_file_op_input_end(op);
    ff_finish(op, 1U);
    CHECK(!rex_file_op_failed(op));
    CHECK(rex_file_op_write_result(op)->created && rex_file_op_write_result(op)->line_count == 2U);
    ff_expect(path, content, sizeof(content));
    rex_file_op_free(op);
    op = ff_write_open(path, NULL, 0U);
    rex_file_op_input_end(op);
    ff_finish(op, 1U);
    CHECK(!rex_file_op_failed(op) && !rex_file_op_write_result(op)->created);
    CHECK(rex_file_op_write_result(op)->line_count == 0U);
    ff_expect(path, "", 0U);
    rex_file_op_free(op);
    ff_remove(directory, path);
}

static void write_preflight_and_partial_errors(void)
{
    char directory[256], path[300];
    static const rex_u8 bad[] = {0xffU};
    static const rex_u8 tail[] = {'o', 'k', 0xe2U};
    rex_file_op *op;
    rex_size accepted;
    ff_directory(directory, sizeof(directory));
    snprintf(path, sizeof(path), "%s/file", directory);
    ff_write(path, bad, sizeof(bad));
    op = ff_write_open(path, NULL, 0U);
    rex_file_op_input_end(op);
    ff_finish(op, 1U);
    CHECK(!rex_file_op_failed(op));
    ff_expect(path, "", 0U);
    rex_file_op_free(op);
    ff_write(path, "original", 8U);
    op = ff_write_open(path, NULL, sizeof(tail));
    ff_feed(op, tail, sizeof(tail), 7U);
    rex_file_op_input_end(op);
    ff_finish(op, 1U);
    ff_failure(op, "bad_request");
    ff_expect(path, "ok", 2U); /* The incomplete code point never reached disk. */
    rex_file_op_free(op);
    op = ff_write_open(path, NULL, 1U);
    ff_step(op, 4096U);
    ff_step(op, 4096U);
    ff_step(op, 4096U);
    CHECK(rex_file_op_write_input(op, "xx", 2U, &accepted) == REX_OK && accepted == 0U);
    ff_failure(op, "bad_request");
    ff_expect(path, "", 0U);
    rex_file_op_free(op);
    ff_remove(directory, path);
}

static void write_cancel_and_close_failure(void)
{
    char directory[256], path[300], nested[340];
    rex_file_op *op;
    ff_directory(directory, sizeof(directory));
    snprintf(path, sizeof(path), "%s/file", directory);
    ff_write(path, "original", 8U);
    op = ff_write_open(path, NULL, 3U);
    rex_file_op_cancel(op, "request_timeout", "cancelled before prepare");
    ff_failure(op, "request_timeout");
    ff_expect(path, "original", 8U);
    rex_file_op_free(op);
    op = ff_write_open(path, NULL, 3U);
    ff_feed(op, "new", 3U, 4096U);
    rex_fs_test_transfer_reset();
    rex_fs_test_fail_next_close_file();
    rex_file_op_input_end(op);
    ff_finish(op, 7U);
    ff_failure(op, "file_write_failed");
    CHECK(rex_file_op_failure(op)->has_cause && rex_fs_test_close_file_calls() == 1U);
    rex_file_op_free(op);
    CHECK(rex_fs_test_close_file_calls() == 1U);
    ff_expect(path, "new", 3U);
    snprintf(nested, sizeof(nested), "%s/missing/child", directory);
    op = ff_write_open(nested, NULL, 0U);
    rex_file_op_input_end(op);
    ff_finish(op, 1U);
    ff_failure(op, "file_write_failed");
    rex_file_op_free(op);
    ff_remove(directory, path);
}

static void write_encoding_labels_and_overwrite(void)
{
    static const rex_u8 invalid[] = {0xffU, 0xfeU, 'x'};
    static const char *accepted[] = {"utf-8", "ASCII", " us-ascii "};
    static const char *rejected[] = {"", "no-such-codec", "utf-8//ignore"};
    char directory[256], path[300];
    unsigned index;
    rex_file_op *op;
    ff_directory(directory, sizeof(directory));
    snprintf(path, sizeof(path), "%s/file", directory);
    ff_write(path, invalid, sizeof(invalid));
    op = ff_write_open(path, NULL, 4U);
    ff_feed(op, "new\n", 4U, 4U);
    rex_file_op_input_end(op);
    ff_finish(op, 4U);
    CHECK(!rex_file_op_failed(op));
    ff_expect(path, "new\n", 4U);
    rex_file_op_free(op);
    for (index = 0U; index < REX_ARRAY_SIZE(accepted); ++index) {
        op = ff_write_open_encoding(path, NULL, 0U, accepted[index]);
        rex_file_op_input_end(op);
        ff_finish(op, 1U);
        CHECK(!rex_file_op_failed(op));
        ff_expect(path, "", 0U);
        rex_file_op_free(op);
    }
    ff_write(path, "keep", 4U);
    for (index = 0U; index < REX_ARRAY_SIZE(rejected); ++index) {
        op = ff_write_open_encoding(path, NULL, 0U, rejected[index]);
        ff_finish(op, 1U);
        ff_failure_encoding(op, rejected[index]);
        ff_expect(path, "keep", 4U);
        rex_file_op_free(op);
    }
    ff_remove(directory, path);
}

static const test_case cases[] = {
    {"file_write_split_utf8_and_fin", write_split_utf8_and_fin},
    {"file_write_preflight_and_partial_errors", write_preflight_and_partial_errors},
    {"file_write_cancel_and_close_failure", write_cancel_and_close_failure},
    {"file_write_encoding_labels_and_overwrite", write_encoding_labels_and_overwrite}
};
const test_case_group file_write_cases = {cases, REX_ARRAY_SIZE(cases)};
