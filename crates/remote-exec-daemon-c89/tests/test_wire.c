#include <stdio.h>
#include <string.h>

#include "rex/rex_envelope.h"
#include "rex/rex_wire.h"
#include "rex/generated/messages.h"
#include "rex/generated/wire_types.h"

static int failures;

static rex_view view_of(const rex_u8 *data, rex_size len)
{
    rex_view value;
    value.data = data;
    value.len = len;
    return value;
}

#define CHECK(cond) \
    do { \
        if (!(cond)) { \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++failures; \
        } \
    } while (0)

static void test_varint(void)
{
    rex_u8 buffer[16];
    rex_buf out;
    rex_size offset;
    rex_u64 value;

    rex_buf_init(&out);
    rex_uvarint_write(&out, 0U, NULL);
    CHECK(out.len == 1U && out.data[0] == 0U);
    rex_buf_clear(&out);
    rex_uvarint_write(&out, 127U, NULL);
    CHECK(out.len == 1U && out.data[0] == 127U);
    rex_buf_clear(&out);
    rex_uvarint_write(&out, 128U, NULL);
    CHECK(out.len == 2U && out.data[0] == 0x80U && out.data[1] == 0x01U);
    rex_buf_clear(&out);
    rex_uvarint_write(&out, 300U, NULL);
    CHECK(out.len == 2U && out.data[0] == 0xACU && out.data[1] == 0x02U);

    offset = 0U;
    CHECK(rex_uvarint_read(out.data, out.len, &offset, &value, NULL) == REX_OK);
    CHECK(value == 300U && offset == out.len);

    buffer[0] = 0x80U;
    buffer[1] = 0x00U;
    offset = 0U;
    CHECK(rex_uvarint_read(buffer, 2U, &offset, &value, NULL) == REX_ERR_INVALID);
    memset(buffer, 0x80U, 10U);
    buffer[9] = 0x02U;
    offset = 0U;
    CHECK(rex_uvarint_read(buffer, 10U, &offset, &value, NULL) == REX_ERR_INVALID);

    /* Incremental status must distinguish truncation from malformed input. */
    buffer[0] = 0xACU;
    buffer[1] = 0x02U;
    offset = 0U;
    CHECK(rex_uvarint_read_incremental(buffer, 2U, &offset, &value, NULL) == REX_UVARINT_OK);
    CHECK(value == 300U && offset == 2U);
    buffer[0] = 0x80U;
    offset = 0U;
    CHECK(rex_uvarint_read_incremental(buffer, 1U, &offset, &value, NULL) == REX_UVARINT_NEED_MORE);
    CHECK(offset == 0U);
    buffer[1] = 0x00U;
    offset = 0U;
    CHECK(rex_uvarint_read_incremental(buffer, 2U, &offset, &value, NULL) == REX_UVARINT_INVALID);
    memset(buffer, 0xFFU, 9U);
    buffer[9] = 0x01U;
    offset = 0U;
    CHECK(rex_uvarint_read_incremental(buffer, 10U, &offset, &value, NULL) == REX_UVARINT_OK);
    CHECK(value == 0xFFFFFFFFFFFFFFFFULL);
    memset(buffer, 0x80U, 9U);
    buffer[9] = 0x02U;
    offset = 0U;
    CHECK(rex_uvarint_read_incremental(buffer, 10U, &offset, &value, NULL) == REX_UVARINT_INVALID);

    /* Empty and exhausted ranges ask for more; bad offsets and pointers
       are rejected before any byte is read. */
    offset = 0U;
    CHECK(rex_uvarint_read_incremental(NULL, 0U, &offset, &value, NULL) == REX_UVARINT_NEED_MORE);
    CHECK(offset == 0U);
    CHECK(rex_uvarint_read(NULL, 0U, &offset, &value, NULL) == REX_ERR_INVALID);
    CHECK(rex_uvarint_decode(view_of(NULL, 0U), &value, NULL) == REX_ERR_INVALID);
    buffer[0] = 0x80U;
    offset = 1U;
    CHECK(rex_uvarint_read_incremental(buffer, 1U, &offset, &value, NULL) == REX_UVARINT_NEED_MORE);
    CHECK(offset == 1U);
    offset = 2U;
    CHECK(rex_uvarint_read_incremental(buffer, 1U, &offset, &value, NULL) == REX_UVARINT_INVALID);
    offset = 0U;
    CHECK(rex_uvarint_read_incremental(NULL, 1U, &offset, &value, NULL) == REX_UVARINT_INVALID);
    CHECK(rex_uvarint_read_incremental(buffer, 1U, NULL, &value, NULL) == REX_UVARINT_INVALID);
    CHECK(rex_uvarint_read_incremental(buffer, 1U, &offset, NULL, NULL) == REX_UVARINT_INVALID);
    memset(buffer, 0x80U, 11U);
    offset = 0U;
    CHECK(rex_uvarint_read_incremental(buffer, 11U, &offset, &value, NULL) == REX_UVARINT_INVALID);
    memset(buffer, 0x80U, 9U);
    buffer[9] = 0x00U;
    offset = 0U;
    CHECK(rex_uvarint_read_incremental(buffer, 10U, &offset, &value, NULL) == REX_UVARINT_INVALID);
    memset(buffer, 0xFFU, 9U);
    buffer[9] = 0x01U;
    offset = 10U;
    CHECK(
        rex_uvarint_read_incremental(buffer, 10U, &offset, &value, NULL) == REX_UVARINT_NEED_MORE
    );
    CHECK(offset == 10U);
    rex_buf_free(&out);
}

static void test_envelope(void)
{
    static const rex_u8 body_bytes[2] = {0x01U, 0x02U};
    rex_view body;
    rex_buf out;
    rex_message_kind kind;
    rex_size consumed;
    rex_view decoded;

    body.data = body_bytes;
    body.len = sizeof(body_bytes);
    rex_buf_init(&out);
    CHECK(rex_envelope_encode(&out, REX_MSG_ACTIVATE, body, NULL) == REX_OK);
    CHECK(out.len == 4U);
    CHECK(out.data[0] == 3U);
    CHECK(out.data[1] == (rex_u8)REX_MSG_ACTIVATE);
    CHECK(out.data[2] == 0x01U && out.data[3] == 0x02U);

    CHECK(
        rex_envelope_decode(view_of(out.data, out.len), &kind, &decoded, &consumed, NULL)
        == REX_ENVELOPE_OK
    );
    CHECK(kind == REX_MSG_ACTIVATE);
    CHECK(consumed == out.len);
    CHECK(decoded.len == 2U && decoded.data[0] == 0x01U && decoded.data[1] == 0x02U);

    CHECK(
        rex_envelope_decode(view_of(out.data, out.len - 1U), &kind, &decoded, &consumed, NULL)
        == REX_ENVELOPE_TRUNCATED
    );

    out.data[1] = 0xFFU;
    CHECK(
        rex_envelope_decode(view_of(out.data, out.len), &kind, &decoded, &consumed, NULL)
        == REX_ENVELOPE_INVALID
    );

    {
        static const rex_u8 truncated_length[1] = {0x80U};
        static const rex_u8 noncanonical_length[4] =
            {0x83U, 0x00U, (rex_u8)REX_MSG_ACTIVATE, 0x00U};
        rex_u8 overflow_length[11];

        CHECK(
            rex_envelope_decode(
                view_of(truncated_length, sizeof(truncated_length)),
                &kind,
                &decoded,
                &consumed,
                NULL
            )
            == REX_ENVELOPE_TRUNCATED
        );
        CHECK(
            rex_envelope_decode(
                view_of(noncanonical_length, sizeof(noncanonical_length)),
                &kind,
                &decoded,
                &consumed,
                NULL
            )
            == REX_ENVELOPE_INVALID
        );
        memset(overflow_length, 0x80U, 9U);
        overflow_length[9] = 0x02U;
        overflow_length[10] = (rex_u8)REX_MSG_ACTIVATE;
        CHECK(
            rex_envelope_decode(
                view_of(overflow_length, sizeof(overflow_length)),
                &kind,
                &decoded,
                &consumed,
                NULL
            )
            == REX_ENVELOPE_INVALID
        );
    }
    rex_buf_free(&out);
}

