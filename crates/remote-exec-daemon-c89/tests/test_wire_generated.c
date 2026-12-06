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

int rex_test_generated_wire_inventory(void)
{
    rex_size index;
    rex_size required_count = 0U;
    volatile rex_size expected_record_count = REX_GENERATED_TLV_RECORD_COUNT;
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
