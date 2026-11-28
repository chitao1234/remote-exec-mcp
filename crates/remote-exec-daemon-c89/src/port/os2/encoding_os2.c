#include "rex/rex_encoding.h"

#include <stdlib.h>
#include <string.h>

#define INCL_DOS
#define INCL_DOSERRORS
#include <os2.h>
#include <types.h>
#define _ULS_CALLCONV_
#define CALLCONV _System
#include <uconv.h>

#define REX_CP_UTF8 1208UL

struct rex_encoding {
    UconvObject object;
    ULONG codepage;
    int identity;
    int utf8_fallback;
};

static rex_bool all_ascii(const rex_u8 *data, rex_size len)
{
    rex_size index;

    for (index = 0U; index < len; ++index) {
        if (data[index] >= 0x80U)
            return REX_FALSE;
    }
    return REX_TRUE;
}

static rex_result append_utf8_codepoint(rex_buf *out, rex_u32 value)
{
    rex_u8 bytes[4];
    rex_size length;

    if (value <= 0x7FU) {
        bytes[0] = (rex_u8)value;
        length = 1U;
    } else if (value <= 0x7FFU) {
        bytes[0] = (rex_u8)(0xC0U | (value >> 6U));
        bytes[1] = (rex_u8)(0x80U | (value & 0x3FU));
        length = 2U;
    } else if (value <= 0xFFFFU) {
        bytes[0] = (rex_u8)(0xE0U | (value >> 12U));
        bytes[1] = (rex_u8)(0x80U | ((value >> 6U) & 0x3FU));
        bytes[2] = (rex_u8)(0x80U | (value & 0x3FU));
        length = 3U;
    } else if (value <= 0x10FFFFU) {
        bytes[0] = (rex_u8)(0xF0U | (value >> 18U));
        bytes[1] = (rex_u8)(0x80U | ((value >> 12U) & 0x3FU));
        bytes[2] = (rex_u8)(0x80U | ((value >> 6U) & 0x3FU));
        bytes[3] = (rex_u8)(0x80U | (value & 0x3FU));
        length = 4U;
    } else {
        bytes[0] = 0xEFU;
        bytes[1] = 0xBFU;
        bytes[2] = 0xBDU;
        length = 3U;
    }
    return rex_buf_append(out, bytes, length, NULL);
}

static rex_result append_ucs(rex_buf *out, const UniChar *text, size_t count)
{
    size_t index;

    for (index = 0U; index < count; ++index) {
        rex_u32 value = (rex_u32)text[index];
        if (value >= 0xD800U && value <= 0xDBFFU) {
            if (index + 1U < count
                && text[index + 1U] >= 0xDC00U
                && text[index + 1U] <= 0xDFFFU) {
                value = 0x10000U
                    + (((value - 0xD800U) << 10U)
                       | ((rex_u32)text[index + 1U] - 0xDC00U));
                ++index;
            } else {
                value = 0xFFFDU;
            }
        } else if (value >= 0xDC00U && value <= 0xDFFFU) {
            value = 0xFFFDU;
        }
        if (append_utf8_codepoint(out, value) != REX_OK)
            return REX_ERR_NOMEM;
    }
    return REX_OK;
}

