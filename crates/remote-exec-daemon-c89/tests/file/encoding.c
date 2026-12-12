#include "../support/file_fixture.h"
#include <stdio.h>
#include <string.h>

static void file_encodings(void)
{
    static const rex_u8 chinese[] = {0xe4, 0xb8, 0xad, '\n'};
    static const rex_u8 gb[] = {0xd6, 0xd0, '\n'};
    static const rex_u8 big5[] = {0xa4, 0xa4, '\n'};
    static const rex_u8 western[] = {0x63, 0x61, 0x66, 0xc3, 0xa9, '\n'};
    static const rex_u8 cp1252[] = {0x63, 0x61, 0x66, 0xe9, '\n'};
    static const rex_u8 emoji[] = {'a', 0xf0, 0x9f, 0x98, 0x80, '\n'};
    static const rex_u8 le[] = {'a', 0, 0x3d, 0xd8, 0x00, 0xde, '\n', 0};
    static const rex_u8 be[] = {0, 'a', 0xd8, 0x3d, 0xde, 0x00, 0, '\n'};
    static const rex_u8 bom_text[] = {0xef, 0xbb, 0xbf, 'a', '\n'};
    static const rex_u8 bom_le[] = {0xff, 0xfe, 'a', 0, '\n', 0};
    static const struct {
        const char *label;
        const rex_u8 *utf8;
        rex_size utf8_len;
        const rex_u8 *encoded;
        rex_size encoded_len;
    } cases[] = {
        {"GBK", chinese, sizeof(chinese), gb, sizeof(gb)},
        {"gb18030", chinese, sizeof(chinese), gb, sizeof(gb)},
#if defined(REX_PLATFORM_OS2)
        {"IBM-950", chinese, sizeof(chinese), big5, sizeof(big5)},
#else
        {"CP950", chinese, sizeof(chinese), big5, sizeof(big5)},
#endif
        {"windows-1252", western, sizeof(western), cp1252, sizeof(cp1252)},
        {"utf-16le", emoji, sizeof(emoji), le, sizeof(le)},
        {"utf-16be", emoji, sizeof(emoji), be, sizeof(be)},
        {"utf-16le", bom_text, sizeof(bom_text), bom_le, sizeof(bom_le)}
    };
    char directory[256], path[300];
    unsigned index;
    ff_directory(directory, sizeof(directory));
    snprintf(path, sizeof(path), "%s/file", directory);
    for (index = 0U; index < REX_ARRAY_SIZE(cases); ++index) {
        rex_file_op *op;
        rex_buf output;
        rex_size i;
        /* One-byte input and write budgets split UTF-8, DBCS, UTF-16 and
           encoded output, using independent expected file byte vectors. */
        op = ff_write_open_encoding(path, NULL, cases[index].utf8_len, cases[index].label);
        for (i = 0U; i < cases[index].utf8_len; ++i)
            ff_feed(op, cases[index].utf8 + i, 1U, 1U);
        rex_file_op_input_end(op);
        ff_finish(op, 1U);
        CHECK(!rex_file_op_failed(op));
        CHECK(rex_file_op_write_result(op)->line_count == 1U);
        ff_expect(path, cases[index].encoded, cases[index].encoded_len);
        rex_file_op_free(op);
        op = ff_read_encoding(path, NULL, 1U, 2U, cases[index].label);
        rex_buf_init(&output);
        ff_collect(op, &output, 1U);
        CHECK(!rex_file_op_failed(op));
        CHECK(output.len > 3U + cases[index].utf8_len);
        CHECK(memcmp(output.data, "1: ", 3U) == 0);
        CHECK(memcmp(output.data + 3U, cases[index].utf8, cases[index].utf8_len - 1U) == 0);
        rex_buf_free(&output);
        rex_file_op_free(op);
        /* The same converter continues through retained and replaced pieces. */
        op = ff_edit_encoding(
            path,
            cases[index].utf8,
            cases[index].utf8_len - 1U,
            "edited",
            6U,
            REX_FALSE,
            cases[index].label
        );
        ff_finish(op, 1U);
        CHECK(!rex_file_op_failed(op));
        CHECK(rex_file_op_edit_result(op)->line_count == 1U);
        rex_file_op_free(op);
        op = ff_read_encoding(path, NULL, 1U, 2U, cases[index].label);
        rex_buf_init(&output);
        ff_collect(op, &output, 1U);
        CHECK(!rex_file_op_failed(op));
        CHECK(output.len >= 9U && memcmp(output.data, "1: edited", 9U) == 0);
        rex_buf_free(&output);
        rex_file_op_free(op);
    }
    ff_remove(directory, path);
}

