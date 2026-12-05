#include "rex/rex_buf.h"

#include <stdlib.h>
#include <string.h>

#if defined(REX_PORT_TEST)
static int buf_test_fail_alloc;

void rex_buf_test_fail_alloc(int enabled)
{
    buf_test_fail_alloc = enabled;
}
#endif

static rex_size buf_offset(const rex_buf *buf)
{
    if (buf->base == NULL || buf->data == NULL)
        return 0U;
    return (rex_size)(buf->data - buf->base);
}

void rex_buf_init(rex_buf *buf)
{
    if (buf == NULL)
        return;
    buf->base = NULL;
    buf->data = NULL;
    buf->len = 0;
    buf->cap = 0;
}

void rex_buf_free(rex_buf *buf)
{
    if (buf == NULL)
        return;
    free(buf->base);
    buf->base = NULL;
    buf->data = NULL;
    buf->len = 0;
    buf->cap = 0;
}

rex_result rex_buf_reserve(rex_buf *buf, rex_size cap, rex_error *err)
{
    rex_size offset;
    rex_u8 *next;

    if (buf == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "buffer is null");
        return REX_ERR_INVALID;
    }
    offset = buf_offset(buf);
    if (offset != 0U && cap > buf->cap - offset) {
        if (buf->len != 0U)
            memmove(buf->base, buf->data, buf->len);
        buf->data = buf->base;
        offset = 0U;
    }
    if (cap <= buf->cap)
        return REX_OK;
#if defined(REX_PORT_TEST)
    if (buf_test_fail_alloc) {
        rex_error_set(err, REX_ERR_NOMEM, "buffer allocation failed");
        return REX_ERR_NOMEM;
    }
#endif
    next = (rex_u8 *)realloc(buf->base, cap);
    if (next == NULL) {
        rex_error_set(err, REX_ERR_NOMEM, "buffer allocation failed");
        return REX_ERR_NOMEM;
    }
    buf->base = next;
    buf->data = next;
    buf->cap = cap;
    return REX_OK;
}

rex_result rex_buf_append(rex_buf *buf, const void *data, rex_size len, rex_error *err)
{
    rex_result result;

    if (buf == NULL || (data == NULL && len != 0U)) {
        rex_error_set(err, REX_ERR_INVALID, "invalid buffer append");
        return REX_ERR_INVALID;
    }
    if (len == 0U)
        return REX_OK;
    if (buf->len > REX_SIZE_MAX - len) {
        rex_error_set(err, REX_ERR_NOMEM, "buffer length overflow");
        return REX_ERR_NOMEM;
    }
    result = rex_buf_reserve(buf, buf->len + len, err);
    if (result != REX_OK)
        return result;
    memcpy(buf->data + buf->len, data, len);
    buf->len += len;
    return REX_OK;
}

rex_result rex_buf_append_u8(rex_buf *buf, rex_u8 value, rex_error *err)
{
    return rex_buf_append(buf, &value, 1U, err);
}

void rex_buf_consume(rex_buf *buf, rex_size len)
{
    if (buf == NULL || len == 0U)
        return;
    if (len >= buf->len) {
        buf->data = buf->base;
        buf->len = 0;
        return;
    }
    buf->data += len;
    buf->len -= len;
}

void rex_buf_clear(rex_buf *buf)
{
    if (buf != NULL) {
        buf->data = buf->base;
        buf->len = 0;
    }
}

rex_size rex_strlcpy(char *dst, const char *src, rex_size cap)
{
    rex_size len;

    if (src == NULL)
        src = "";
    len = strlen(src);
    if (cap == 0U)
        return len;
    if (len >= cap)
        len = cap - 1U;
    if (len != 0U)
        memcpy(dst, src, len);
    dst[len] = '\0';
    return strlen(src);
}

rex_u16 rex_read_be16(const rex_u8 *p)
{
    return (rex_u16)(((rex_u16)p[0] << 8) | (rex_u16)p[1]);
}

rex_u32 rex_read_be32(const rex_u8 *p)
{
    return ((rex_u32)p[0] << 24) | ((rex_u32)p[1] << 16) | ((rex_u32)p[2] << 8) | (rex_u32)p[3];
}

rex_u64 rex_read_be64(const rex_u8 *p)
{
    return ((rex_u64)p[0] << 56) | ((rex_u64)p[1] << 48) | ((rex_u64)p[2] << 40)
           | ((rex_u64)p[3] << 32) | ((rex_u64)p[4] << 24) | ((rex_u64)p[5] << 16)
           | ((rex_u64)p[6] << 8) | (rex_u64)p[7];
}

void rex_write_be16(rex_u8 *p, rex_u16 value)
{
    p[0] = (rex_u8)(value >> 8);
    p[1] = (rex_u8)value;
}

void rex_write_be32(rex_u8 *p, rex_u32 value)
{
    p[0] = (rex_u8)(value >> 24);
    p[1] = (rex_u8)(value >> 16);
    p[2] = (rex_u8)(value >> 8);
    p[3] = (rex_u8)value;
}

void rex_write_be64(rex_u8 *p, rex_u64 value)
{
    p[0] = (rex_u8)(value >> 56);
    p[1] = (rex_u8)(value >> 48);
    p[2] = (rex_u8)(value >> 40);
    p[3] = (rex_u8)(value >> 32);
    p[4] = (rex_u8)(value >> 24);
    p[5] = (rex_u8)(value >> 16);
    p[6] = (rex_u8)(value >> 8);
    p[7] = (rex_u8)value;
}