static rex_result sanitize_utf8(
    const rex_u8 *data,
    rex_size len,
    rex_buf *carry,
    rex_buf *out,
    rex_bool flush
)
{
    rex_size offset = 0U;

    while (offset < len) {
        rex_u8 first = data[offset];
        rex_size length = 0U;
        rex_size index;
        rex_bool valid = REX_TRUE;

        if (first < 0x80U) {
            if (rex_buf_append_u8(out, first, NULL) != REX_OK)
                return REX_ERR_NOMEM;
            ++offset;
            continue;
        }
        if (first >= 0xC2U && first <= 0xDFU)
            length = 2U;
        else if (first >= 0xE0U && first <= 0xEFU)
            length = 3U;
        else if (first >= 0xF0U && first <= 0xF4U)
            length = 4U;
        else {
            if (append_utf8_codepoint(out, 0xFFFDU) != REX_OK)
                return REX_ERR_NOMEM;
            ++offset;
            continue;
        }
        if (len - offset < length) {
            if (!flush) {
                if (rex_buf_append(carry, data + offset, len - offset, NULL) != REX_OK)
                    return REX_ERR_NOMEM;
                return REX_OK;
            }
            if (append_utf8_codepoint(out, 0xFFFDU) != REX_OK)
                return REX_ERR_NOMEM;
            return REX_OK;
        }
        for (index = 1U; index < length; ++index) {
            if ((data[offset + index] & 0xC0U) != 0x80U)
                valid = REX_FALSE;
        }
        if (length == 3U) {
            if (first == 0xE0U && data[offset + 1U] < 0xA0U)
                valid = REX_FALSE;
            if (first == 0xEDU && data[offset + 1U] >= 0xA0U)
                valid = REX_FALSE;
        } else if (length == 4U) {
            if (first == 0xF0U && data[offset + 1U] < 0x90U)
                valid = REX_FALSE;
            if (first == 0xF4U && data[offset + 1U] > 0x8FU)
                valid = REX_FALSE;
        }
        if (!valid) {
            if (append_utf8_codepoint(out, 0xFFFDU) != REX_OK)
                return REX_ERR_NOMEM;
            ++offset;
            continue;
        }
        if (rex_buf_append(out, data + offset, length, NULL) != REX_OK)
            return REX_ERR_NOMEM;
        offset += length;
    }
    return REX_OK;
}

static rex_result fallback_utf8(
    rex_encoding *encoding,
    const rex_u8 *data,
    rex_size len,
    rex_buf *carry,
    rex_buf *out,
    rex_bool flush,
    rex_bool *used_fallback
)
{
    rex_buf raw;
    rex_result result;

    encoding->utf8_fallback = 1;
    if (used_fallback != NULL)
        *used_fallback = REX_TRUE;
    rex_buf_init(&raw);
    result = rex_buf_append(&raw, carry->data, carry->len, NULL);
    rex_buf_clear(carry);
    if (result == REX_OK)
        result = rex_buf_append(&raw, data, len, NULL);
    if (result == REX_OK)
        result = sanitize_utf8(raw.data, raw.len, carry, out, flush);
    rex_buf_free(&raw);
    return result;
}

rex_result rex_encoding_create(rex_encoding **out, rex_error *err)
{
    rex_encoding *encoding;
    ULONG codepages[4];
    ULONG returned = (ULONG)sizeof(codepages);
    UniChar empty[1];
    UconvObject object = NULL;
    APIRET rc;

    if (out == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid encoding output");
        return REX_ERR_INVALID;
    }
    encoding = (rex_encoding *)calloc(1U, sizeof(*encoding));
    if (encoding == NULL) {
        rex_error_set(err, REX_ERR_NOMEM, "encoding allocation failed");
        return REX_ERR_NOMEM;
    }
    memset(codepages, 0, sizeof(codepages));
    rc = DosQueryCp((ULONG)sizeof(codepages), codepages, &returned);
    encoding->codepage = (rc == NO_ERROR && returned >= sizeof(ULONG))
        ? codepages[0]
        : 850UL;
    if (encoding->codepage == REX_CP_UTF8) {
        encoding->identity = 1;
        *out = encoding;
        return REX_OK;
    }
    empty[0] = 0U;
    if (UniCreateUconvObject(empty, &object) != ULS_SUCCESS) {
        encoding->utf8_fallback = 1;
        rex_error_set(err, REX_ERR_UNSUPPORTED, "codepage conversion unavailable");
        *out = encoding;
        return REX_OK;
    }
    encoding->object = object;
    {
        uconv_attribute_t attributes;
        char first[256];
        char other[256];
        udcrange_t ranges[32];
        memset(&attributes, 0, sizeof(attributes));
        memset(first, 0, sizeof(first));
        memset(other, 0, sizeof(other));
        memset(ranges, 0, sizeof(ranges));
        if (UniQueryUconvObject(
                object,
                &attributes,
                (size_t)sizeof(attributes),
                first,
                other,
                ranges
            )
            == ULS_SUCCESS) {
            attributes.version = 0U;
            attributes.options = 0;
            (void)UniSetUconvObject(object, &attributes);
        }
    }
    *out = encoding;
    return REX_OK;
}

