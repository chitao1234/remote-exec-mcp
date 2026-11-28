#include "rex/rex_wire.h"

#include <stdlib.h>
#include <string.h>

#define REX_ARENA_BLOCK_SIZE 8192U
#define REX_EXTENSION_MAX_DEPTH 64

struct rex_arena_block {
    rex_arena_block *next;
    rex_u8 *raw;
    rex_u8 *data;
    rex_size used;
    rex_size cap;
};

static rex_size rex_align_up(rex_size value, rex_size align)
{
    return (value + align - 1U) & ~(align - 1U);
}

void rex_arena_init(rex_arena *arena)
{
    if (arena != NULL)
        arena->head = NULL;
}

void rex_arena_reset(rex_arena *arena)
{
    rex_arena_block *block;

    if (arena == NULL)
        return;
    block = arena->head;
    while (block != NULL) {
        rex_arena_block *next = block->next;
        free(block->raw);
        free(block);
        block = next;
    }
    arena->head = NULL;
}

void *rex_arena_alloc(rex_arena *arena, rex_size size, rex_size align, rex_error *err)
{
    rex_arena_block *block;
    rex_size start;
    rex_size header;
    rex_size block_align;

    if (arena == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "arena is null");
        return NULL;
    }
    if (size == 0U)
        return NULL;
    if (align < 1U)
        align = 1U;
    if ((align & (align - 1U)) != 0U) {
        rex_error_set(err, REX_ERR_INVALID, "arena alignment is not a power of two");
        return NULL;
    }
    if (align > 8U) {
        rex_error_set(err, REX_ERR_INVALID, "arena alignment above 8 is unsupported");
        return NULL;
    }
    block_align = 8U;
    if (size > REX_SIZE_MAX - block_align) {
        rex_error_set(err, REX_ERR_NOMEM, "arena allocation overflow");
        return NULL;
    }
    block = arena->head;
    if (block != NULL) {
        start = rex_align_up(block->used, align);
        if (start <= block->cap && size <= block->cap - start) {
            block->used = start + size;
            return block->data + start;
        }
    }
    header = REX_ARENA_BLOCK_SIZE;
    if (size > header)
        header = size;
    block = (rex_arena_block *)calloc(1U, sizeof(*block));
    if (block == NULL) {
        rex_error_set(err, REX_ERR_NOMEM, "arena block allocation failed");
        return NULL;
    }
    block->raw = (rex_u8 *)malloc(header + block_align);
    if (block->raw == NULL) {
        free(block);
        rex_error_set(err, REX_ERR_NOMEM, "arena data allocation failed");
        return NULL;
    }
    {
        rex_u8 *aligned = block->raw;
        rex_size address = (rex_size)(void *)aligned;
        rex_size adjustment = 0U;
        rex_size remainder = address & (block_align - 1U);
        if (remainder != 0U)
            adjustment = block_align - remainder;
        aligned += adjustment;
        block->data = aligned;
    }
    block->cap = header;
    block->used = size;
    block->next = arena->head;
    arena->head = block;
    return block->data;
}

void rex_tlv_reader_init(rex_tlv_reader *reader, rex_view bytes)
{
    reader->data = bytes.data;
    reader->len = bytes.len;
    reader->offset = 0U;
}

