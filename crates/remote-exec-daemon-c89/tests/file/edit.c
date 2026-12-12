#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../support/file_fixture.h"

static void edit_exact_matches(void)
{
    static const struct {
        const char *source, *old, *replacement, *expected, *error;
        rex_bool all;
        rex_u64 replacements, lines;
    } cases[] = {
        {"red blue red\n", "red", "green", "green blue green\n", NULL, REX_TRUE, 2U, 1U},
        {"red blue red\n",
         "red",
         "green",
         "red blue red\n",
         "file_old_string_ambiguous",
         REX_FALSE,
         0U,
         0U},
        {"unchanged", "missing", "x", "unchanged", "file_old_string_not_found", REX_TRUE, 0U, 0U},
        {"unchanged", "", "x", "unchanged", "bad_request", REX_TRUE, 0U, 0U},
        {"aaa", "aa", "X", "Xa", NULL, REX_TRUE, 1U, 1U},
        {"a\r\nb\n", "a\n", "x", "a\r\nb\n", "file_old_string_not_found", REX_TRUE, 0U, 0U},
        {"remove", "remove", "", "", NULL, REX_FALSE, 1U, 0U},
        {"a", "a", "\n\nx", "\n\nx", NULL, REX_FALSE, 1U, 3U}
    };
    char directory[256], path[300];
    unsigned index;
    ff_directory(directory, sizeof(directory));
    snprintf(path, sizeof(path), "%s/file", directory);
    for (index = 0U; index < REX_ARRAY_SIZE(cases); ++index) {
        rex_file_op *op;
        ff_write(path, cases[index].source, strlen(cases[index].source));
        op = ff_edit(
            path,
            cases[index].old,
            strlen(cases[index].old),
            cases[index].replacement,
            strlen(cases[index].replacement),
            cases[index].all
        );
        ff_finish(op, 1U);
        if (cases[index].error != NULL)
            ff_failure(op, cases[index].error);
        else {
            CHECK(!rex_file_op_failed(op));
            CHECK(rex_file_op_edit_result(op)->replacements == cases[index].replacements);
            CHECK(rex_file_op_edit_result(op)->line_count == cases[index].lines);
        }
        ff_expect(path, cases[index].expected, strlen(cases[index].expected));
        rex_file_op_free(op);
    }
    ff_remove(directory, path);
}

static void edit_independent_operations_and_nul(void)
{
    static const rex_u8 source[] = {'a', 0U, 'b', '\n', 'a', 0U, 'b'};
    static const rex_u8 old[] = {'a', 0U};
    static const rex_u8 result[] = {'X', 'b', '\n', 'X', 'b'};
    char directory[256], first[300], second[300];
    rex_file_op *one, *two;
    unsigned round = 0U;
    ff_directory(directory, sizeof(directory));
    snprintf(first, sizeof(first), "%s/first", directory);
    snprintf(second, sizeof(second), "%s/second", directory);
    ff_write(first, source, sizeof(source));
    ff_write(second, "one", 3U);
    one = ff_edit(first, old, sizeof(old), "X", 1U, REX_TRUE);
    two = ff_edit(second, "one", 3U, "two", 3U, REX_FALSE);
    while ((!rex_file_op_done(one) || !rex_file_op_done(two)) && round++ < 10000U) {
        ff_step(one, 1U);
        ff_step(two, 2U);
    }
    CHECK(rex_file_op_done(one) && rex_file_op_done(two));
    CHECK(!rex_file_op_failed(one) && !rex_file_op_failed(two));
    ff_expect(first, result, sizeof(result));
    ff_expect(second, "two", 3U);
    CHECK(rex_file_op_edit_result(one)->line_count == 2U);
    rex_file_op_free(one);
    rex_file_op_free(two);
    CHECK(rex_fs_unlink(second, NULL) == REX_OK);
    ff_remove(directory, first);
}