static void test_activate_codec(void)
{
    rex_wire_Activate value;
    rex_wire_Activate decoded;
    rex_buf out;
    rex_arena arena;
    rex_error err;
    rex_u8 duplicate[10];

    memset(&value, 0, sizeof(value));
    value.connection_id.data = "abc";
    value.connection_id.len = 3U;
    rex_buf_init(&out);
    rex_error_clear(&err);
    CHECK(rex_wire_Activate_write(&out, &value, 0U, &err) == REX_OK);
    rex_arena_init(&arena);
    CHECK(
        rex_wire_Activate_decode(view_of(out.data, out.len), &decoded, &arena, 0U, &err) == REX_OK
    );
    CHECK(decoded.connection_id.len == 3U);
    CHECK(memcmp(decoded.connection_id.data, "abc", 3U) == 0);

    /* Missing required field. */
    CHECK(
        rex_wire_Activate_decode(view_of(NULL, 0U), &decoded, &arena, 0U, &err) == REX_ERR_INVALID
    );

    /* Duplicate field. */
    duplicate[0] = 1U;
    duplicate[1] = 3U;
    duplicate[2] = 'a';
    duplicate[3] = 'b';
    duplicate[4] = 'c';
    duplicate[5] = 1U;
    duplicate[6] = 3U;
    duplicate[7] = 'a';
    duplicate[8] = 'b';
    duplicate[9] = 'c';
    CHECK(
        rex_wire_Activate_decode(view_of(duplicate, sizeof(duplicate)), &decoded, &arena, 0U, &err)
        == REX_ERR_INVALID
    );

    rex_arena_reset(&arena);
    rex_buf_free(&out);
}

static void test_hello_codec(void)
{
    rex_wire_Hello value;
    rex_wire_Hello decoded;
    rex_buf out;
    rex_arena arena;
    rex_error err;

    memset(&value, 0, sizeof(value));
    value.min_minor = 0U;
    value.max_minor = 0U;
    value.broker_id.data = "broker";
    value.broker_id.len = 6U;
    rex_buf_init(&out);
    rex_arena_init(&arena);
    rex_error_clear(&err);
    CHECK(rex_wire_Hello_write(&out, &value, 0U, &err) == REX_OK);
    CHECK(rex_wire_Hello_decode(view_of(out.data, out.len), &decoded, &arena, 0U, &err) == REX_OK);
    CHECK(decoded.min_minor == 0U && decoded.max_minor == 0U);
    CHECK(decoded.broker_id.len == 6U);
    CHECK(memcmp(decoded.broker_id.data, "broker", 6U) == 0);
    rex_arena_reset(&arena);
    rex_buf_free(&out);
}

static void test_exec_output_codec(void)
{
    rex_wire_ExecOutputChunk value;
    rex_wire_ExecOutputChunk decoded;
    rex_buf out;
    rex_arena arena;
    rex_error err;

    memset(&value, 0, sizeof(value));
    value.from_offset = 42U;
    value.text.data = "hello";
    value.text.len = 5U;
    rex_buf_init(&out);
    rex_arena_init(&arena);
    rex_error_clear(&err);
    CHECK(rex_wire_ExecOutputChunk_write(&out, &value, 0U, &err) == REX_OK);
    CHECK(
        rex_wire_ExecOutputChunk_decode(view_of(out.data, out.len), &decoded, &arena, 0U, &err)
        == REX_OK
    );
    CHECK(decoded.from_offset == 42U);
    CHECK(decoded.text.len == 5U);
    CHECK(memcmp(decoded.text.data, "hello", 5U) == 0);
    rex_arena_reset(&arena);
    rex_buf_free(&out);
}

static void test_instance_id_codec(void)
{
    rex_wire_InstanceId value;
    rex_wire_InstanceId decoded;
    rex_buf out;
    rex_arena arena;
    rex_error err;
    unsigned index;

    for (index = 0U; index < 16U; ++index)
        value.value[index] = (rex_u8)index;
    rex_buf_init(&out);
    rex_arena_init(&arena);
    rex_error_clear(&err);
    CHECK(rex_wire_InstanceId_write(&out, &value, 0U, &err) == REX_OK);
    CHECK(out.len == 16U);
    CHECK(
        rex_wire_InstanceId_decode(view_of(out.data, out.len), &decoded, &arena, 0U, &err) == REX_OK
    );
    CHECK(memcmp(decoded.value, value.value, 16U) == 0);
    rex_arena_reset(&arena);
    rex_buf_free(&out);
}

static void test_contract_tables(void)
{
    const rex_error_spec *spec;

    CHECK(rex_message_payload_for(REX_MSG_HELLO) == REX_PAYLOAD_HELLO);
    CHECK(rex_message_payload_for(REX_MSG_RAW_DATA) == REX_PAYLOAD_NONE);
    CHECK(rex_message_payload_for(REX_MSG_EXEC_TERMINAL) == REX_PAYLOAD_SOURCE_TERMINAL);
    CHECK(rex_message_encoding_for(REX_MSG_HELLO) == REX_MESSAGE_ENCODING_BOOTSTRAP);
    CHECK(rex_message_encoding_for(REX_MSG_RAW_DATA) == REX_MESSAGE_ENCODING_RAW);
    CHECK(rex_message_encoding_for(REX_MSG_EXEC_OUTPUT_CHUNK) == REX_MESSAGE_ENCODING_TLV);

    spec = rex_error_spec_by_wire("bad_request");
    CHECK(spec != NULL);
    CHECK(spec != NULL && spec->kind == REX_ERROR_KIND_INVALID_INPUT);
    CHECK(spec != NULL && !spec->retryable);
    spec = rex_error_spec_by_wire("invalid_workdir");
    CHECK(spec != NULL && spec->kind == REX_ERROR_KIND_INVALID_INPUT);
    CHECK(spec != NULL && !spec->retryable);
    spec = rex_error_spec_by_wire("transcript_sink_disabled");
    CHECK(spec != NULL && spec->kind == REX_ERROR_KIND_UNSUPPORTED);
    CHECK(strcmp(rex_error_kind_name(REX_ERROR_KIND_INVALID_INPUT), "invalid_input") == 0);
}

