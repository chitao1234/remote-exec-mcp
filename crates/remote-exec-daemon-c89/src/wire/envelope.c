#include "rex/rex_envelope.h"

#include <string.h>

#include "rex/generated/contract.h"

static rex_result
envelope_length(rex_size body_len, rex_message_kind kind, rex_size *length, rex_error *err)
{
    if (body_len > REX_SIZE_MAX - 1U) {
        rex_error_set(err, REX_ERR_INVALID, "envelope body is too large");
        return REX_ERR_INVALID;
    }
    *length = body_len + 1U;
    if ((rex_u64)*length > REX_MAX_MESSAGE_BYTES) {
        rex_error_set(err, REX_ERR_INVALID, "envelope exceeds the message limit");
        return REX_ERR_INVALID;
    }
    if ((rex_u64)*length > rex_message_max_envelope_bytes(kind)) {
        rex_error_set(err, REX_ERR_INVALID, "envelope exceeds the message kind limit");
        return REX_ERR_INVALID;
    }
    return REX_OK;
}

rex_result rex_envelope_encode(rex_buf *out, rex_message_kind kind, rex_view body, rex_error *err)
{
    rex_size length;
    rex_result result = envelope_length(body.len, kind, &length, err);

    if (result != REX_OK)
        return result;
    result = rex_uvarint_write(out, (rex_u64)length, err);
    if (result != REX_OK)
        return result;
    result = rex_buf_append_u8(out, (rex_u8)kind, err);
    if (result != REX_OK)
        return result;
    return rex_buf_append(out, body.data, body.len, err);
}

rex_result rex_envelope_wrap(rex_buf *body, rex_message_kind kind, rex_error *err)
{
    rex_u8 header[11]; /* u64 varint plus kind */
    rex_buf prefix;
    rex_size length;
    rex_size headroom;
    rex_result result;

    if (body == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "envelope body is null");
        return REX_ERR_INVALID;
    }
    result = envelope_length(body->len, kind, &length, err);
    if (result != REX_OK)
        return result;
    prefix.base = prefix.data = header;
    prefix.cap = sizeof(header);
    prefix.len = 0U;
    rex_uvarint_write(&prefix, (rex_u64)length, NULL);
    rex_buf_append_u8(&prefix, (rex_u8)kind, NULL);
    headroom = body->base != NULL ? (rex_size)(body->data - body->base) : 0U;
    if (headroom < prefix.len) {
        if (body->len > REX_SIZE_MAX - prefix.len) {
            rex_error_set(err, REX_ERR_NOMEM, "envelope capacity overflow");
            return REX_ERR_NOMEM;
        }
        result = rex_buf_reserve(body, body->len + prefix.len, err);
        if (result != REX_OK)
            return result;
        memmove(body->base + prefix.len, body->data, body->len);
        body->data = body->base + prefix.len;
    }
    body->data -= prefix.len;
    memcpy(body->data, header, prefix.len);
    body->len += prefix.len;
    return REX_OK;
}

rex_envelope_status rex_envelope_decode_limited(
    rex_view input,
    rex_u64 max_envelope_bytes,
    rex_message_kind *kind,
    rex_view *body,
    rex_size *consumed,
    rex_error *err
)
{
    rex_size offset = 0U;
    rex_u64 length;
    rex_u8 raw_kind;
    rex_uvarint_status length_status;

    *consumed = 0U;
    length_status = rex_uvarint_read_incremental(input.data, input.len, &offset, &length, err);
    if (length_status == REX_UVARINT_NEED_MORE)
        return REX_ENVELOPE_TRUNCATED;
    if (length_status != REX_UVARINT_OK)
        return REX_ENVELOPE_INVALID;
    if (length == 0U) {
        rex_error_set(err, REX_ERR_INVALID, "zero envelope length");
        return REX_ENVELOPE_INVALID;
    }
    if (length > REX_MAX_MESSAGE_BYTES) {
        rex_error_set(err, REX_ERR_INVALID, "envelope exceeds the message limit");
        return REX_ENVELOPE_INVALID;
    }
    if (max_envelope_bytes != 0U && length > max_envelope_bytes) {
        rex_error_set(err, REX_ERR_INVALID, "envelope exceeds the local limit");
        return REX_ENVELOPE_INVALID;
    }
    if (length > (rex_u64)(input.len - offset)) {
        return REX_ENVELOPE_TRUNCATED;
    }
    raw_kind = input.data[offset];
    if (!rex_message_kind_from_id(raw_kind, kind)) {
        rex_error_set(err, REX_ERR_INVALID, "unknown message kind");
        return REX_ENVELOPE_INVALID;
    }
    if (length > rex_message_max_envelope_bytes(*kind)) {
        rex_error_set(err, REX_ERR_INVALID, "envelope exceeds the message kind limit");
        return REX_ENVELOPE_INVALID;
    }
    body->data = input.data + offset + 1U;
    body->len = (rex_size)length - 1U;
    *consumed = offset + (rex_size)length;
    return REX_ENVELOPE_OK;
}

rex_envelope_status rex_envelope_decode(
    rex_view input,
    rex_message_kind *kind,
    rex_view *body,
    rex_size *consumed,
    rex_error *err
)
{
    return rex_envelope_decode_limited(input, REX_MAX_MESSAGE_BYTES, kind, body, consumed, err);
}
