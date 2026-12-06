#include <stdio.h>
#include <string.h>

#include "rex/rex_wire.h"
#include "rex/generated/wire_types.h"
#include "generated/wire_test_cases.h"
#include "test_wire_generated.h"

static int generated_failures;

static rex_view generated_view(const rex_u8 *data, rex_size len)
{
    rex_view value;
    value.data = data;
    value.len = len;
    return value;
}

typedef rex_result (*generated_wire_decode_fn)(rex_view, rex_arena *, rex_u16, rex_error *);

typedef struct {
    const char *name;
    generated_wire_decode_fn decode;
    const rex_u32 *field_ids;
    rex_size field_count;
    const rex_u32 *required_ids;
    rex_size required_count;
    rex_bool ignores_unknown;
} generated_wire_test_case;

#define DEFINE_GENERATED_WIRE_DECODER(Name, field_ids, field_count, ids, count, ignores_unknown) \
    static rex_result \
    decode_generated_##Name(rex_view bytes, rex_arena *arena, rex_u16 minor, rex_error *err) \
    { \
        rex_wire_##Name decoded; \
        return rex_wire_##Name##_decode(bytes, &decoded, arena, minor, err); \
    }

REX_GENERATED_WIRE_TEST_CASES(DEFINE_GENERATED_WIRE_DECODER)

#undef DEFINE_GENERATED_WIRE_DECODER