static void test_empty_envelope(void)
{
    rex_buf out;
    rex_message_kind kind;
    rex_view decoded;
    rex_size consumed;
    rex_u8 marker = 0U;
    rex_u8 two[2] = {0x01U, 0x02U};
    rex_view body;

    body.data = &marker;
    body.len = 0U;
    rex_buf_init(&out);
    CHECK(rex_envelope_encode(&out, REX_MSG_EXEC_STOPPED, body, NULL) == REX_OK);
    CHECK(out.len == 2U);
    CHECK(
        rex_envelope_decode(view_of(out.data, out.len), &kind, &decoded, &consumed, NULL)
        == REX_ENVELOPE_OK
    );
    CHECK(kind == REX_MSG_EXEC_STOPPED);
    CHECK(decoded.len == 0U);
    CHECK(
        rex_envelope_decode_limited(
            view_of(out.data, out.len),
            1U,
            &kind,
            &decoded,
            &consumed,
            NULL
        )
        == REX_ENVELOPE_OK
    );
    CHECK(
        rex_envelope_decode_limited(
            view_of(out.data, out.len),
            0U,
            &kind,
            &decoded,
            &consumed,
            NULL
        )
        == REX_ENVELOPE_OK
    );
    rex_buf_free(&out);

    body.data = two;
    body.len = 2U;
    rex_buf_init(&out);
    CHECK(rex_envelope_encode(&out, REX_MSG_ACTIVATE, body, NULL) == REX_OK);
    CHECK(out.len == 4U);
    CHECK(
        rex_envelope_decode_limited(
            view_of(out.data, out.len),
            2U,
            &kind,
            &decoded,
            &consumed,
            NULL
        )
        == REX_ENVELOPE_INVALID
    );
    rex_buf_free(&out);
}

static void test_vector_trailing_bytes(void)
{
    static const rex_u8 valid[] = {
        0x01U,
        0x01U,
        's',
        0x02U,
        0x01U,
        'i',
        0x03U,
        0x08U,
        0x01U,
        0x06U,
        0x01U,
        0x01U,
        'c',
        0x02U,
        0x01U,
        'm'
    };
    static const rex_u8 trailing[] = {
        0x01U,
        0x01U,
        's',
        0x02U,
        0x01U,
        'i',
        0x03U,
        0x09U,
        0x01U,
        0x06U,
        0x01U,
        0x01U,
        'c',
        0x02U,
        0x01U,
        'm',
        0x00U
    };
    rex_wire_ExecControlResponse value;
    rex_arena arena;
    rex_error err;

    rex_arena_init(&arena);
    rex_error_clear(&err);
    CHECK(
        rex_wire_ExecControlResponse_decode(view_of(valid, sizeof(valid)), &value, &arena, 0U, &err)
        == REX_OK
    );
    CHECK(value.warnings.count == 1U);
    rex_arena_reset(&arena);
    CHECK(
        rex_wire_ExecControlResponse_decode(
            view_of(trailing, sizeof(trailing)),
            &value,
            &arena,
            0U,
            &err
        )
        == REX_ERR_INVALID
    );
    rex_arena_reset(&arena);
}

static void test_import_minor_one(void)
{
    /* Independent ID-TLV vector: eight baseline fields, then optional field 9. */
    rex_u8 bytes[] = {1U, 1U, 't', 2U, 2U, '/', 'd', 3U,  1U, 1U, 4U, 1U, 2U, 5U,
                      1U, 0U, 6U,  1U, 0U, 7U,  1U,  's', 8U, 1U, 1U, 9U, 1U, 1U};
    rex_wire_ImportOpen value;
    rex_arena arena;
    rex_buf encoded;
    unsigned minor;

    rex_arena_init(&arena);
    rex_buf_init(&encoded);
    for (minor = 0U; minor <= 1U; ++minor) {
        CHECK(
            rex_wire_ImportOpen_decode(
                view_of(bytes, sizeof(bytes)),
                &value,
                &arena,
                (rex_u16)minor,
                NULL
            )
            == REX_OK
        );
        CHECK(value.has_destination_symlink_mode == (minor == 1U));
        if (minor == 1U)
            CHECK(
                value.destination_symlink_mode == REX_WIRE_TRANSFER_DESTINATION_SYMLINK_MODE_FOLLOW
            );
        /* Writing minor zero must omit field 9 even if the value contains it. */
        value.has_destination_symlink_mode = REX_TRUE;
        value.destination_symlink_mode = REX_WIRE_TRANSFER_DESTINATION_SYMLINK_MODE_FOLLOW;
        CHECK(rex_wire_ImportOpen_write(&encoded, &value, (rex_u16)minor, NULL) == REX_OK);
        CHECK(encoded.len == sizeof(bytes) - (minor == 0U ? 3U : 0U));
        CHECK(memcmp(encoded.data, bytes, encoded.len) == 0);
        CHECK(rex_wire_ImportOpen_size(&value, (rex_u16)minor) == encoded.len);
        rex_buf_clear(&encoded);
        rex_arena_reset(&arena);
    }
    bytes[sizeof(bytes) - 1U] = 2U;
    CHECK(
        rex_wire_ImportOpen_decode(view_of(bytes, sizeof(bytes)), &value, &arena, 1U, NULL)
        == REX_OK
    );
    CHECK(value.destination_symlink_mode == REX_WIRE_TRANSFER_DESTINATION_SYMLINK_MODE_REPLACE);
    rex_arena_reset(&arena);
    bytes[sizeof(bytes) - 1U] = 3U;
    CHECK(
        rex_wire_ImportOpen_decode(view_of(bytes, sizeof(bytes)), &value, &arena, 1U, NULL)
        == REX_ERR_INVALID
    );
    rex_arena_reset(&arena);
    CHECK(
        rex_wire_ImportOpen_decode(view_of(bytes, sizeof(bytes)), &value, &arena, 0U, NULL)
        == REX_OK
    );
    CHECK(!value.has_destination_symlink_mode);
    rex_arena_reset(&arena);
    rex_buf_free(&encoded);
}