rex_uvarint_status rex_uvarint_read_incremental(
    const rex_u8 *data,
    rex_size len,
    rex_size *offset,
    rex_u64 *out,
    rex_error *err
)
{
    rex_u64 result = 0U;
    rex_size position;
    unsigned index;

    /* An empty or exhausted range needs more input, even when data is NULL.
       A NULL non-empty range or an offset past the end is invalid. */
    if (offset == NULL || out == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid varint arguments");
        return REX_UVARINT_INVALID;
    }
    position = *offset;
    if (position > len) {
        rex_error_set(err, REX_ERR_INVALID, "invalid varint offset");
        return REX_UVARINT_INVALID;
    }
    if (position == len)
        return REX_UVARINT_NEED_MORE;
    if (data == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid varint arguments");
        return REX_UVARINT_INVALID;
    }

    /* One-byte and two-byte values dominate; keep them out of the loop. */
    {
        rex_u8 first = data[position];
        if ((first & 0x80U) == 0U) {
            *out = (rex_u64)first;
            *offset = position + 1U;
            return REX_UVARINT_OK;
        }
        if (len - position >= 2U) {
            rex_u8 second = data[position + 1U];
            if ((second & 0x80U) == 0U) {
                if (second == 0U) {
                    rex_error_set(err, REX_ERR_INVALID, "non-canonical varint");
                    return REX_UVARINT_INVALID;
                }
                *out = (rex_u64)(first & 0x7fU)
                    | ((rex_u64)second << 7U);
                *offset = position + 2U;
                return REX_UVARINT_OK;
            }
        }
    }

    for (index = 0U; index < 10U; ++index) {
        rex_u8 byte;
        if (position >= len)
            return REX_UVARINT_NEED_MORE;
        byte = data[position++];
        if (index == 9U && byte > 1U) {
            rex_error_set(err, REX_ERR_INVALID, "varint overflow");
            return REX_UVARINT_INVALID;
        }
        result |= (rex_u64)(byte & 0x7fU) << (index * 7U);
        if ((byte & 0x80U) == 0U) {
            if (index > 0U && byte == 0U) {
                rex_error_set(err, REX_ERR_INVALID, "non-canonical varint");
                return REX_UVARINT_INVALID;
            }
            *out = result;
            *offset = position;
            return REX_UVARINT_OK;
        }
    }
    rex_error_set(err, REX_ERR_INVALID, "varint overflow");
    return REX_UVARINT_INVALID;
}

rex_result rex_uvarint_read(
    const rex_u8 *data,
    rex_size len,
    rex_size *offset,
    rex_u64 *out,
    rex_error *err
)
{
    rex_uvarint_status status = rex_uvarint_read_incremental(
        data,
        len,
        offset,
        out,
        err
    );

    if (status == REX_UVARINT_NEED_MORE) {
        rex_error_set(err, REX_ERR_INVALID, "truncated varint");
        return REX_ERR_INVALID;
    }
    return (status == REX_UVARINT_OK) ? REX_OK : REX_ERR_INVALID;
}

rex_result rex_uvarint_decode(rex_view bytes, rex_u64 *out, rex_error *err)
{
    rex_size offset = 0U;
    rex_result result = rex_uvarint_read(bytes.data, bytes.len, &offset, out, err);
    if (result != REX_OK)
        return result;
    if (offset != bytes.len) {
        rex_error_set(err, REX_ERR_INVALID, "trailing integer bytes");
        return REX_ERR_INVALID;
    }
    return REX_OK;
}

rex_size rex_uvarint_size(rex_u64 value)
{
    rex_size size = 1U;
    while (value >= 0x80U) {
        ++size;
        value >>= 7U;
    }
    return size;
}

rex_result rex_uvarint_write(rex_buf *out, rex_u64 value, rex_error *err)
{
    rex_u8 buffer[10];
    rex_size count = 0U;

    if (value < 0x80U)
        return rex_buf_append_u8(out, (rex_u8)value, err);
    do {
        rex_u8 byte = (rex_u8)(value & 0x7fU);
        value >>= 7U;
        if (value != 0U)
            byte |= 0x80U;
        buffer[count++] = byte;
    } while (value != 0U);
    return rex_buf_append(out, buffer, count, err);
}

rex_tlv_result rex_tlv_next(rex_tlv_reader *reader, rex_tlv_field *field, rex_error *err)
{
    rex_u64 raw_id = 0U;
    rex_u64 raw_len = 0U;
    rex_result result;

    if (reader->offset == reader->len)
        return REX_TLV_END;
    result = rex_uvarint_read(reader->data, reader->len, &reader->offset, &raw_id, err);
    if (result != REX_OK)
        return REX_TLV_INVALID;
    if (raw_id == 0U || raw_id > 0xFFFFFFFFULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid field id");
        return REX_TLV_INVALID;
    }
    result = rex_uvarint_read(reader->data, reader->len, &reader->offset, &raw_len, err);
    if (result != REX_OK)
        return REX_TLV_INVALID;
    if (raw_len > (rex_u64)(reader->len - reader->offset)) {
        rex_error_set(err, REX_ERR_INVALID, "truncated field payload");
        return REX_TLV_INVALID;
    }
    field->id = (rex_u32)raw_id;
    field->len = (rex_size)raw_len;
    field->payload = reader->data + reader->offset;
    reader->offset += field->len;
    return REX_TLV_FIELD;
}

