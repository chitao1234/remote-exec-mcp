/*
 * OS/2 encoding adapter tests.
 *
 * The adapter is a real Uconv implementation, not a stub.  These tests pin
 * the identity/ASCII fast paths, invalid UTF-8 rejection, carry handling and
 * fallback output without depending on a specific active codepage.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rex/rex_encoding.h"
#include "rex/rex_encoding_test.h"
#include "rex/rex_platform.h"
#include "rex/rex_time.h"
#include "rex/rex_time_raw.h"

/* The encoding pool only needs a clock for mutex/condition timeout paths. */
rex_time rex_time_now(void)
{
    return rex_time_from_ms(0U);
}

static int failures;

#define CHECK(condition) \
    do { \
        if (!(condition)) { \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition); \
            ++failures; \
        } \
    } while (0)

static int utf8_valid(const rex_u8 *data, rex_size len)
{
    rex_size index = 0U;

    while (index < len) {
        rex_u8 value = data[index];
        rex_size need;
        rex_size offset;

        if (value < 0x80U) {
            ++index;
            continue;
        }
        if ((value & 0xE0U) == 0xC0U) {
            need = 1U;
            if (value < 0xC2U)
                return 0;
        } else if ((value & 0xF0U) == 0xE0U) {
            need = 2U;
        } else if ((value & 0xF8U) == 0xF0U) {
            need = 3U;
            if (value > 0xF4U)
                return 0;
        } else {
            return 0;
        }
        if (index + need >= len)
            return 0;
        for (offset = 1U; offset <= need; ++offset) {
            if ((data[index + offset] & 0xC0U) != 0x80U)
                return 0;
        }
        index += need + 1U;
    }
    return 1;
}

static void test_plan_failures_and_query_fallback(void)
{
    static const unsigned long codepages[] = {99999UL, 99998UL, 1208UL};
    rex_encoding *encoding = NULL;
    rex_error err;

    rex_encoding_test_reset_plan();
    rex_encoding_test_fail_query(1);
    rex_error_clear(&err);
    CHECK(rex_encoding_create(&encoding, &err) == REX_OK);
    CHECK(rex_encoding_test_primary_codepage() == 850UL);
    CHECK(rex_encoding_test_fallback_count() == 0U);
    rex_encoding_destroy(encoding);
    rex_encoding_test_reset_plan();
    rex_encoding_test_fail_query(0);

    rex_encoding_test_set_codepages(codepages, REX_ARRAY_SIZE(codepages));
    rex_encoding_test_fail_plan_alloc(1);
    rex_error_clear(&err);
    encoding = (rex_encoding *)1;
    CHECK(rex_encoding_create(&encoding, &err) == REX_ERR_NOMEM);
    CHECK(encoding == NULL);
    CHECK(strcmp(err.message, "encoding plan allocation failed") == 0);
    rex_encoding_test_fail_plan_alloc(2);
    rex_error_clear(&err);
    encoding = (rex_encoding *)1;
    CHECK(rex_encoding_create(&encoding, &err) == REX_ERR_NOMEM);
    CHECK(encoding == NULL);
    CHECK(strcmp(err.message, "encoding plan allocation failed") == 0);

    rex_encoding_test_reset_plan();
    rex_encoding_test_set_codepages(NULL, 0U);
}

static void test_forced_utf8_identity_plan(void)
{
    static const unsigned long codepages[] = {1208UL};
    static const rex_u8 head[] = {0xE2U, 0x82U};
    static const rex_u8 tail[] = {0xACU};
    rex_encoding *encoding = NULL;
    rex_error err;
    rex_buf carry;
    rex_buf output;
    rex_bool used_fallback = REX_TRUE;

    rex_encoding_test_reset_plan();
    rex_encoding_test_set_codepages(codepages, REX_ARRAY_SIZE(codepages));
    rex_error_clear(&err);
    CHECK(rex_encoding_create(&encoding, &err) == REX_OK);
    CHECK(rex_encoding_test_primary_codepage() == 1208UL);
    CHECK(rex_encoding_is_identity(encoding));
    rex_buf_init(&carry);
    rex_buf_init(&output);
    CHECK(
        rex_encoding_output(encoding, "ascii", 5U, &carry, &output, REX_TRUE, &used_fallback, &err)
        == REX_OK
    );
    CHECK(!used_fallback);
    CHECK(output.len == 5U && memcmp(output.data, "ascii", 5U) == 0);
    rex_buf_clear(&output);
    CHECK(
        rex_encoding_output(encoding, head, sizeof(head), &carry, &output, REX_FALSE, NULL, &err)
        == REX_OK
    );
    CHECK(output.len == 0U && carry.len == sizeof(head));
    CHECK(
        rex_encoding_output(encoding, tail, sizeof(tail), &carry, &output, REX_TRUE, NULL, &err)
        == REX_OK
    );
    CHECK(carry.len == 0U);
    CHECK(output.len == 3U && memcmp(output.data, "\xE2\x82\xAC", 3U) == 0);
    rex_encoding_destroy(encoding);
    rex_buf_free(&output);
    rex_buf_free(&carry);
    rex_encoding_test_reset_plan();
    rex_encoding_test_set_codepages(NULL, 0U);
}