static void encoding_block_boundaries(void)
{
    rex_u8 utf8[4101], encoded[8198];
    char directory[256], path[300];
    rex_file_op *op;
    rex_buf output;
    unsigned i;
    /* ToUcs fills 256-unit blocks: a high surrogate at the last unit must
       survive until the next block. Embedded NUL remains ordinary text. */
    memset(utf8, 'a', 4095U);
    memcpy(utf8 + 4095U, "\xf0\x9f\x98\x80", 4U);
    utf8[4099] = 0U;
    utf8[4100] = '\n';
    for (i = 0U; i < 4095U; ++i) {
        encoded[i * 2U] = 'a';
        encoded[i * 2U + 1U] = 0U;
    }
    memcpy(encoded + 8190U, "\x3d\xd8\x00\xde\x00\x00\x0a\x00", 8U);
    ff_directory(directory, sizeof(directory));
    snprintf(path, sizeof(path), "%s/file", directory);
    op = ff_write_open_encoding(path, NULL, 4101U, "utf-16le");
    ff_feed(op, utf8, 4101U, 4096U);
    rex_file_op_input_end(op);
    ff_finish(op, 17U);
    CHECK(!rex_file_op_failed(op));
    ff_expect(path, encoded, 8198U);
    rex_file_op_free(op);
    op = ff_read_encoding(path, NULL, 1U, 2U, "utf-16le");
    rex_buf_init(&output);
    ff_collect(op, &output, 4096U);
    CHECK(!rex_file_op_failed(op));
    CHECK(output.len > 4103U && memcmp(output.data + 3U, utf8, 4100U) == 0);
    rex_buf_free(&output);
    rex_file_op_free(op);
    ff_remove(directory, path);
}

static void encoding_errors(void)
{
    static const rex_u8 incomplete[] = {'o', 'k', '\n', 0xd6};
    static const rex_u8 emoji[] = {0xf0, 0x9f, 0x98, 0x80};
    char directory[256], path[300];
    rex_file_op *op;
    rex_buf output;
    unsigned index;
    ff_directory(directory, sizeof(directory));
    snprintf(path, sizeof(path), "%s/file", directory);
    /* A later malformed sequence does not invalidate an earlier selected line. */
    ff_write(path, incomplete, sizeof(incomplete));
    op = ff_read_encoding(path, NULL, 1U, 1U, "gbk");
    rex_buf_init(&output);
    ff_collect(op, &output, 4096U);
    CHECK(!rex_file_op_failed(op));
    rex_buf_free(&output);
    rex_file_op_free(op);
    op = ff_read_encoding(path, NULL, 1U, 10U, "gbk");
    rex_buf_init(&output);
    ff_collect(op, &output, 1U);
    ff_failure(op, "file_decode_failed");
    rex_buf_free(&output);
    rex_file_op_free(op);
    ff_write(path, "original", 8U);
    op = ff_edit_encoding(path, "original", 8U, emoji, sizeof(emoji), REX_FALSE, "windows-1252");
    ff_finish(op, 1U);
    ff_failure(op, "file_write_failed");
    ff_expect(path, "original", 8U);
    rex_file_op_free(op);
    op = ff_write_open_encoding(path, NULL, sizeof(emoji), "windows-1252");
    ff_feed(op, emoji, sizeof(emoji), 1U);
    rex_file_op_input_end(op);
    ff_finish(op, 1U);
    ff_failure(op, "file_write_failed");
    rex_file_op_free(op);
    /* UTF-16 odd tails and lone surrogates must not be silently substituted. */
    for (index = 0U; index < 2U; ++index) {
        static const rex_u8 bad[] = {0x00, 0xd8};
        ff_write(path, bad, index + 1U);
        op = ff_read_encoding(path, NULL, 1U, 10U, "utf-16le");
        rex_buf_init(&output);
        ff_collect(op, &output, 1U);
        ff_failure(op, "file_decode_failed");
        rex_buf_free(&output);
        rex_file_op_free(op);
    }
    ff_remove(directory, path);
}

static const test_case cases[] = {
    {"file_explicit_encodings", file_encodings},
    {"file_encoding_errors", encoding_errors},
    {"file_encoding_block_boundaries", encoding_block_boundaries}
};
const test_case_group file_encoding_cases = {cases, REX_ARRAY_SIZE(cases)};