rex_u64 rex_zigzag_encode(rex_i64 value)
{
    return ((rex_u64)value << 1U) ^ (rex_u64)-(value < 0);
}

rex_i64 rex_zigzag_decode(rex_u64 value)
{
    if ((value & 1U) != 0U)
        return -1 - (rex_i64)(value >> 1U);
    return (rex_i64)(value >> 1U);
}

static rex_result rex_decode_uvarint_range(
    rex_view bytes,
    rex_u64 maximum,
    rex_u64 *out,
    rex_error *err
)
{
    rex_u64 value;
    rex_result result = rex_uvarint_decode(bytes, &value, err);
    if (result != REX_OK)
        return result;
    if (value > maximum) {
        rex_error_set(err, REX_ERR_INVALID, "unsigned integer out of range");
        return REX_ERR_INVALID;
    }
    *out = value;
    return REX_OK;
}

rex_result rex_wire_u8_decode(rex_view bytes, rex_u8 *out, rex_error *err)
{
    rex_u64 value;
    rex_result result = rex_decode_uvarint_range(bytes, 0xFFU, &value, err);
    if (result != REX_OK)
        return result;
    *out = (rex_u8)value;
    return REX_OK;
}

rex_result rex_wire_u16_decode(rex_view bytes, rex_u16 *out, rex_error *err)
{
    rex_u64 value;
    rex_result result = rex_decode_uvarint_range(bytes, 0xFFFFU, &value, err);
    if (result != REX_OK)
        return result;
    *out = (rex_u16)value;
    return REX_OK;
}

rex_result rex_wire_u32_decode(rex_view bytes, rex_u32 *out, rex_error *err)
{
    rex_u64 value;
    rex_result result = rex_decode_uvarint_range(bytes, 0xFFFFFFFFULL, &value, err);
    if (result != REX_OK)
        return result;
    *out = (rex_u32)value;
    return REX_OK;
}

rex_result rex_wire_u64_decode(rex_view bytes, rex_u64 *out, rex_error *err)
{
    return rex_uvarint_decode(bytes, out, err);
}

rex_result rex_wire_i32_decode(rex_view bytes, rex_i32 *out, rex_error *err)
{
    rex_u64 raw;
    rex_i64 value;
    rex_result result = rex_uvarint_decode(bytes, &raw, err);
    if (result != REX_OK)
        return result;
    value = rex_zigzag_decode(raw);
    if (value < -2147483648LL || value > 2147483647LL) {
        rex_error_set(err, REX_ERR_INVALID, "signed integer out of range");
        return REX_ERR_INVALID;
    }
    *out = (rex_i32)value;
    return REX_OK;
}

rex_result rex_wire_i64_decode(rex_view bytes, rex_i64 *out, rex_error *err)
{
    rex_u64 raw;
    rex_result result = rex_uvarint_decode(bytes, &raw, err);
    if (result != REX_OK)
        return result;
    *out = rex_zigzag_decode(raw);
    return REX_OK;
}

rex_result rex_wire_bool_decode(rex_view bytes, rex_bool *out, rex_error *err)
{
    if (bytes.len != 1U || bytes.data[0] > 1U) {
        rex_error_set(err, REX_ERR_INVALID, "invalid bool");
        return REX_ERR_INVALID;
    }
    *out = (bytes.data[0] != 0U) ? REX_TRUE : REX_FALSE;
    return REX_OK;
}

rex_result rex_wire_f64_decode(rex_view bytes, double *out, rex_error *err)
{
    rex_u64 bits = 0U;
    unsigned index;

    if (bytes.len != 8U) {
        rex_error_set(err, REX_ERR_INVALID, "invalid f64");
        return REX_ERR_INVALID;
    }
    for (index = 0U; index < 8U; ++index)
        bits |= (rex_u64)bytes.data[index] << (index * 8U);
    memcpy(out, &bits, sizeof(bits));
    return REX_OK;
}

