#ifndef REX_WIRE_H
#define REX_WIRE_H

#include "rex/rex_types.h"
#include "rex/rex_error.h"
#include "rex/rex_buf.h"

typedef struct {
    const rex_u8 *data;
    rex_size len;
} rex_view;

typedef struct {
    char *data;
    rex_size len;
} rex_str;

typedef struct {
    rex_u8 *data;
    rex_size len;
} rex_blob;

typedef struct {
    void *items;
    rex_size count;
} rex_vec;

/* Opaque but validated extension-map payload. Empty means the canonical
   zero-entry map. */
typedef struct {
    rex_u8 *data;
    rex_size len;
} rex_extensions;

typedef struct rex_arena_block rex_arena_block;

typedef struct {
    rex_arena_block *head;
} rex_arena;

void rex_arena_init(rex_arena *arena);
void rex_arena_reset(rex_arena *arena);
void *rex_arena_alloc(rex_arena *arena, rex_size size, rex_size align, rex_error *err);

typedef struct {
    const rex_u8 *data;
    rex_size len;
    rex_size offset;
} rex_tlv_reader;

typedef struct {
    rex_u32 id;
    const rex_u8 *payload;
    rex_size len;
} rex_tlv_field;

typedef enum {
    REX_TLV_INVALID = -1,
    REX_TLV_END = 0,
    REX_TLV_FIELD = 1
} rex_tlv_result;

void rex_tlv_reader_init(rex_tlv_reader *reader, rex_view bytes);
rex_tlv_result rex_tlv_next(rex_tlv_reader *reader, rex_tlv_field *field, rex_error *err);

rex_size rex_uvarint_size(rex_u64 value);
rex_result rex_uvarint_write(rex_buf *out, rex_u64 value, rex_error *err);

typedef enum {
    REX_UVARINT_OK = 0,
    REX_UVARINT_NEED_MORE,
    REX_UVARINT_INVALID
} rex_uvarint_status;

rex_uvarint_status rex_uvarint_read_incremental(
    const rex_u8 *data,
    rex_size len,
    rex_size *offset,
    rex_u64 *out,
    rex_error *err
);
rex_result rex_uvarint_read(
    const rex_u8 *data,
    rex_size len,
    rex_size *offset,
    rex_u64 *out,
    rex_error *err
);
rex_result rex_uvarint_decode(rex_view bytes, rex_u64 *out, rex_error *err);
rex_u64 rex_zigzag_encode(rex_i64 value);
rex_i64 rex_zigzag_decode(rex_u64 value);

rex_result rex_wire_u8_decode(rex_view bytes, rex_u8 *out, rex_error *err);
rex_result rex_wire_u16_decode(rex_view bytes, rex_u16 *out, rex_error *err);
rex_result rex_wire_u32_decode(rex_view bytes, rex_u32 *out, rex_error *err);
rex_result rex_wire_u64_decode(rex_view bytes, rex_u64 *out, rex_error *err);
rex_result rex_wire_i32_decode(rex_view bytes, rex_i32 *out, rex_error *err);
rex_result rex_wire_i64_decode(rex_view bytes, rex_i64 *out, rex_error *err);
rex_result rex_wire_bool_decode(rex_view bytes, rex_bool *out, rex_error *err);
rex_result rex_wire_f64_decode(rex_view bytes, double *out, rex_error *err);
rex_result rex_wire_f64_write(rex_buf *out, double value, rex_error *err);

rex_result rex_wire_string_decode(rex_view bytes, rex_str *out, rex_arena *arena, rex_error *err);
rex_result rex_wire_blob_decode(rex_view bytes, rex_blob *out, rex_arena *arena, rex_error *err);
rex_result rex_wire_bytes_decode(rex_view bytes, rex_u8 *out, rex_size size, rex_error *err);
rex_result rex_wire_extensions_decode(
    rex_view bytes,
    rex_extensions *out,
    rex_arena *arena,
    rex_error *err
);
rex_size rex_wire_extensions_size(const rex_extensions *value);
rex_result rex_wire_extensions_write(rex_buf *out, const rex_extensions *value, rex_error *err);

rex_bool rex_wire_utf8_valid(const rex_u8 *data, rex_size len);
rex_size rex_wire_field_size(rex_u32 id, rex_size payload);
rex_result rex_wire_field_header(
    rex_buf *out,
    rex_u32 id,
    rex_size payload_len,
    rex_error *err
);

rex_result rex_wire_vec_begin(
    rex_view bytes,
    rex_size *count,
    rex_size *offset,
    rex_error *err
);
rex_result rex_wire_vec_next(
    rex_view bytes,
    rex_size *offset,
    rex_size *elem_len,
    rex_view *elem,
    rex_error *err
);

#define REX_PRESENCE_REQUIRED  0
#define REX_PRESENCE_OPTIONAL  1
#define REX_PRESENCE_DEFAULTED 2

#endif