static void test_forced_fallback_selection_and_flush(void)
{
    static const unsigned long codepages[] = {99999UL, 99998UL, 850UL, 1208UL, 850UL};
    static const rex_u8 complete[] = {0x82U};
    static const rex_u8 carry_head[] = {0xE2U, 0x82U};
    static const rex_u8 carry_tail[] = {0xACU};
    rex_encoding *encoding = NULL;
    rex_error err;
    rex_buf carry;
    rex_buf output;
    rex_bool used_fallback = REX_FALSE;

    rex_encoding_test_reset_plan();
    rex_encoding_test_set_codepages(codepages, REX_ARRAY_SIZE(codepages));
    rex_error_clear(&err);
    CHECK(rex_encoding_create(&encoding, &err) == REX_OK);
    CHECK(!rex_encoding_is_identity(encoding));
    CHECK(rex_encoding_test_primary_codepage() == 99999UL);
    CHECK(rex_encoding_test_fallback_count() == 3U);
    CHECK(rex_encoding_test_fallback_codepage(0U) == 99998UL);
    CHECK(rex_encoding_test_fallback_codepage(1U) == 850UL);
    CHECK(rex_encoding_test_fallback_codepage(2U) == 1208UL);

    rex_buf_init(&carry);
    rex_buf_init(&output);
    CHECK(
        rex_encoding_output(
            encoding,
            complete,
            sizeof(complete),
            &carry,
            &output,
            REX_TRUE,
            &used_fallback,
            &err
        )
        == REX_OK
    );
    CHECK(used_fallback);
    CHECK(output.len == 2U && memcmp(output.data, "\xC3\xA9", 2U) == 0);
    rex_buf_clear(&output);

    rex_encoding_destroy(encoding);
    rex_buf_free(&output);
    rex_buf_free(&carry);
    rex_encoding_test_reset_plan();
    {
        static const unsigned long unavailable_codepages[] = {99999UL, 99998UL};

        rex_encoding_test_set_codepages(
            unavailable_codepages,
            REX_ARRAY_SIZE(unavailable_codepages)
        );
    }
    encoding = NULL;
    CHECK(rex_encoding_create(&encoding, &err) == REX_OK);
    rex_buf_init(&carry);
    rex_buf_init(&output);
    used_fallback = REX_FALSE;
    CHECK(
        rex_encoding_output(
            encoding,
            carry_head,
            sizeof(carry_head),
            &carry,
            &output,
            REX_FALSE,
            &used_fallback,
            &err
        )
        == REX_OK
    );
    CHECK(used_fallback);
    CHECK(output.len == 0U && carry.len == sizeof(carry_head));
    used_fallback = REX_FALSE;
    CHECK(
        rex_encoding_output(
            encoding,
            carry_tail,
            sizeof(carry_tail),
            &carry,
            &output,
            REX_TRUE,
            &used_fallback,
            &err
        )
        == REX_OK
    );
    CHECK(used_fallback);
    CHECK(carry.len == 0U);
    CHECK(output.len == 3U && memcmp(output.data, "\xE2\x82\xAC", 3U) == 0);

    rex_encoding_destroy(encoding);
    rex_buf_free(&output);
    rex_buf_free(&carry);
    rex_encoding_test_reset_plan();
    rex_encoding_test_set_codepages(NULL, 0U);
}

static void test_input(void)
{
    rex_error err;
    char *out = NULL;
    static const char *probes[] = {"\xC3\xA9", "\xC3\xA4", "\xE2\x82\xAC"};
    unsigned index;
    int converted = 0;

    rex_error_clear(&err);
    CHECK(rex_encoding_input("plain-ascii", &out, &err) == REX_OK);
    CHECK(out != NULL && strcmp(out, "plain-ascii") == 0);
    free(out);

    out = (char *)1;
    CHECK(rex_encoding_input("\xC3", &out, &err) != REX_OK);
    CHECK(out == NULL);

    for (index = 0U; index < REX_ARRAY_SIZE(probes); ++index) {
        out = NULL;
        if (rex_encoding_input(probes[index], &out, &err) == REX_OK) {
            CHECK(out != NULL && out[0] != '\0');
            free(out);
            converted = 1;
            break;
        }
    }
    CHECK(converted);

    CHECK(rex_encoding_input(NULL, &out, &err) == REX_ERR_INVALID);
}