static void test_transcript_gaps_minor_two(void)
{
    static const rex_u8 open_minor_two[] = {
        1U,
        3U,
        's',
        'i',
        'd',
        3U,
        1U,
        REX_WIRE_TRANSCRIPT_OPEN_MODE_RESUME,
        4U,
        1U,
        7U,
        5U,
        1U,
        9U
    };
    static const rex_u8 result_minor_two[] = {
        1U,  1U, 'x', 2U,  1U,
        16U, 3U, 1U,  20U, 4U,
        1U,  0U, 6U,  11U, 1U,
        9U,  1U, 1U,  4U,  2U,
        1U,  8U, 3U,  1U,  REX_WIRE_GAP_REASON_REPLAY_OVERFLOW
    };
    rex_wire_TranscriptOpen open;
    rex_wire_TranscriptOpen decoded_open;
    rex_wire_TranscriptOpenResult result;
    rex_wire_TranscriptOpenResult decoded_result;
    rex_wire_GapInfo gap;
    rex_arena arena;
    rex_buf encoded;

    memset(&open, 0, sizeof(open));
    open.public_session_id.data = "sid";
    open.public_session_id.len = 3U;
    open.mode = REX_WIRE_TRANSCRIPT_OPEN_MODE_RESUME;
    open.from_offset = 7U;
    open.gaps_from_offset = 9U;
    rex_buf_init(&encoded);
    CHECK(rex_wire_TranscriptOpen_write(&encoded, &open, 2U, NULL) == REX_OK);
    CHECK(encoded.len == sizeof(open_minor_two));
    CHECK(memcmp(encoded.data, open_minor_two, sizeof(open_minor_two)) == 0);
    CHECK(rex_wire_TranscriptOpen_size(&open, 2U) == sizeof(open_minor_two));

    rex_arena_init(&arena);
    CHECK(
        rex_wire_TranscriptOpen_decode(
            view_of(open_minor_two, sizeof(open_minor_two)),
            &decoded_open,
            &arena,
            2U,
            NULL
        )
        == REX_OK
    );
    CHECK(decoded_open.gaps_from_offset == 9U);
    rex_arena_reset(&arena);
    CHECK(
        rex_wire_TranscriptOpen_decode(
            view_of(open_minor_two, sizeof(open_minor_two)),
            &decoded_open,
            &arena,
            1U,
            NULL
        )
        == REX_OK
    );
    CHECK(decoded_open.gaps_from_offset == 0U);
    rex_arena_reset(&arena);
    rex_buf_clear(&encoded);
    CHECK(rex_wire_TranscriptOpen_write(&encoded, &open, 1U, NULL) == REX_OK);
    CHECK(encoded.len + 3U == sizeof(open_minor_two));
    CHECK(rex_wire_TranscriptOpen_size(&open, 1U) == encoded.len);

    memset(&result, 0, sizeof(result));
    result.path.data = "x";
    result.path.len = 1U;
    result.received_offset = 16U;
    result.total_bytes = 20U;
    result.has_gaps = REX_TRUE;
    gap.from_offset = 4U;
    gap.to_offset = 8U;
    gap.reason = REX_WIRE_GAP_REASON_REPLAY_OVERFLOW;
    result.gaps.items = &gap;
    result.gaps.count = 1U;
    rex_buf_clear(&encoded);
    CHECK(rex_wire_TranscriptOpenResult_write(&encoded, &result, 2U, NULL) == REX_OK);
    CHECK(encoded.len == sizeof(result_minor_two));
    CHECK(memcmp(encoded.data, result_minor_two, sizeof(result_minor_two)) == 0);
    CHECK(rex_wire_TranscriptOpenResult_size(&result, 2U) == sizeof(result_minor_two));
    CHECK(rex_wire_TranscriptOpenResult_size(&result, 1U) == sizeof(result_minor_two) - 13U);
    rex_buf_clear(&encoded);
    CHECK(rex_wire_TranscriptOpenResult_write(&encoded, &result, 1U, NULL) == REX_OK);
    CHECK(encoded.len == sizeof(result_minor_two) - 13U);
    CHECK(rex_wire_TranscriptOpenResult_size(&result, 1U) == encoded.len);

    rex_arena_reset(&arena);
    CHECK(
        rex_wire_TranscriptOpenResult_decode(
            view_of(result_minor_two, sizeof(result_minor_two)),
            &decoded_result,
            &arena,
            2U,
            NULL
        )
        == REX_OK
    );
    CHECK(decoded_result.has_gaps);
    CHECK(decoded_result.gaps.count == 1U);
    if (decoded_result.gaps.count == 1U) {
        rex_wire_GapInfo *decoded_gap = (rex_wire_GapInfo *)decoded_result.gaps.items;
        CHECK(decoded_gap[0].from_offset == 4U);
        CHECK(decoded_gap[0].to_offset == 8U);
        CHECK(decoded_gap[0].reason == REX_WIRE_GAP_REASON_REPLAY_OVERFLOW);
    }
    rex_arena_reset(&arena);
    CHECK(
        rex_wire_TranscriptOpenResult_decode(
            view_of(result_minor_two, sizeof(result_minor_two)),
            &decoded_result,
            &arena,
            1U,
            NULL
        )
        == REX_OK
    );
    CHECK(!decoded_result.has_gaps);
    rex_arena_reset(&arena);

    rex_buf_free(&encoded);
}

static void test_file_request_legacy_limits(void)
{
    rex_wire_FileReadRequest request;
    rex_buf body;
    rex_tlv_reader reader;
    rex_tlv_field field;
    rex_tlv_result next;
    rex_u64 value = 0U;
    int found = 0;

    memset(&request, 0, sizeof(request));
    request.path.data = (char *)"file";
    request.path.len = 4U;
    request.limit = 8U;
    rex_buf_init(&body);
    CHECK(rex_wire_FileReadRequest_write(&body, &request, 0U, NULL) == REX_OK);
    rex_tlv_reader_init(&reader, view_of(body.data, body.len));
    for (;;) {
        next = rex_tlv_next(&reader, &field, NULL);
        if (next == REX_TLV_END)
            break;
        CHECK(next == REX_TLV_FIELD);
        if (field.id == 4U) {
            CHECK(rex_uvarint_decode(view_of(field.payload, field.len), &value, NULL) == REX_OK);
            CHECK(value == 4194304U);
            found = 1;
        }
    }
    CHECK(found);
    rex_buf_free(&body);
}

static void tlv_put_u64(rex_buf *out, rex_u32 id, rex_u64 value)
{
    rex_size payload = rex_uvarint_size(value);

    CHECK(rex_wire_field_header(out, id, payload, NULL) == REX_OK);
    CHECK(rex_uvarint_write(out, value, NULL) == REX_OK);
}

static void tlv_put_bytes(rex_buf *out, rex_u32 id, const void *data, rex_size len)
{
    CHECK(rex_wire_field_header(out, id, len, NULL) == REX_OK);
    CHECK(rex_buf_append(out, data, len, NULL) == REX_OK);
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
    CHECK(rex_uvarint_write(&roots, 1U, NULL) == REX_OK);
    CHECK(rex_uvarint_write(&roots, root->len, NULL) == REX_OK);
    CHECK(rex_buf_append(&roots, root->data, root->len, NULL) == REX_OK);
    tlv_put_bytes(body, 6U, roots.data, roots.len);
    tlv_put_bytes(body, 7U, "s", 1U);
    tlv_put_u64(body, 8U, REX_WIRE_TRANSFER_COMPRESSION_NONE);
    CHECK(
        rex_wire_ImportOpen_decode(view_of(body->data, body->len), decoded, arena, 0U, err)
        == expected
    );
    rex_buf_free(&roots);
}

static void test_tlv_malformed(void)
{
    rex_tlv_reader reader;
    rex_tlv_field field;
    rex_error err;
    static const rex_u8 zero_id[] = {0x00U, 0x00U};
    static const rex_u8 huge_id[] = {0x80U, 0x80U, 0x80U, 0x80U, 0x10U, 0x00U};
    static const rex_u8 truncated_id[] = {0x80U};
    static const rex_u8 truncated_len[] = {0x01U, 0x80U};
    static const rex_u8 truncated_payload[] = {0x01U, 0x02U, 0xAAU};
    static const rex_u8 valid[] = {0x01U, 0x01U, 0xAAU};

    rex_error_clear(&err);
    rex_tlv_reader_init(&reader, view_of(zero_id, sizeof(zero_id)));
    CHECK(rex_tlv_next(&reader, &field, &err) == REX_TLV_INVALID);
    rex_tlv_reader_init(&reader, view_of(huge_id, sizeof(huge_id)));
    CHECK(rex_tlv_next(&reader, &field, &err) == REX_TLV_INVALID);
    rex_tlv_reader_init(&reader, view_of(truncated_id, sizeof(truncated_id)));
    CHECK(rex_tlv_next(&reader, &field, &err) == REX_TLV_INVALID);
    rex_tlv_reader_init(&reader, view_of(truncated_len, sizeof(truncated_len)));
    CHECK(rex_tlv_next(&reader, &field, &err) == REX_TLV_INVALID);
    rex_tlv_reader_init(&reader, view_of(truncated_payload, sizeof(truncated_payload)));
    CHECK(rex_tlv_next(&reader, &field, &err) == REX_TLV_INVALID);
    rex_tlv_reader_init(&reader, view_of(valid, sizeof(valid)));
    CHECK(rex_tlv_next(&reader, &field, &err) == REX_TLV_FIELD);
    CHECK(field.id == 1U && field.len == 1U && field.payload[0] == 0xAAU);
    CHECK(rex_tlv_next(&reader, &field, &err) == REX_TLV_END);
}

