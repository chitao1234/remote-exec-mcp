#ifndef REX_BUF_H
#define REX_BUF_H

#include "rex/rex_error.h"

typedef struct {
    rex_u8 *base;
    rex_u8 *data;
    rex_size len;
    rex_size cap;
} rex_buf;

void rex_buf_init(rex_buf *buf);
void rex_buf_free(rex_buf *buf);
rex_result rex_buf_reserve(rex_buf *buf, rex_size cap, rex_error *err);
rex_result rex_buf_append(rex_buf *buf, const void *data, rex_size len, rex_error *err);
rex_result rex_buf_append_u8(rex_buf *buf, rex_u8 value, rex_error *err);
void rex_buf_consume(rex_buf *buf, rex_size len);
void rex_buf_clear(rex_buf *buf);

rex_size rex_strlcpy(char *dst, const char *src, rex_size cap);

#if defined(REX_PORT_TEST)
void rex_buf_test_fail_alloc(int enabled);
#endif

rex_u16 rex_read_be16(const rex_u8 *p);
rex_u32 rex_read_be32(const rex_u8 *p);
rex_u64 rex_read_be64(const rex_u8 *p);
void rex_write_be16(rex_u8 *p, rex_u16 value);
void rex_write_be32(rex_u8 *p, rex_u32 value);
void rex_write_be64(rex_u8 *p, rex_u64 value);

#endif