void rex_encoding_destroy(rex_encoding *encoding)
{
    if (encoding == NULL)
        return;
    if (encoding->object != NULL)
        (void)UniFreeUconvObject(encoding->object);
    free(encoding);
}

rex_bool rex_encoding_is_identity(const rex_encoding *encoding)
{
    return (encoding != NULL && encoding->identity) ? REX_TRUE : REX_FALSE;
}

rex_result rex_encoding_output(
    rex_encoding *encoding,
    const void *data,
    rex_size len,
    rex_buf *carry,
    rex_buf *out,
    rex_bool flush,
    rex_bool *used_fallback,
    rex_error *err
)
{
    const rex_u8 *bytes = (const rex_u8 *)data;
    rex_buf raw;
    rex_result result;
    UniChar *ucs;
    UniChar *ucs_out;
    void *input;
    size_t capacity;
    size_t inbytes;
    size_t outchars;
    size_t substitutions = 0U;
    int rc;

    if (used_fallback != NULL)
        *used_fallback = REX_FALSE;
    if (encoding == NULL || carry == NULL || out == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid encoding request");
        return REX_ERR_INVALID;
    }
    if (encoding->identity || encoding->utf8_fallback) {
        if (encoding->identity) {
            return rex_buf_append(out, data, len, err);
        }
        return fallback_utf8(encoding, bytes, len, carry, out, flush, used_fallback);
    }
    if (carry->len == 0U && all_ascii(bytes, len))
        return rex_buf_append(out, data, len, err);

    rex_buf_init(&raw);
    result = rex_buf_append(&raw, carry->data, carry->len, err);
    rex_buf_clear(carry);
    if (result == REX_OK)
        result = rex_buf_append(&raw, data, len, err);
    if (result != REX_OK) {
        rex_buf_free(&raw);
        return result;
    }
    if (raw.len == 0U) {
        rex_buf_free(&raw);
        return REX_OK;
    }
    capacity = raw.len + 1U;
    ucs = (UniChar *)malloc(capacity * sizeof(UniChar));
    if (ucs == NULL) {
        rex_buf_free(&raw);
        rex_error_set(err, REX_ERR_NOMEM, "encoding buffer allocation failed");
        return REX_ERR_NOMEM;
    }
    input = raw.data;
    inbytes = raw.len;
    ucs_out = ucs;
    outchars = capacity;
    rc = UniUconvToUcs(
        encoding->object,
        &input,
        &inbytes,
        &ucs_out,
        &outchars,
        &substitutions
    );
    {
        size_t written = capacity - outchars;
        if (rc == ULS_SUCCESS && substitutions == 0U) {
            result = append_ucs(out, ucs, written);
        } else if (rc == ULS_SUCCESS) {
            result = fallback_utf8(
                encoding,
                raw.data,
                raw.len,
                carry,
                out,
                flush,
                used_fallback
            );
        } else if (rc == UCONV_EINVAL) {
            size_t remaining = inbytes;
            size_t consumed;
            if (remaining > raw.len)
                remaining = raw.len;
            consumed = raw.len - remaining;
            result = append_ucs(out, ucs, written);
            if (result == REX_OK) {
                if (flush) {
                    result = append_utf8_codepoint(out, 0xFFFDU);
                } else {
                    result = rex_buf_append(
                        carry,
                        raw.data + consumed,
                        remaining,
                        err
                    );
                }
            }
        } else {
            result = fallback_utf8(
                encoding,
                raw.data,
                raw.len,
                carry,
                out,
                flush,
                used_fallback
            );
        }
    }
    free(ucs);
    rex_buf_free(&raw);
    return result;
}