static void test_output_ascii(void)
{
    rex_encoding *encoding = NULL;
    rex_error err;
    rex_buf carry;
    rex_buf output;
    rex_bool used_fallback = REX_TRUE;

    rex_error_clear(&err);
    rex_buf_init(&carry);
    rex_buf_init(&output);
    CHECK(rex_encoding_create(&encoding, &err) == REX_OK);
    CHECK(encoding != NULL);
    CHECK(
        rex_encoding_output(encoding, "abc", 3U, &carry, &output, REX_TRUE, &used_fallback, &err)
        == REX_OK
    );
    CHECK(output.len == 3U && memcmp(output.data, "abc", 3U) == 0);
    CHECK(used_fallback == REX_FALSE);
    rex_buf_free(&output);
    rex_buf_free(&carry);
    rex_encoding_destroy(encoding);
}

static void test_output_invalid_byte(void)
{
    rex_encoding *encoding = NULL;
    rex_error err;
    rex_buf carry;
    rex_buf output;
    static const rex_u8 junk[] = {0xFFU, 0x00U, 0xFEU};

    rex_error_clear(&err);
    rex_buf_init(&carry);
    rex_buf_init(&output);
    CHECK(rex_encoding_create(&encoding, &err) == REX_OK);
    if (encoding != NULL) {
        CHECK(
            rex_encoding_output(encoding, junk, sizeof(junk), &carry, &output, REX_TRUE, NULL, &err)
            == REX_OK
        );
        CHECK(utf8_valid(output.data, output.len));
        CHECK(carry.len == 0U);
        rex_encoding_destroy(encoding);
    }
    rex_buf_free(&output);
    rex_buf_free(&carry);
}

static void test_output_codepage_roundtrip(void)
{
    rex_encoding *encoding = NULL;
    rex_error err;
    rex_buf carry;
    rex_buf output;
    char *local = NULL;
    rex_size local_len;

    rex_error_clear(&err);
    if (rex_encoding_input("\xE2\x82\xAC", &local, &err) != REX_OK)
        return;
    local_len = strlen(local);
    rex_buf_init(&carry);
    rex_buf_init(&output);
    CHECK(rex_encoding_create(&encoding, &err) == REX_OK);
    if (encoding != NULL) {
        CHECK(
            rex_encoding_output(encoding, local, local_len, &carry, &output, REX_TRUE, NULL, &err)
            == REX_OK
        );
        CHECK(utf8_valid(output.data, output.len));
        rex_encoding_destroy(encoding);
    }
    rex_buf_free(&output);
    rex_buf_free(&carry);
    free(local);
}

static void test_identity_split(void)
{
    rex_encoding *encoding = NULL;
    rex_error err;
    rex_buf carry;
    rex_buf output;
    static const rex_u8 head[] = {0xE2U, 0x82U};
    static const rex_u8 tail[] = {0xACU};

    rex_error_clear(&err);
    rex_buf_init(&carry);
    rex_buf_init(&output);
    CHECK(rex_encoding_create(&encoding, &err) == REX_OK);
    if (encoding != NULL && rex_encoding_is_identity(encoding)) {
        CHECK(
            rex_encoding_output(
                encoding,
                head,
                sizeof(head),
                &carry,
                &output,
                REX_FALSE,
                NULL,
                &err
            )
            == REX_OK
        );
        CHECK(output.len == 0U);
        CHECK(carry.len == sizeof(head));
        CHECK(
            rex_encoding_output(encoding, tail, sizeof(tail), &carry, &output, REX_TRUE, NULL, &err)
            == REX_OK
        );
        CHECK(carry.len == 0U);
        CHECK(output.len == 3U && memcmp(output.data, "\xE2\x82\xAC", 3U) == 0);
    }
    if (encoding != NULL)
        rex_encoding_destroy(encoding);
    rex_buf_free(&output);
    rex_buf_free(&carry);
}

static void test_invalid_arguments(void)
{
    rex_buf carry;
    rex_buf output;
    rex_error err;

    rex_error_clear(&err);
    rex_buf_init(&carry);
    rex_buf_init(&output);
    CHECK(
        rex_encoding_output(NULL, "x", 1U, &carry, &output, REX_TRUE, NULL, &err) == REX_ERR_INVALID
    );
    rex_buf_free(&output);
    rex_buf_free(&carry);
    rex_encoding_destroy(NULL);
}

static void test_pool_stress(void)
{
    unsigned index;

    for (index = 0U; index < 40U; ++index) {
        rex_encoding *encoding = NULL;
        rex_error err;

        rex_error_clear(&err);
        CHECK(rex_encoding_create(&encoding, &err) == REX_OK);
        if (encoding != NULL)
            rex_encoding_destroy(encoding);
    }
}

int main(void)
{
    test_plan_failures_and_query_fallback();
    test_forced_utf8_identity_plan();
    test_forced_fallback_selection_and_flush();
    test_input();
    test_output_ascii();
    test_output_invalid_byte();
    test_output_codepage_roundtrip();
    test_identity_split();
    test_invalid_arguments();
    test_pool_stress();
    if (failures != 0) {
        fprintf(stderr, "%d OS/2 encoding test failure(s)\n", failures);
        return 1;
    }
    printf("os2 encoding tests passed\n");
    return 0;
}