rex_result rex_wire_f64_write(rex_buf *out, double value, rex_error *err)
{
    rex_u64 bits;
    unsigned index;
    rex_result result;

    memcpy(&bits, &value, sizeof(bits));
    for (index = 0U; index < 8U; ++index) {
        result = rex_buf_append_u8(out, (rex_u8)(bits >> (index * 8U)), err);
        if (result != REX_OK)
            return result;
    }
    return REX_OK;
}

rex_bool rex_wire_utf8_valid(const rex_u8 *data, rex_size len)
{
    rex_size index = 0U;

    while (index < len) {
        rex_u8 first = data[index];
        rex_u32 code;
        rex_u32 minimum;
        rex_size need;
        rex_size i;

        ++index;
        if (first < 0x80U)
            continue;
        if ((first & 0xE0U) == 0xC0U) {
            code = (rex_u32)(first & 0x1FU);
            minimum = 0x80U;
            need = 1U;
        } else if ((first & 0xF0U) == 0xE0U) {
            code = (rex_u32)(first & 0x0FU);
            minimum = 0x800U;
            need = 2U;
        } else if ((first & 0xF8U) == 0xF0U) {
            code = (rex_u32)(first & 0x07U);
            minimum = 0x10000U;
            need = 3U;
        } else {
            return REX_FALSE;
        }
        if (len - index < need)
            return REX_FALSE;
        for (i = 0U; i < need; ++i) {
            rex_u8 next = data[index + i];
            if ((next & 0xC0U) != 0x80U)
                return REX_FALSE;
            code = (code << 6U) | (rex_u32)(next & 0x3FU);
        }
        index += need;
        if (code < minimum || code > 0x10FFFFU)
            return REX_FALSE;
        if (code >= 0xD800U && code <= 0xDFFFU)
            return REX_FALSE;
    }
    return REX_TRUE;
}

rex_result rex_wire_string_decode(rex_view bytes, rex_str *out, rex_arena *arena, rex_error *err)
{
    char *copy;

    if (!rex_wire_utf8_valid(bytes.data, bytes.len)) {
        rex_error_set(err, REX_ERR_INVALID, "invalid UTF-8 string");
        return REX_ERR_INVALID;
    }
    if (bytes.len == 0U) {
        out->data = NULL;
        out->len = 0U;
        return REX_OK;
    }
    copy = (char *)rex_arena_alloc(arena, bytes.len + 1U, 1U, err);
    if (copy == NULL)
        return REX_ERR_NOMEM;
    memcpy(copy, bytes.data, bytes.len);
    copy[bytes.len] = '\0';
    out->data = copy;
    out->len = bytes.len;
    return REX_OK;
}

rex_result rex_wire_blob_decode(rex_view bytes, rex_blob *out, rex_arena *arena, rex_error *err)
{
    rex_u8 *copy;

    if (bytes.len == 0U) {
        out->data = NULL;
        out->len = 0U;
        return REX_OK;
    }
    copy = (rex_u8 *)rex_arena_alloc(arena, bytes.len, 1U, err);
    if (copy == NULL)
        return REX_ERR_NOMEM;
    memcpy(copy, bytes.data, bytes.len);
    out->data = copy;
    out->len = bytes.len;
    return REX_OK;
}

rex_result rex_wire_bytes_decode(rex_view bytes, rex_u8 *out, rex_size size, rex_error *err)
{
    if (bytes.len != size) {
        rex_error_set(err, REX_ERR_INVALID, "invalid byte array size");
        return REX_ERR_INVALID;
    }
    if (size != 0U)
        memcpy(out, bytes.data, size);
    return REX_OK;
}

static rex_bool rex_extension_map(rex_view bytes, rex_size *offset, int depth, rex_error *err);

