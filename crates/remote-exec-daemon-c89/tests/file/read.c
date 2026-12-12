#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../support/file_fixture.h"

static void read_lines(void)
{
    static const struct {
        const char *source;
        rex_u64 offset, limit;
        const char *output;
        rex_u64 returned, total;
        rex_bool eof;
    } cases[] = {
        {"one\r\ntwo\nthree\n",
         0U,
         2U,
         "1: one\n2: two\n\n(showing lines 1-2; total lines unknown)",
         2U,
         0U,
         REX_FALSE},
        {"a\r\nb", 2U, 1U, "2: b\n\n(EOF reached, file has 2 lines)", 1U, 2U, REX_TRUE},
        {"a\r\nb\n", 99U, 1U, "(offset out of range, file only has 2 lines)", 0U, 2U, REX_TRUE},
        {"", 1U, 1U, "(file is empty)", 0U, 0U, REX_TRUE},
        {"\n\n", 1U, 3U, "1: \n2: \n\n(EOF reached, file has 2 lines)", 2U, 2U, REX_TRUE},
        {"a\rb\r", 1U, 1U, "1: a\rb\r\n\n(EOF reached, file has 1 lines)", 1U, 1U, REX_TRUE}
    };
    char directory[256], path[300];
    unsigned index;
    ff_directory(directory, sizeof(directory));
    snprintf(path, sizeof(path), "%s/file", directory);
    for (index = 0U; index < REX_ARRAY_SIZE(cases); ++index) {
        rex_file_op *op;
        rex_buf output;
        const rex_wire_FileReadComplete *result;
        ff_write(path, cases[index].source, strlen(cases[index].source));
        op = ff_read("file", directory, cases[index].offset, cases[index].limit);
        rex_buf_init(&output);
        ff_collect(op, &output, 1U);
        CHECK(!rex_file_op_failed(op));
        CHECK(output.len == strlen(cases[index].output));
        CHECK(memcmp(output.data, cases[index].output, output.len) == 0);
        result = rex_file_op_read_result(op);
        CHECK(result->lines_returned == cases[index].returned && result->eof == cases[index].eof);
        CHECK(result->has_total_lines == result->eof && result->total_lines == cases[index].total);
        rex_buf_free(&output);
        rex_file_op_free(op);
    }
    ff_remove(directory, path);
}

static void read_boundaries_and_backpressure(void)
{
    char directory[256], path[300];
    rex_u8 *source = (rex_u8 *)malloc(70000U);
    rex_file_op *op;
    rex_buf output;
    rex_view view;
    rex_bool progress;
    unsigned round;
    CHECK(source != NULL);
    memset(source, 'x', 70000U);
    source[65535U] = '\n';
    memcpy(source + 65536U, "selected\r\n", 10U);
    source[69999U] = 0xffU;
    ff_directory(directory, sizeof(directory));
    snprintf(path, sizeof(path), "%s/file", directory);
    ff_write(path, source, 70000U);
    op = ff_read(path, NULL, 2U, 1U);
    for (round = 0U; round < 1000U; ++round) {
        ff_step(op, 4096U);
        if (rex_file_op_output(op).len != 0U)
            break;
    }
    view = rex_file_op_output(op);
    CHECK(view.len != 0U);
    CHECK(rex_file_op_step(op, 4096U, &progress) == REX_OK && !progress);
    CHECK(rex_file_op_output(op).data == view.data && rex_file_op_output(op).len == view.len);
    rex_buf_init(&output);
    ff_collect(op, &output, 7U);
    CHECK(!rex_file_op_failed(op));
    CHECK(output.len == strlen("2: selected\n\n(showing lines 2-2; total lines unknown)"));
    CHECK(
        memcmp(output.data, "2: selected\n\n(showing lines 2-2; total lines unknown)", output.len)
        == 0
    );
    rex_buf_free(&output);
    rex_file_op_free(op);
    free(source);
    ff_remove(directory, path);
}

static void read_utf8_bom_nul_and_failure(void)
{
    static const rex_u8 source[] = {0xefU, 0xbbU, 0xbfU, 'a', 0U, 0xe2U, 0x82U, 0xacU, '\n'};
    static const rex_u8 bad[] = {'o', 'k', '\n', 0xe2U, 0x82U};
    char directory[256], path[300];
    rex_file_op *op;
    rex_buf output;
    ff_directory(directory, sizeof(directory));
    snprintf(path, sizeof(path), "%s/file", directory);
    ff_write(path, source, sizeof(source));
    op = ff_read(path, NULL, 1U, 2U);
    rex_buf_init(&output);
    ff_collect(op, &output, 1U);
    CHECK(!rex_file_op_failed(op));
    CHECK(memcmp(output.data, "1: ", 3U) == 0);
    CHECK(memcmp(output.data + 3U, source, sizeof(source) - 1U) == 0);
    rex_buf_free(&output);
    rex_file_op_free(op);
    ff_write(path, bad, sizeof(bad));
    op = ff_read(path, NULL, 1U, 10U);
    rex_buf_init(&output);
    ff_collect(op, &output, 4096U);
    ff_failure(op, "file_decode_failed");
    rex_buf_free(&output);
    rex_file_op_free(op);
    ff_remove(directory, path);
}

static void read_encoding_labels(void)
{
    static const char *accepted[] = {"utf-8", "UTF8", " ascii ", "US-ASCII"};
    static const char *rejected[] = {"", "no-such-codec", "utf-8//ignore", "utf-8//translit"};
    char directory[256], path[300];
    unsigned index;
    ff_directory(directory, sizeof(directory));
    snprintf(path, sizeof(path), "%s/file", directory);
    ff_write(path, "one\ntwo\n", 8U);
    for (index = 0U; index < REX_ARRAY_SIZE(accepted); ++index) {
        rex_file_op *op = ff_read_encoding("file", directory, 1U, 1U, accepted[index]);
        rex_buf output;
        rex_buf_init(&output);
        ff_collect(op, &output, 1U);
        CHECK(!rex_file_op_failed(op));
        CHECK(output.len != 0U && memcmp(output.data, "1: one", 6U) == 0);
        rex_buf_free(&output);
        rex_file_op_free(op);
    }
    for (index = 0U; index < REX_ARRAY_SIZE(rejected); ++index) {
        rex_file_op *op = ff_read_encoding("file", directory, 1U, 1U, rejected[index]);
        ff_finish(op, 1U);
        ff_failure_encoding(op, rejected[index]);
        rex_file_op_free(op);
    }
    ff_remove(directory, path);
}

static const test_case cases[] = {
    {"file_read_lines", read_lines},
    {"file_read_boundaries_and_backpressure", read_boundaries_and_backpressure},
    {"file_read_utf8_bom_nul_and_failure", read_utf8_bom_nul_and_failure},
    {"file_read_encoding_labels", read_encoding_labels}
};
const test_case_group file_read_cases = {cases, REX_ARRAY_SIZE(cases)};