static void test_uvarint_edges(void)
{
    rex_u8 buffer[10];
    rex_size offset;
    rex_u64 value;
    rex_buf out;
    static const rex_u8 trailing[] = {0x01U, 0x00U};

    rex_error_clear(NULL);
    CHECK(rex_uvarint_decode(view_of(trailing, sizeof(trailing)), &value, NULL) == REX_ERR_INVALID);
    CHECK(rex_uvarint_size(0U) == 1U);
    CHECK(rex_uvarint_size(127U) == 1U);
    CHECK(rex_uvarint_size(128U) == 2U);
    CHECK(rex_uvarint_size(0xFFFFFFFFFFFFFFFFULL) == 10U);
    memset(buffer, 0xFFU, sizeof(buffer));
    buffer[9] = 0x01U;
    offset = 0U;
    CHECK(rex_uvarint_read(buffer, sizeof(buffer), &offset, &value, NULL) == REX_OK);
    CHECK(value == 0xFFFFFFFFFFFFFFFFULL && offset == sizeof(buffer));
    offset = 0U;
    CHECK(rex_uvarint_read(buffer, sizeof(buffer) - 1U, &offset, &value, NULL) == REX_ERR_INVALID);
    rex_buf_init(&out);
    CHECK(rex_uvarint_write(&out, 0U, NULL) == REX_OK);
    CHECK(out.len == rex_uvarint_size(0U));
    rex_buf_clear(&out);
    CHECK(rex_uvarint_write(&out, 0xFFFFFFFFFFFFFFFFULL, NULL) == REX_OK);
    CHECK(out.len == rex_uvarint_size(0xFFFFFFFFFFFFFFFFULL));
    rex_buf_free(&out);
}

static void test_wire_scalar_edges(void)
{
    rex_arena arena;
    rex_error err;
    rex_str str;
    rex_blob blob;
    rex_u8 bytes[2];
    rex_u8 small;
    rex_u32 wide;
    rex_bool boolean;
    double number;
    rex_buf out;
    static const rex_u8 invalid_utf8[] = {0xC0U, 0x80U};
    static const rex_u8 valid_utf8[] = {0xE2U, 0x82U, 0xACU};
    static const rex_u8 truncated_utf8[] = {0xE2U, 0x82U};
    static const rex_u8 bool_two[] = {0x02U};
    static const rex_u8 bool_true[] = {0x01U};
    static const rex_u8 bool_false[] = {0x00U};
    static const rex_u8 u8_overflow[] = {0x80U, 0x02U};
    static const rex_u8 u32_overflow[] = {0x80U, 0x80U, 0x80U, 0x80U, 0x10U};

    rex_arena_init(&arena);
    rex_error_clear(&err);
    CHECK(rex_wire_utf8_valid(valid_utf8, sizeof(valid_utf8)));
    CHECK(!rex_wire_utf8_valid(invalid_utf8, sizeof(invalid_utf8)));
    CHECK(!rex_wire_utf8_valid(truncated_utf8, sizeof(truncated_utf8)));
    CHECK(
        rex_wire_string_decode(view_of(invalid_utf8, sizeof(invalid_utf8)), &str, &arena, &err)
        == REX_ERR_INVALID
    );
    CHECK(rex_wire_string_decode(view_of(NULL, 0U), &str, &arena, &err) == REX_OK);
    CHECK(str.data == NULL && str.len == 0U);
    CHECK(rex_wire_blob_decode(view_of(NULL, 0U), &blob, &arena, &err) == REX_OK);
    CHECK(blob.data == NULL && blob.len == 0U);
    CHECK(rex_wire_bytes_decode(view_of(NULL, 0U), bytes, 1U, &err) == REX_ERR_INVALID);
    CHECK(rex_wire_bytes_decode(view_of(bytes, 0U), bytes, 0U, &err) == REX_OK);
    CHECK(rex_wire_bool_decode(view_of(bool_two, 1U), &boolean, &err) == REX_ERR_INVALID);
    CHECK(rex_wire_bool_decode(view_of(bool_true, 1U), &boolean, &err) == REX_OK && boolean);
    CHECK(rex_wire_bool_decode(view_of(bool_false, 1U), &boolean, &err) == REX_OK && !boolean);
    CHECK(
        rex_wire_u8_decode(view_of(u8_overflow, sizeof(u8_overflow)), &small, &err)
        == REX_ERR_INVALID
    );
    CHECK(
        rex_wire_u32_decode(view_of(u32_overflow, sizeof(u32_overflow)), &wide, &err)
        == REX_ERR_INVALID
    );
    rex_buf_init(&out);
    CHECK(rex_wire_f64_write(&out, 1.5, &err) == REX_OK);
    CHECK(out.len == 8U);
    CHECK(rex_wire_f64_decode(view_of(out.data, out.len), &number, &err) == REX_OK);
    CHECK(number == 1.5);
    CHECK(rex_wire_f64_decode(view_of(out.data, 7U), &number, &err) == REX_ERR_INVALID);
    rex_buf_free(&out);
    CHECK(rex_zigzag_decode(rex_zigzag_encode(0)) == 0);
    CHECK(rex_zigzag_decode(rex_zigzag_encode(-1)) == -1);
    CHECK(
        rex_zigzag_decode(rex_zigzag_encode((rex_i64)0x7FFFFFFFFFFFFFFFLL))
        == (rex_i64)0x7FFFFFFFFFFFFFFFLL
    );
    CHECK(
        rex_zigzag_decode(rex_zigzag_encode((rex_i64)(-0x7FFFFFFFFFFFFFFFLL - 1)))
        == (rex_i64)(-0x7FFFFFFFFFFFFFFFLL - 1)
    );
    rex_arena_reset(&arena);
}

static void test_generated_nested_missing_duplicate(void)
{
    rex_wire_Hello decoded_hello;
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

    /* Hello: missing required broker_id. */
    tlv_put_u64(&out, 1U, 0U);
    tlv_put_u64(&out, 2U, 0U);
    CHECK(
        rex_wire_Hello_decode(view_of(out.data, out.len), &decoded_hello, &arena, 0U, &err)
        == REX_ERR_INVALID
    );
    rex_buf_clear(&out);

    /* Hello: duplicate required broker_id. */
    tlv_put_u64(&out, 1U, 0U);
    tlv_put_u64(&out, 2U, 0U);
    tlv_put_bytes(&out, 3U, "a", 1U);
    tlv_put_bytes(&out, 3U, "b", 1U);
    CHECK(
        rex_wire_Hello_decode(view_of(out.data, out.len), &decoded_hello, &arena, 0U, &err)
        == REX_ERR_INVALID
    );
    rex_buf_clear(&out);

    /* ExecOpen nested start: missing required cmd. */
    tlv_put_u64(&nested, 4U, 0U);
    tlv_put_bytes(&out, 1U, nested.data, nested.len);
    CHECK(
        rex_wire_ExecOpen_decode(view_of(out.data, out.len), &decoded_open, &arena, 0U, &err)
        == REX_ERR_INVALID
    );
    rex_buf_clear(&out);
    rex_buf_clear(&nested);

    /* ExecOpen nested start: duplicate required cmd. */
    tlv_put_bytes(&nested, 1U, "echo", 4U);
    tlv_put_bytes(&nested, 1U, "echo", 4U);
    tlv_put_u64(&nested, 4U, 0U);
    tlv_put_bytes(&out, 1U, nested.data, nested.len);
    CHECK(
        rex_wire_ExecOpen_decode(view_of(out.data, out.len), &decoded_open, &arena, 0U, &err)
        == REX_ERR_INVALID
    );
    rex_buf_clear(&out);
    rex_buf_clear(&nested);

    /* ExecOpen nested start: valid. */
    tlv_put_bytes(&nested, 1U, "echo", 4U);
    tlv_put_u64(&nested, 4U, 0U);
    tlv_put_bytes(&out, 1U, nested.data, nested.len);
    CHECK(
        rex_wire_ExecOpen_decode(view_of(out.data, out.len), &decoded_open, &arena, 0U, &err)
        == REX_OK
    );
    CHECK(decoded_open.kind == REX_WIRE_EXEC_OPEN_KIND_START);
    CHECK(decoded_open.value.as_start.cmd.len == 4U);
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
    CHECK(decoded_import.roots.count == 1U);
    CHECK(((rex_wire_Root *)decoded_import.roots.items)[0].kind == REX_WIRE_ROOT_KIND_DIRECTORY);
    rex_buf_free(&out);
    rex_buf_free(&nested);
    rex_arena_reset(&arena);
}