static rex_bool rex_extension_value(
    rex_u8 kind,
    rex_view payload,
    int depth,
    rex_error *err
)
{
    rex_u64 number;
    rex_size offset;

    if (depth > REX_EXTENSION_MAX_DEPTH) {
        rex_error_set(err, REX_ERR_INVALID, "extension nesting is too deep");
        return REX_FALSE;
    }
    switch (kind) {
    case 0U:
        if (payload.len != 0U) {
            rex_error_set(err, REX_ERR_INVALID, "invalid null extension");
            return REX_FALSE;
        }
        return REX_TRUE;
    case 1U:
        if (payload.len != 1U || payload.data[0] > 1U) {
            rex_error_set(err, REX_ERR_INVALID, "invalid bool extension");
            return REX_FALSE;
        }
        return REX_TRUE;
    case 2U:
    case 3U:
        offset = 0U;
        if (rex_uvarint_read(payload.data, payload.len, &offset, &number, err) != REX_OK)
            return REX_FALSE;
        if (offset != payload.len) {
            rex_error_set(err, REX_ERR_INVALID, "trailing extension integer bytes");
            return REX_FALSE;
        }
        return REX_TRUE;
    case 4U:
        if (payload.len != 8U) {
            rex_error_set(err, REX_ERR_INVALID, "invalid float64 extension");
            return REX_FALSE;
        }
        return REX_TRUE;
    case 5U:
        if (!rex_wire_utf8_valid(payload.data, payload.len)) {
            rex_error_set(err, REX_ERR_INVALID, "invalid extension UTF-8");
            return REX_FALSE;
        }
        return REX_TRUE;
    case 6U:
        return REX_TRUE;
    case 7U: {
        rex_size declared;
        rex_size i;
        offset = 0U;
        if (rex_uvarint_read(payload.data, payload.len, &offset, &number, err) != REX_OK)
            return REX_FALSE;
        if (number > (rex_u64)(payload.len - offset)) {
            rex_error_set(err, REX_ERR_INVALID, "invalid extension array count");
            return REX_FALSE;
        }
        declared = (rex_size)number;
        for (i = 0U; i < declared; ++i) {
            rex_u8 inner_kind;
            rex_view inner;
            rex_u64 inner_len;
            if (offset >= payload.len) {
                rex_error_set(err, REX_ERR_INVALID, "truncated extension array");
                return REX_FALSE;
            }
            inner_kind = payload.data[offset++];
            if (rex_uvarint_read(payload.data, payload.len, &offset, &inner_len, err) != REX_OK)
                return REX_FALSE;
            if (inner_len > (rex_u64)(payload.len - offset)) {
                rex_error_set(err, REX_ERR_INVALID, "truncated extension array value");
                return REX_FALSE;
            }
            inner.data = payload.data + offset;
            inner.len = (rex_size)inner_len;
            offset += inner.len;
            if (!rex_extension_value(inner_kind, inner, depth + 1, err))
                return REX_FALSE;
        }
        if (offset != payload.len) {
            rex_error_set(err, REX_ERR_INVALID, "trailing extension array bytes");
            return REX_FALSE;
        }
        return REX_TRUE;
    }
    case 8U:
        offset = 0U;
        return rex_extension_map(payload, &offset, depth + 1, err)
            && offset == payload.len;
    default:
        rex_error_set(err, REX_ERR_INVALID, "unknown extension kind");
        return REX_FALSE;
    }
}

static rex_bool rex_extension_map(rex_view bytes, rex_size *offset, int depth, rex_error *err)
{
    rex_u64 count;
    rex_u64 index;

    if (depth > REX_EXTENSION_MAX_DEPTH) {
        rex_error_set(err, REX_ERR_INVALID, "extension nesting is too deep");
        return REX_FALSE;
    }
    if (rex_uvarint_read(bytes.data, bytes.len, offset, &count, err) != REX_OK)
        return REX_FALSE;
    if (count > (rex_u64)(bytes.len - *offset) / 3U) {
        rex_error_set(err, REX_ERR_INVALID, "invalid extension entry count");
        return REX_FALSE;
    }
    for (index = 0U; index < count; ++index) {
        rex_u64 key_len;
        rex_u64 value_len;
        rex_u8 kind;
        rex_view key;
        rex_view value;

        if (rex_uvarint_read(bytes.data, bytes.len, offset, &key_len, err) != REX_OK)
            return REX_FALSE;
        if (key_len > (rex_u64)(bytes.len - *offset)) {
            rex_error_set(err, REX_ERR_INVALID, "truncated extension key");
            return REX_FALSE;
        }
        key.data = bytes.data + *offset;
        key.len = (rex_size)key_len;
        *offset += key.len;
        if (!rex_wire_utf8_valid(key.data, key.len)) {
            rex_error_set(err, REX_ERR_INVALID, "invalid extension key UTF-8");
            return REX_FALSE;
        }
        if (*offset >= bytes.len) {
            rex_error_set(err, REX_ERR_INVALID, "truncated extension kind");
            return REX_FALSE;
        }
        kind = bytes.data[*offset];
        ++(*offset);
        if (rex_uvarint_read(bytes.data, bytes.len, offset, &value_len, err) != REX_OK)
            return REX_FALSE;
        if (value_len > (rex_u64)(bytes.len - *offset)) {
            rex_error_set(err, REX_ERR_INVALID, "truncated extension value");
            return REX_FALSE;
        }
        value.data = bytes.data + *offset;
        value.len = (rex_size)value_len;
        *offset += value.len;
        if (!rex_extension_value(kind, value, depth + 1, err))
            return REX_FALSE;
    }
    return REX_TRUE;
}