#define GENERATED_WIRE_TEST_CASE_ENTRY(Name, field_ids, field_count, ids, count, ignores_unknown) \
    {#Name, decode_generated_##Name, field_ids, field_count, ids, count, ignores_unknown},
static const generated_wire_test_case kGeneratedWireTestCases[] = {
    REX_GENERATED_WIRE_TEST_CASES(GENERATED_WIRE_TEST_CASE_ENTRY)
};
#undef GENERATED_WIRE_TEST_CASE_ENTRY

#define COUNT_GENERATED_CODEC_TEST_CASE(Name, setup, first_minor) 1,
static const unsigned char kGeneratedCodecTestCases[] = {
    REX_GENERATED_WIRE_CODEC_TEST_CASES(COUNT_GENERATED_CODEC_TEST_CASE)
};
#undef COUNT_GENERATED_CODEC_TEST_CASE

int rex_test_generated_wire_inventory(void)
{
    rex_size index;
    rex_size required_count = 0U;
    volatile rex_size expected_record_count = REX_GENERATED_TLV_RECORD_COUNT;
    volatile rex_size actual_codec_case_count =
        sizeof(kGeneratedCodecTestCases) / sizeof(kGeneratedCodecTestCases[0]);
    int failures_before = generated_failures;

    if (sizeof(kGeneratedWireTestCases) / sizeof(kGeneratedWireTestCases[0])
        != expected_record_count) {
        fprintf(stderr, "generated wire test record count mismatch\n");
        ++generated_failures;
    }
    for (index = 0U; index < expected_record_count; ++index)
        required_count += kGeneratedWireTestCases[index].required_count;
    if (required_count != REX_GENERATED_REQUIRED_FIELD_COUNT) {
        fprintf(
            stderr,
            "generated required field count mismatch: %lu\n",
            (unsigned long)required_count
        );
        ++generated_failures;
    }
    if (actual_codec_case_count != REX_GENERATED_WIRE_CODEC_TEST_CASE_COUNT) {
        fprintf(stderr, "generated wire codec test case count mismatch\n");
        ++generated_failures;
    }
    return generated_failures - failures_before;
}

static rex_result mutate_tlv_field(
    const rex_buf *input,
    rex_u32 field_id,
    rex_bool duplicate,
    rex_buf *output,
    rex_bool *found,
    rex_error *err
)
{
    rex_tlv_reader reader;
    rex_tlv_field field;
    rex_tlv_result next;

    rex_buf_clear(output);
    *found = REX_FALSE;
    rex_tlv_reader_init(&reader, generated_view((const rex_u8 *)input->data, input->len));
    for (;;) {
        rex_size start = reader.offset;
        rex_size length;
        rex_result result;

        next = rex_tlv_next(&reader, &field, err);
        if (next == REX_TLV_END)
            return REX_OK;
        if (next != REX_TLV_FIELD)
            return REX_ERR_INVALID;
        length = reader.offset - start;
        if (field.id == field_id) {
            *found = REX_TRUE;
            if (duplicate) {
                result = rex_buf_append(output, input->data + start, length, err);
                if (result != REX_OK)
                    return result;
            } else {
                continue;
            }
        }
        result = rex_buf_append(output, input->data + start, length, err);
        if (result != REX_OK)
            return result;
    }
}

static const generated_wire_test_case *generated_wire_test_case_for(const char *name)
{
    rex_size index;

    for (index = 0U; index < REX_GENERATED_TLV_RECORD_COUNT; ++index) {
        if (strcmp(kGeneratedWireTestCases[index].name, name) == 0)
            return &kGeneratedWireTestCases[index];
    }
    return NULL;
}

static int generated_field_is_known(const generated_wire_test_case *test_case, rex_u32 field_id)
{
    rex_size index;

    for (index = 0U; index < test_case->field_count; ++index) {
        if (test_case->field_ids[index] == field_id)
            return 1;
    }
    return 0;
}

static void check_generated_decode(
    const generated_wire_test_case *test_case,
    rex_view bytes,
    rex_u16 minor,
    rex_u32 field_id,
    const char *case_name,
    rex_result expected
)
{
    rex_arena arena;
    rex_error error;
    rex_result result;

    rex_arena_init(&arena);
    rex_error_clear(&error);
    result = test_case->decode(bytes, &arena, minor, &error);
    if (result != expected) {
        fprintf(
            stderr,
            "%s field %u %s: expected %d, got %d (%s)\n",
            test_case->name,
            (unsigned)field_id,
            case_name,
            (int)expected,
            (int)result,
            error.message
        );
        ++generated_failures;
    }
    rex_arena_reset(&arena);
}

int rex_test_generated_wire_record(const char *name, const rex_buf *encoded, rex_u16 minor)
{
    int failures_before = generated_failures;
    const generated_wire_test_case *test_case = generated_wire_test_case_for(name);
    rex_buf mutated;
    rex_u8 unknown_payload = 0xA5U;
    rex_tlv_reader reader;
    rex_tlv_field field;
    rex_tlv_result next;
    rex_size index;
    rex_error error;

    if (test_case == NULL)
        return 0;
    rex_buf_init(&mutated);
    for (index = 0U; index < test_case->required_count; ++index) {
        rex_bool found;
        rex_result result;

        rex_error_clear(&error);
        result = mutate_tlv_field(
            encoded,
            test_case->required_ids[index],
            REX_FALSE,
            &mutated,
            &found,
            &error
        );
        if (result != REX_OK || !found) {
            fprintf(
                stderr,
                "%s required field %u fixture missing or mutation failed (%d)\n",
                name,
                (unsigned)test_case->required_ids[index],
                (int)result
            );
            ++generated_failures;
        } else {
            check_generated_decode(
                test_case,
                generated_view((const rex_u8 *)mutated.data, mutated.len),
                minor,
                test_case->required_ids[index],
                "omission",
                REX_ERR_INVALID
            );
        }
    }

    rex_buf_clear(&mutated);
    rex_error_clear(&error);
    {
        rex_result result = rex_buf_append(&mutated, encoded->data, encoded->len, &error);

        if (result == REX_OK)
            result = rex_wire_field_header(&mutated, 0x7FFFFFF0U, 1U, &error);
        if (result == REX_OK)
            result = rex_buf_append(&mutated, &unknown_payload, 1U, &error);
        if (result != REX_OK) {
            fprintf(stderr, "%s unknown field fixture failed (%d)\n", name, (int)result);
            ++generated_failures;
        } else {
            check_generated_decode(
                test_case,
                generated_view((const rex_u8 *)mutated.data, mutated.len),
                minor,
                0x7FFFFFF0U,
                "unknown field",
                test_case->ignores_unknown ? REX_OK : REX_ERR_INVALID
            );
        }
    }

    rex_tlv_reader_init(&reader, generated_view((const rex_u8 *)encoded->data, encoded->len));
    for (;;) {
        rex_bool found;
        rex_result result;

        next = rex_tlv_next(&reader, &field, &error);
        if (next == REX_TLV_END)
            break;
        if (next != REX_TLV_FIELD) {
            fprintf(stderr, "%s valid fixture failed TLV scan\n", name);
            ++generated_failures;
            break;
        }
        if (!generated_field_is_known(test_case, field.id))
            continue;
        rex_error_clear(&error);
        result = mutate_tlv_field(encoded, field.id, REX_TRUE, &mutated, &found, &error);
        if (result != REX_OK || !found) {
            fprintf(
                stderr,
                "%s field %u duplicate mutation failed (%d)\n",
                name,
                (unsigned)field.id,
                (int)result
            );
            ++generated_failures;
        } else {
            check_generated_decode(
                test_case,
                generated_view((const rex_u8 *)mutated.data, mutated.len),
                minor,
                field.id,
                "duplicate",
                REX_ERR_INVALID
            );
        }
    }
    rex_buf_free(&mutated);
    return generated_failures - failures_before;
}

static int codec_failures;

#define GENERATED_CHECK(cond) \
    do { \
        if (!(cond)) { \
            fprintf(stderr, "FAIL generated wire %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++codec_failures; \
        } \
    } while (0)

static void tlv_put_u64(rex_buf *out, rex_u32 id, rex_u64 value)
{
    rex_size payload = rex_uvarint_size(value);

    GENERATED_CHECK(rex_wire_field_header(out, id, payload, NULL) == REX_OK);
    GENERATED_CHECK(rex_uvarint_write(out, value, NULL) == REX_OK);
}

static void tlv_put_bytes(rex_buf *out, rex_u32 id, const void *data, rex_size len)
{
    GENERATED_CHECK(rex_wire_field_header(out, id, len, NULL) == REX_OK);
    GENERATED_CHECK(rex_buf_append(out, data, len, NULL) == REX_OK);
}

static void make_import_open_with_root(
    rex_buf *body,
    const rex_buf *root,
    rex_wire_ImportOpen *decoded,
    rex_arena *arena,
    rex_error *err,
    rex_result expected
)
{
    rex_buf roots;

    rex_buf_clear(body);
    rex_buf_init(&roots);
    tlv_put_bytes(body, 1U, "t", 1U);
    tlv_put_bytes(body, 2U, "/d", 2U);
    tlv_put_u64(body, 3U, 1U);
    tlv_put_u64(body, 4U, 1U);
    tlv_put_u64(body, 5U, 0U);
    GENERATED_CHECK(rex_uvarint_write(&roots, 1U, NULL) == REX_OK);
    GENERATED_CHECK(rex_uvarint_write(&roots, root->len, NULL) == REX_OK);
    GENERATED_CHECK(rex_buf_append(&roots, root->data, root->len, NULL) == REX_OK);
    tlv_put_bytes(body, 6U, roots.data, roots.len);
    tlv_put_bytes(body, 7U, "s", 1U);
    tlv_put_u64(body, 8U, REX_WIRE_TRANSFER_COMPRESSION_NONE);
    GENERATED_CHECK(
        rex_wire_ImportOpen_decode(generated_view(body->data, body->len), decoded, arena, 0U, err)
        == expected
    );
    rex_buf_free(&roots);
}

static void test_generated_nested_missing_duplicate(void)
{
    rex_wire_ExecOpen decoded_open;
    rex_wire_ImportOpen decoded_import;
    rex_buf out;
    rex_buf nested;
    rex_arena arena;
    rex_error err;

    rex_buf_init(&out);
    rex_buf_init(&nested);
    rex_arena_init(&arena);
    rex_error_clear(&err);

    /* ExecOpen nested start: missing required cmd. */
    tlv_put_u64(&nested, 4U, 0U);
    tlv_put_bytes(&out, 1U, nested.data, nested.len);
    GENERATED_CHECK(
        rex_wire_ExecOpen_decode(generated_view(out.data, out.len), &decoded_open, &arena, 0U, &err)
        == REX_ERR_INVALID
    );
    rex_buf_clear(&out);
    rex_buf_clear(&nested);

    /* ExecOpen nested start: duplicate required cmd. */
    tlv_put_bytes(&nested, 1U, "echo", 4U);
    tlv_put_bytes(&nested, 1U, "echo", 4U);
    tlv_put_u64(&nested, 4U, 0U);
    tlv_put_bytes(&out, 1U, nested.data, nested.len);
    GENERATED_CHECK(
        rex_wire_ExecOpen_decode(generated_view(out.data, out.len), &decoded_open, &arena, 0U, &err)
        == REX_ERR_INVALID
    );
    rex_buf_clear(&out);
    rex_buf_clear(&nested);

    /* ExecOpen nested start: valid. */
    tlv_put_bytes(&nested, 1U, "echo", 4U);
    tlv_put_u64(&nested, 4U, 0U);
    tlv_put_bytes(&out, 1U, nested.data, nested.len);
    GENERATED_CHECK(
        rex_wire_ExecOpen_decode(generated_view(out.data, out.len), &decoded_open, &arena, 0U, &err)
        == REX_OK
    );
    GENERATED_CHECK(decoded_open.kind == REX_WIRE_EXEC_OPEN_KIND_START);
    GENERATED_CHECK(decoded_open.value.as_start.cmd.len == 4U);
    rex_buf_free(&out);
    rex_buf_free(&nested);
    rex_arena_reset(&arena);

    /* ImportOpen root: missing required kind. */
    rex_buf_init(&out);
    rex_buf_init(&nested);
    tlv_put_bytes(&nested, 1U, "root", 4U);
    make_import_open_with_root(&out, &nested, &decoded_import, &arena, &err, REX_ERR_INVALID);
    rex_arena_reset(&arena);
    rex_buf_clear(&nested);

    /* ImportOpen root: duplicate required name. */
    tlv_put_bytes(&nested, 1U, "root", 4U);
    tlv_put_bytes(&nested, 1U, "other", 5U);
    tlv_put_u64(&nested, 2U, REX_WIRE_ROOT_KIND_FILE);
    make_import_open_with_root(&out, &nested, &decoded_import, &arena, &err, REX_ERR_INVALID);
    rex_arena_reset(&arena);
    rex_buf_clear(&nested);

    /* ImportOpen root: valid nested record. */
    tlv_put_bytes(&nested, 1U, "root", 4U);
    tlv_put_u64(&nested, 2U, REX_WIRE_ROOT_KIND_DIRECTORY);
    make_import_open_with_root(&out, &nested, &decoded_import, &arena, &err, REX_OK);
    GENERATED_CHECK(decoded_import.roots.count == 1U);
    GENERATED_CHECK(
        ((rex_wire_Root *)decoded_import.roots.items)[0].kind == REX_WIRE_ROOT_KIND_DIRECTORY
    );
    rex_buf_free(&out);
    rex_buf_free(&nested);
    rex_arena_reset(&arena);
}

static void test_generated_unknown_field(void)
{
    rex_wire_ExecOpen decoded_open;
    rex_buf out;
    rex_buf nested;
    rex_arena arena;
    rex_error err;

    rex_buf_init(&out);
    rex_buf_init(&nested);
    rex_arena_init(&arena);
    rex_error_clear(&err);
    tlv_put_bytes(&nested, 1U, "echo", 4U);
    tlv_put_u64(&nested, 4U, 0U);
    tlv_put_u64(&nested, 99U, 7U);
    tlv_put_bytes(&out, 1U, nested.data, nested.len);
    GENERATED_CHECK(
        rex_wire_ExecOpen_decode(generated_view(out.data, out.len), &decoded_open, &arena, 0U, &err)
        == REX_OK
    );
    GENERATED_CHECK(decoded_open.kind == REX_WIRE_EXEC_OPEN_KIND_START);
    rex_buf_free(&out);
    rex_buf_free(&nested);
    rex_arena_reset(&arena);
}

#define CHECK_GENERATED_SIZE_WRITE_FROM(Name, setup, first_minor) \
    do { \
        rex_wire_##Name value; \
        rex_buf output; \
        rex_error error; \
        rex_u16 minor; \
        memset(&value, 0, sizeof(value)); \
        setup; \
        rex_buf_init(&output); \
        rex_error_clear(&error); \
        for (minor = (first_minor); minor <= 2U; ++minor) { \
            rex_size expected = rex_wire_##Name##_size(&value, minor); \
            rex_buf_clear(&output); \
            GENERATED_CHECK(rex_wire_##Name##_write(&output, &value, minor, &error) == REX_OK); \
            GENERATED_CHECK(expected == output.len); \
        } \
        rex_buf_free(&output); \
    } while (0)

#define CHECK_GENERATED_SIZE_WRITE_CASE(Name, setup, first_minor) \
    CHECK_GENERATED_SIZE_WRITE_FROM(Name, setup, first_minor);

static void test_generated_size_write_agreement_all(void)
{
    REX_GENERATED_WIRE_CODEC_TEST_CASES(CHECK_GENERATED_SIZE_WRITE_CASE);
}

#define CHECK_GENERATED_ROUNDTRIP_IMPL(Name, setup, first_minor, check_malformed) \
    do { \
        rex_wire_##Name value; \
        rex_wire_##Name decoded; \
        rex_buf output; \
        rex_buf roundtrip; \
        rex_arena arena; \
        rex_error error; \
        rex_u16 minor; \
        volatile int check_malformed_fields = (check_malformed); \
        memset(&value, 0, sizeof(value)); \
        setup; \
        rex_buf_init(&output); \
        rex_buf_init(&roundtrip); \
        rex_error_clear(&error); \
        for (minor = (first_minor); minor <= 2U; ++minor) { \
            rex_view encoded; \
            rex_result result; \
            rex_buf_clear(&output); \
            result = rex_wire_##Name##_write(&output, &value, minor, &error); \
            if (result != REX_OK) \
                fprintf(stderr, "roundtrip write %s minor %u: %s\n", #Name, minor, error.message); \
            GENERATED_CHECK(result == REX_OK); \
            if (result != REX_OK) \
                continue; \
            memset(&decoded, 0, sizeof(decoded)); \
            rex_arena_init(&arena); \
            encoded.data = (const rex_u8 *)output.data; \
            encoded.len = output.len; \
            result = rex_wire_##Name##_decode(encoded, &decoded, &arena, minor, &error); \
            if (result != REX_OK) \
                fprintf( \
                    stderr, \
                    "roundtrip decode %s minor %u: %s\n", \
                    #Name, \
                    minor, \
                    error.message \
                ); \
            GENERATED_CHECK(result == REX_OK); \
            if (result == REX_OK) { \
                GENERATED_CHECK(rex_wire_##Name##_size(&decoded, minor) == output.len); \
                rex_buf_clear(&roundtrip); \
                result = rex_wire_##Name##_write(&roundtrip, &decoded, minor, &error); \
                GENERATED_CHECK(result == REX_OK); \
                GENERATED_CHECK(roundtrip.len == output.len); \
                if (roundtrip.len == output.len) \
                    GENERATED_CHECK(memcmp(roundtrip.data, output.data, output.len) == 0); \
            } \
            rex_arena_reset(&arena); \
            if (check_malformed_fields && output.len != 0U) { \
                rex_view malformed; \
                rex_u8 saved; \
                memset(&decoded, 0, sizeof(decoded)); \
                rex_arena_init(&arena); \
                rex_error_clear(&error); \
                malformed.data = (const rex_u8 *)output.data; \
                malformed.len = output.len; \
                if (output.len == 1U) { \
                    saved = (rex_u8)output.data[0]; \
                    output.data[0] = (char)0x7FU; \
                } else { \
                    --malformed.len; \
                    saved = 0U; \
                } \
                result = rex_wire_##Name##_decode(malformed, &decoded, &arena, minor, &error); \
                GENERATED_CHECK(result == REX_ERR_INVALID); \
                if (output.len == 1U) \
                    output.data[0] = (char)saved; \
                rex_arena_reset(&arena); \
            } \
            codec_failures += rex_test_generated_wire_record(#Name, &output, minor); \
        } \
        rex_buf_free(&roundtrip); \
        rex_buf_free(&output); \
    } while (0)

#define CHECK_GENERATED_ROUNDTRIP_CASE(Name, setup, first_minor) \
    CHECK_GENERATED_ROUNDTRIP_IMPL(Name, setup, first_minor, 1);

static void test_generated_roundtrip_all(void)
{
    codec_failures += rex_test_generated_wire_inventory();
    REX_GENERATED_WIRE_CODEC_TEST_CASES(CHECK_GENERATED_ROUNDTRIP_CASE);
}

#undef CHECK_GENERATED_ROUNDTRIP_CASE
#undef CHECK_GENERATED_ROUNDTRIP_IMPL
#undef CHECK_GENERATED_SIZE_WRITE_FROM
#undef CHECK_GENERATED_SIZE_WRITE_CASE

int rex_test_generated_wire_codecs(void)
{
    int failures_before = codec_failures;

    test_generated_nested_missing_duplicate();
    test_generated_unknown_field();
    test_generated_size_write_agreement_all();
    test_generated_roundtrip_all();
    return codec_failures - failures_before;
}

#undef GENERATED_CHECK