static void test_generated_unknown_field(void)
{
    rex_wire_Hello value;
    rex_wire_Hello decoded_hello;
    rex_wire_ExecOpen decoded_open;
    rex_buf out;
    rex_buf nested;
    rex_arena arena;
    rex_error err;

    memset(&value, 0, sizeof(value));
    value.min_minor = 0U;
    value.max_minor = 2U;
    value.broker_id.data = "b";
    value.broker_id.len = 1U;
    rex_buf_init(&out);
    rex_buf_init(&nested);
    rex_arena_init(&arena);
    rex_error_clear(&err);
    CHECK(rex_wire_Hello_write(&out, &value, 0U, &err) == REX_OK);
    tlv_put_u64(&out, 99U, 7U);
    CHECK(
        rex_wire_Hello_decode(view_of(out.data, out.len), &decoded_hello, &arena, 0U, &err)
        == REX_OK
    );
    rex_buf_clear(&out);

    tlv_put_bytes(&nested, 1U, "echo", 4U);
    tlv_put_u64(&nested, 4U, 0U);
    tlv_put_u64(&nested, 99U, 7U);
    tlv_put_bytes(&out, 1U, nested.data, nested.len);
    CHECK(
        rex_wire_ExecOpen_decode(view_of(out.data, out.len), &decoded_open, &arena, 0U, &err)
        == REX_OK
    );
    CHECK(decoded_open.kind == REX_WIRE_EXEC_OPEN_KIND_START);
    rex_buf_free(&out);
    rex_buf_free(&nested);
    rex_arena_reset(&arena);
}

static void test_envelope_encode_limits(void)
{
    rex_buf out;
    rex_error err;
    rex_view body;

    rex_buf_init(&out);
    rex_error_clear(&err);
    body.data = NULL;
    body.len = (rex_size)REX_MAX_MESSAGE_BYTES;
    CHECK(rex_envelope_encode(&out, REX_MSG_HELLO, body, &err) == REX_ERR_INVALID);
    body.len = REX_SIZE_MAX;
    CHECK(rex_envelope_encode(&out, REX_MSG_HELLO, body, &err) == REX_ERR_INVALID);
    body.data = (const rex_u8 *)"x";
    body.len = 1U;
    CHECK(rex_envelope_encode(&out, REX_MSG_HELLO, body, &err) == REX_OK);
    rex_buf_free(&out);
}

static void test_generated_size_write_agreement(void)
{
    rex_wire_Hello hello;
    rex_wire_ExecOpen open;
    rex_buf out;
    rex_error err;

    memset(&hello, 0, sizeof(hello));
    hello.min_minor = 0U;
    hello.max_minor = 2U;
    hello.broker_id.data = "broker";
    hello.broker_id.len = 6U;
    rex_buf_init(&out);
    rex_error_clear(&err);
    CHECK(rex_wire_Hello_write(&out, &hello, 0U, &err) == REX_OK);
    CHECK(rex_wire_Hello_size(&hello, 0U) == out.len);
    rex_buf_clear(&out);

    memset(&open, 0, sizeof(open));
    open.kind = REX_WIRE_EXEC_OPEN_KIND_START;
    open.value.as_start.cmd.data = "echo";
    open.value.as_start.cmd.len = 4U;
    open.value.as_start.tty = REX_FALSE;
    CHECK(rex_wire_ExecOpen_write(&out, &open, 0U, &err) == REX_OK);
    CHECK(rex_wire_ExecOpen_size(&open, 0U) == out.len);
    rex_buf_free(&out);
}

#define REX_GENERATED_PLAIN_WIRE_TYPES(X) \
    X(Activate) \
    X(Activated) \
    X(SystemContext) \
    X(QuotaContext) \
    X(TransferWarning) \
    X(TransferUnconfirmed) \
    X(ErrorReply) \
    X(CaptureFailure) \
    X(DaemonIdentity) \
    X(DatagramHeader) \
    X(EntryEnd) \
    X(ExecWarning) \
    X(ExecControlResponse) \
    X(ExecStartRequest) \
    X(ExecResume) \
    X(ExecOutputChunk) \
    X(ExecProgress) \
    X(ExecPtySize) \
    X(ExecReadFailure) \
    X(ExecReleased) \
    X(ExecStopped) \
    X(ExecTakeover) \
    X(ExecWriteStart) \
    X(ExecYieldTime) \
    X(ExecYieldPolicy) \
    X(FileEditRequest) \
    X(FileEditResponse) \
    X(FileReadComplete) \
    X(FileReadRequest) \
    X(FileWriteResponse) \
    X(FileWriteStart) \
    X(ForwardAccept) \
    X(ForwardRegisterAck) \
    X(ForwardRemove) \
    X(ForwardRemoveAck) \
    X(Hello) \
    X(ImageReadComplete) \
    X(ImageReadRequest) \
    X(PatchApplyRequest) \
    X(PatchApplyResponse) \
    X(ReplayInfo) \
    X(ReverseRegistration) \
    X(ReverseRegistrationAck) \
    X(RootStart) \
    X(TargetCapabilities) \
    X(TargetInfoResponse) \
    X(TranscriptAck) \
    X(TranscriptAppendHeader) \
    X(TranscriptOpenResult) \
    X(TranscriptRead) \
    X(TranscriptReadResult) \
    X(TranscriptSealed) \
    X(Welcome)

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
            CHECK(rex_wire_##Name##_write(&output, &value, minor, &error) == REX_OK); \
            CHECK(expected == output.len); \
        } \
        rex_buf_free(&output); \
    } while (0)

#define CHECK_GENERATED_SIZE_WRITE(Name, setup) CHECK_GENERATED_SIZE_WRITE_FROM(Name, setup, 0U)

#define CHECK_GENERATED_PLAIN(Name) CHECK_GENERATED_SIZE_WRITE(Name, (void)0);