rex_result rex_wire_extensions_decode(
    rex_view bytes,
    rex_extensions *out,
    rex_arena *arena,
    rex_error *err
)
{
    rex_size offset = 0U;
    rex_u8 *copy;

    if (bytes.len == 0U) {
        rex_error_set(err, REX_ERR_INVALID, "empty extension map");
        return REX_ERR_INVALID;
    }
    if (!rex_extension_map(bytes, &offset, 0, err) || offset != bytes.len)
        return REX_ERR_INVALID;
    copy = (rex_u8 *)rex_arena_alloc(arena, bytes.len, 1U, err);
    if (copy == NULL)
        return REX_ERR_NOMEM;
    memcpy(copy, bytes.data, bytes.len);
    out->data = copy;
    out->len = bytes.len;
    return REX_OK;
}

rex_size rex_wire_extensions_size(const rex_extensions *value)
{
    if (value == NULL || value->len == 0U)
        return 1U;
    return value->len;
}

rex_result rex_wire_extensions_write(rex_buf *out, const rex_extensions *value, rex_error *err)
{
    static const rex_u8 empty_map[1] = { 0U };
    rex_view view;
    rex_size offset = 0U;

    if (value == NULL || value->len == 0U)
        return rex_buf_append(out, empty_map, 1U, err);
    view.data = value->data;
    view.len = value->len;
    if (!rex_extension_map(view, &offset, 0, err) || offset != value->len) {
        rex_error_set(err, REX_ERR_INVALID, "invalid extension payload");
        return REX_ERR_INVALID;
    }
    return rex_buf_append(out, value->data, value->len, err);
}

rex_size rex_wire_field_size(rex_u32 id, rex_size payload)
{
    return rex_uvarint_size(id) + rex_uvarint_size(payload) + payload;
}

rex_result rex_wire_field_header(
    rex_buf *out,
    rex_u32 id,
    rex_size payload_len,
    rex_error *err
)
{
    rex_result result = rex_uvarint_write(out, (rex_u64)id, err);
    if (result != REX_OK)
        return result;
    return rex_uvarint_write(out, (rex_u64)payload_len, err);
}

rex_result rex_wire_vec_begin(
    rex_view bytes,
    rex_size *count,
    rex_size *offset,
    rex_error *err
)
{
    rex_u64 raw;

    *offset = 0U;
    if (rex_uvarint_read(bytes.data, bytes.len, offset, &raw, err) != REX_OK)
        return REX_ERR_INVALID;
    if (raw > (rex_u64)(bytes.len - *offset)) {
        rex_error_set(err, REX_ERR_INVALID, "invalid array count");
        return REX_ERR_INVALID;
    }
    *count = (rex_size)raw;
    return REX_OK;
}

rex_result rex_wire_vec_next(
    rex_view bytes,
    rex_size *offset,
    rex_size *elem_len,
    rex_view *elem,
    rex_error *err
)
{
    rex_u64 raw;

    if (rex_uvarint_read(bytes.data, bytes.len, offset, &raw, err) != REX_OK)
        return REX_ERR_INVALID;
    if (raw > (rex_u64)(bytes.len - *offset)) {
        rex_error_set(err, REX_ERR_INVALID, "invalid array element length");
        return REX_ERR_INVALID;
    }
    elem->data = bytes.data + *offset;
    elem->len = (rex_size)raw;
    *offset += elem->len;
    *elem_len = elem->len;
    return REX_OK;
}