static void edit_long_prefix_and_large_result(void)
{
    char directory[256], path[300];
    rex_u8 *source = (rex_u8 *)malloc(65536U);
    rex_u8 *needle = (rex_u8 *)malloc(32768U);
    rex_u8 *replacement = (rex_u8 *)malloc(1100U);
    rex_file_op *op;
    rex_fs_meta meta;
    unsigned index;
    CHECK(source != NULL && needle != NULL && replacement != NULL);
    ff_directory(directory, sizeof(directory));
    snprintf(path, sizeof(path), "%s/file", directory);
    memset(source, 'a', 65536U);
    memset(needle, 'a', 32768U);
    needle[32767U] = 'b';
    ff_write(path, source, 65536U);
    op = ff_edit(path, needle, 32768U, "x", 1U, REX_TRUE);
    ff_finish(op, 17U);
    ff_failure(op, "file_old_string_not_found");
    rex_file_op_free(op);
    ff_expect(path, source, 65536U);
    memset(replacement, 'b', 1100U);
    replacement[1] = '\n';
    ff_write(path, source, 4096U);
    op = ff_edit(path, "a", 1U, replacement, 1100U, REX_TRUE);
    ff_finish(op, 4096U);
    CHECK(!rex_file_op_failed(op));
    CHECK(rex_file_op_edit_result(op)->replacements == 4096U);
    CHECK(rex_fs_stat(path, &meta, NULL) == REX_OK && meta.size == 4096U * 1100U);
    rex_file_op_free(op);
    op = ff_edit(path, "b", 1U, "x", 1U, REX_TRUE);
    ff_finish(op, 4096U);
    ff_failure(op, "file_too_large");
    rex_file_op_free(op);
    op = ff_write_open(path, NULL, 0U);
    rex_file_op_input_end(op);
    ff_finish(op, 4096U);
    CHECK(!rex_file_op_failed(op));
    ff_expect(path, "", 0U);
    rex_file_op_free(op);
    memset(source, 'a', 65536U);
    for (index = 1U; index < 65536U; index += 2U)
        source[index] = '\n';
    ff_write(path, source, 65536U);
    op = ff_read(path, NULL, 1U, 1U);
    {
        rex_buf output;
        rex_buf_init(&output);
        ff_collect(op, &output, 4096U);
        CHECK(!rex_file_op_failed(op) && !rex_file_op_read_result(op)->eof);
        CHECK(output.len < 100U);
        rex_buf_free(&output);
    }
    rex_file_op_free(op);
    free(source);
    free(needle);
    free(replacement);
    ff_remove(directory, path);
}

static void edit_encoding_labels(void)
{
    static const char *accepted[] = {"utf-8", "UTF8", "ascii"};
    static const char *rejected[] = {"", "no-such-codec", "utf-8//ignore"};
    char directory[256], path[300];
    unsigned index;
    rex_file_op *op;
    ff_directory(directory, sizeof(directory));
    snprintf(path, sizeof(path), "%s/file", directory);
    for (index = 0U; index < REX_ARRAY_SIZE(accepted); ++index) {
        ff_write(path, "needle\n", 7U);
        op = ff_edit_encoding(path, "needle", 6U, "edited", 6U, REX_FALSE, accepted[index]);
        ff_finish(op, 1U);
        CHECK(!rex_file_op_failed(op));
        ff_expect(path, "edited\n", 7U);
        rex_file_op_free(op);
    }
    for (index = 0U; index < REX_ARRAY_SIZE(rejected); ++index) {
        ff_write(path, "needle\n", 7U);
        op = ff_edit_encoding(path, "needle", 6U, "edited", 6U, REX_FALSE, rejected[index]);
        ff_finish(op, 1U);
        ff_failure_encoding(op, rejected[index]);
        ff_expect(path, "needle\n", 7U);
        rex_file_op_free(op);
    }
    ff_remove(directory, path);
}

static const test_case cases[] = {
    {"file_edit_exact_matches", edit_exact_matches},
    {"file_edit_independent_operations_and_nul", edit_independent_operations_and_nul},
    {"file_edit_long_prefix_and_large_result", edit_long_prefix_and_large_result},
    {"file_edit_encoding_labels", edit_encoding_labels}
};
const test_case_group file_edit_cases = {cases, REX_ARRAY_SIZE(cases)};