static void test_generated_size_write_agreement_all(void)
{
    REX_GENERATED_PLAIN_WIRE_TYPES(CHECK_GENERATED_PLAIN);
    CHECK_GENERATED_SIZE_WRITE(ProcessExit, value.kind = 1U);
    CHECK_GENERATED_SIZE_WRITE(TransferOutcome, value.kind = 1U);
    CHECK_GENERATED_SIZE_WRITE(SourceOutcome, value.kind = 1U; value.value.as_exited.kind = 1U);
    CHECK_GENERATED_SIZE_WRITE(
        BrokerCompletion, value.kind = 1U; value.value.as_captured.outcome.kind = 1U;
        value.value.as_captured.outcome.value.as_exited.kind = 1U
    );
    CHECK_GENERATED_SIZE_WRITE(ExecOpen, value.kind = 1U);
    CHECK_GENERATED_SIZE_WRITE(ExecReleaseMode, value.kind = 1U);
    CHECK_GENERATED_SIZE_WRITE(ProcessExit, value.kind = 2U);
    CHECK_GENERATED_SIZE_WRITE(TransferOutcome, value.kind = 2U);
    CHECK_GENERATED_SIZE_WRITE(SourceOutcome, value.kind = 2U);
    CHECK_GENERATED_SIZE_WRITE(BrokerCompletion, value.kind = 2U);
    CHECK_GENERATED_SIZE_WRITE(ExecOpen, value.kind = 2U);
    CHECK_GENERATED_SIZE_WRITE(ExecReleaseMode, value.kind = 2U);
    CHECK_GENERATED_SIZE_WRITE(TransferResult, value.outcome.kind = 1U);
    CHECK_GENERATED_SIZE_WRITE(
        SourceTerminal, value.outcome.kind = 1U; value.outcome.value.as_exited.kind = 1U
    );
    CHECK_GENERATED_SIZE_WRITE(ExecRelease, value.mode.kind = 1U);
    CHECK_GENERATED_SIZE_WRITE(
        TranscriptSeal, value.completion.kind = 1U;
        value.completion.value.as_captured.outcome.kind = 1U;
        value.completion.value.as_captured.outcome.value.as_exited.kind = 1U
    );
    CHECK_GENERATED_SIZE_WRITE_FROM(TransferDestinationSymlinkMode, value = 1U, 1U);
}

#define CHECK_GENERATED_ROUNDTRIP_IMPL(Name, setup, first_minor, check_unknown, check_malformed) \
    do { \
        rex_wire_##Name value; \
        rex_wire_##Name decoded; \
        rex_wire_##Name unknown_decoded; \
        rex_buf output; \
        rex_buf roundtrip; \
        rex_buf with_unknown; \
        rex_arena arena; \
        rex_error error; \
        rex_u16 minor; \
        rex_u8 unknown_payload = 0xA5U; \
        volatile int check_unknown_fields = (check_unknown); \
        memset(&value, 0, sizeof(value)); \
        setup; \
        rex_buf_init(&output); \
        rex_buf_init(&roundtrip); \
        rex_buf_init(&with_unknown); \
        rex_error_clear(&error); \
        for (minor = (first_minor); minor <= 2U; ++minor) { \
            rex_view encoded; \
            rex_result result; \
            rex_buf_clear(&output); \
            result = rex_wire_##Name##_write(&output, &value, minor, &error); \
            if (result != REX_OK) \
                fprintf(stderr, "roundtrip write %s minor %u: %s\n", #Name, minor, error.message); \
            CHECK(result == REX_OK); \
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
            CHECK(result == REX_OK); \
            if (result == REX_OK) { \
                CHECK(rex_wire_##Name##_size(&decoded, minor) == output.len); \
                rex_buf_clear(&roundtrip); \
                result = rex_wire_##Name##_write(&roundtrip, &decoded, minor, &error); \
                CHECK(result == REX_OK); \
                CHECK(roundtrip.len == output.len); \
                if (roundtrip.len == output.len) \
                    CHECK(memcmp(roundtrip.data, output.data, output.len) == 0); \
            } \
            rex_arena_reset(&arena); \
            if (check_malformed && output.len != 0U) { \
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
                CHECK(result == REX_ERR_INVALID); \
                if (output.len == 1U) \
                    output.data[0] = (char)saved; \
                rex_arena_reset(&arena); \
            } \
            if (check_unknown_fields) { \
                rex_buf_clear(&with_unknown); \
                result = rex_buf_append(&with_unknown, output.data, output.len, &error); \
                if (result == REX_OK) \
                    result = rex_wire_field_header(&with_unknown, 0x7FFFFFF0U, 1U, &error); \
                if (result == REX_OK) \
                    result = rex_buf_append(&with_unknown, &unknown_payload, 1U, &error); \
                CHECK(result == REX_OK); \
                if (result == REX_OK) { \
                    rex_view unknown_view; \
                    memset(&unknown_decoded, 0, sizeof(unknown_decoded)); \
                    rex_arena_init(&arena); \
                    unknown_view.data = (const rex_u8 *)with_unknown.data; \
                    unknown_view.len = with_unknown.len; \
                    result = rex_wire_##Name##_decode( \
                        unknown_view, \
                        &unknown_decoded, \
                        &arena, \
                        minor, \
                        &error \
                    ); \
                    if (result != REX_OK) \
                        fprintf( \
                            stderr, \
                            "unknown field %s minor %u: %s\n", \
                            #Name, \
                            minor, \
                            error.message \
                        ); \
                    CHECK(result == REX_OK); \
                    if (result == REX_OK) { \
                        CHECK(rex_wire_##Name##_size(&unknown_decoded, minor) == output.len); \
                        rex_buf_clear(&roundtrip); \
                        CHECK( \
                            rex_wire_##Name##_write(&roundtrip, &unknown_decoded, minor, &error) \
                            == REX_OK \
                        ); \
                        CHECK(roundtrip.len == output.len); \
                        if (roundtrip.len == output.len) \
                            CHECK(memcmp(roundtrip.data, output.data, output.len) == 0); \
                    } \
                    rex_arena_reset(&arena); \
                } \
            } \
        } \
        rex_buf_free(&with_unknown); \
        rex_buf_free(&roundtrip); \
        rex_buf_free(&output); \
    } while (0)

#define CHECK_GENERATED_ROUNDTRIP_FROM(Name, setup, first_minor) \
    CHECK_GENERATED_ROUNDTRIP_IMPL(Name, setup, first_minor, 1, 1)
#define CHECK_GENERATED_NO_UNKNOWN_FROM(Name, setup, first_minor) \
    CHECK_GENERATED_ROUNDTRIP_IMPL(Name, setup, first_minor, 0, 1)
#define CHECK_GENERATED_ROUNDTRIP(Name) CHECK_GENERATED_ROUNDTRIP_FROM(Name, (void)0, 0U);
#define CHECK_GENERATED_ROUNDTRIP_ENUM(Name) \
    CHECK_GENERATED_ROUNDTRIP_IMPL(Name, value = 1U, 0U, 0, 1);
#define CHECK_GENERATED_ROUNDTRIP_ENUM_FROM(Name, setup, first_minor) \
    CHECK_GENERATED_ROUNDTRIP_IMPL(Name, setup, first_minor, 0, 1)

static void test_generated_roundtrip_all(void)
{
    REX_GENERATED_PLAIN_WIRE_TYPES(CHECK_GENERATED_ROUNDTRIP);
    CHECK_GENERATED_ROUNDTRIP_ENUM(DestinationState);
    CHECK_GENERATED_ROUNDTRIP_ENUM(ExecLossReason);
    CHECK_GENERATED_ROUNDTRIP_ENUM(EntryKind);
    CHECK_GENERATED_ROUNDTRIP_ENUM(ExecCloseCause);
    CHECK_GENERATED_ROUNDTRIP_ENUM(TransferSymlinkMode);
    CHECK_GENERATED_ROUNDTRIP_ENUM(TransferCompression);
    CHECK_GENERATED_ROUNDTRIP_ENUM(ForwardProtocol);
    CHECK_GENERATED_ROUNDTRIP_ENUM(ForwardRole);
    CHECK_GENERATED_ROUNDTRIP_ENUM(GapReason);
    CHECK_GENERATED_ROUNDTRIP_ENUM(TransferMode);
    CHECK_GENERATED_ROUNDTRIP_ENUM(TransferOverwrite);
    CHECK_GENERATED_ROUNDTRIP_ENUM(RootKind);
    CHECK_GENERATED_ROUNDTRIP_ENUM(TranscriptOpenMode);
    CHECK_GENERATED_NO_UNKNOWN_FROM(InstanceId, (void)0, 0U);
    CHECK_GENERATED_NO_UNKNOWN_FROM(ProcessExit, value.kind = 1U, 0U);
    CHECK_GENERATED_NO_UNKNOWN_FROM(
        TransferOutcome, value.kind = 1U; value.value.as_snapshot.destination_state = 1U, 0U
    );
    CHECK_GENERATED_NO_UNKNOWN_FROM(
        SourceOutcome, value.kind = 1U; value.value.as_exited.kind = 1U, 0U
    );
    CHECK_GENERATED_NO_UNKNOWN_FROM(
        BrokerCompletion, value.kind = 1U; value.value.as_captured.outcome.kind = 1U;
        value.value.as_captured.outcome.value.as_exited.kind = 1U, 0U
    );
    CHECK_GENERATED_NO_UNKNOWN_FROM(ExecOpen, value.kind = 1U, 0U);
    CHECK_GENERATED_NO_UNKNOWN_FROM(ExecReleaseMode, value.kind = 1U, 0U);
    CHECK_GENERATED_NO_UNKNOWN_FROM(ProcessExit, value.kind = 2U, 0U);
    CHECK_GENERATED_NO_UNKNOWN_FROM(TransferOutcome, value.kind = 2U, 0U);
    CHECK_GENERATED_NO_UNKNOWN_FROM(SourceOutcome, value.kind = 2U, 0U);
    CHECK_GENERATED_NO_UNKNOWN_FROM(
        BrokerCompletion, value.kind = 2U; value.value.as_source_lost.reason = 1U, 0U
    );
    CHECK_GENERATED_NO_UNKNOWN_FROM(ExecOpen, value.kind = 2U, 0U);
    CHECK_GENERATED_NO_UNKNOWN_FROM(
        ExecReleaseMode, value.kind = 2U; value.value.as_abandon = 1U, 0U
    );
    CHECK_GENERATED_ROUNDTRIP_FROM(TransferComplete, value.destination_state = 1U, 0U);
    CHECK_GENERATED_ROUNDTRIP_FROM(EntryStart, value.kind = 1U, 0U);
    CHECK_GENERATED_ROUNDTRIP_FROM(ExecSourceLost, value.reason = 1U, 0U);
    CHECK_GENERATED_ROUNDTRIP_FROM(ExecStop, value.cause = 1U, 0U);
    CHECK_GENERATED_ROUNDTRIP_FROM(ExportOpen, value.symlink_mode = 1U; value.compression = 1U, 0U);
    CHECK_GENERATED_ROUNDTRIP_FROM(ForwardDial, (void)0, 0U);
    CHECK_GENERATED_ROUNDTRIP_FROM(ForwardRegister, value.role = 1U; value.protocol = 1U, 0U);
    CHECK_GENERATED_ROUNDTRIP_FROM(GapInfo, value.reason = 1U, 0U);
    CHECK_GENERATED_ROUNDTRIP_FROM(Root, value.kind = 1U, 0U);
    CHECK_GENERATED_ROUNDTRIP_FROM(
        ImportOpen, value.mode = 1U; value.overwrite = 1U; value.compression = 1U, 0U
    );
    CHECK_GENERATED_ROUNDTRIP_FROM(Roots, value.compression = 1U, 0U);
    CHECK_GENERATED_ROUNDTRIP_FROM(TranscriptOpen, value.mode = 1U, 0U);
    CHECK_GENERATED_ROUNDTRIP_FROM(
        TransferAccept, value.destination_mode = 1U; value.compression = 1U, 0U
    );
    CHECK_GENERATED_ROUNDTRIP_FROM(
        TransferResult, value.outcome.kind = 1U;
        value.outcome.value.as_snapshot.destination_state = 1U, 0U
    );
    CHECK_GENERATED_ROUNDTRIP_FROM(
        SourceTerminal, value.outcome.kind = 1U; value.outcome.value.as_exited.kind = 1U, 0U
    );
    CHECK_GENERATED_ROUNDTRIP_FROM(ExecRelease, value.mode.kind = 1U, 0U);
    CHECK_GENERATED_ROUNDTRIP_FROM(
        TranscriptSeal, value.completion.kind = 1U;
        value.completion.value.as_captured.outcome.kind = 1U;
        value.completion.value.as_captured.outcome.value.as_exited.kind = 1U, 0U
    );
    CHECK_GENERATED_ROUNDTRIP_ENUM_FROM(TransferDestinationSymlinkMode, value = 1U, 1U);
}

#undef CHECK_GENERATED_PLAIN
#undef CHECK_GENERATED_ROUNDTRIP
#undef CHECK_GENERATED_ROUNDTRIP_ENUM
#undef CHECK_GENERATED_ROUNDTRIP_ENUM_FROM
#undef CHECK_GENERATED_ROUNDTRIP_IMPL
#undef CHECK_GENERATED_ROUNDTRIP_FROM
#undef CHECK_GENERATED_NO_UNKNOWN_FROM
#undef CHECK_GENERATED_SIZE_WRITE
#undef CHECK_GENERATED_SIZE_WRITE_FROM
#undef REX_GENERATED_PLAIN_WIRE_TYPES

static void test_contract_lookup_edges(void)
{
    CHECK(strcmp(rex_error_kind_name((rex_error_kind)99), "") == 0);
    CHECK(rex_error_spec_by_wire(NULL) == NULL);
    CHECK(rex_error_spec_by_wire("no_such_error") == NULL);
    CHECK(strcmp(rex_message_kind_name((rex_message_kind)999), "") == 0);
    CHECK(rex_message_since_minor((rex_message_kind)999) == 0U);
    CHECK(rex_message_payload_for((rex_message_kind)999) == REX_PAYLOAD_NONE);
    CHECK(rex_message_encoding_for((rex_message_kind)999) == REX_MESSAGE_ENCODING_TLV);
    CHECK(rex_message_max_envelope_bytes((rex_message_kind)999) == REX_MAX_MESSAGE_BYTES);
}

int main(void)
{
    test_varint();
    test_envelope();
    test_activate_codec();
    test_hello_codec();
    test_exec_output_codec();
    test_instance_id_codec();
    test_contract_tables();
    test_empty_envelope();
    test_vector_trailing_bytes();
    test_import_minor_one();
    test_transcript_gaps_minor_two();
    test_file_request_legacy_limits();
    test_tlv_malformed();
    test_uvarint_edges();
    test_wire_scalar_edges();
    test_generated_nested_missing_duplicate();
    test_generated_unknown_field();
    test_envelope_encode_limits();
    test_generated_size_write_agreement();
    test_generated_size_write_agreement_all();
    test_generated_roundtrip_all();
    test_contract_lookup_edges();
    if (failures != 0) {
        fprintf(stderr, "%d wire test failure(s)\n", failures);
        return 1;
    }
    printf("wire tests passed\n");
    return 0;
}
