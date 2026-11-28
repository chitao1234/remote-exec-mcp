#include "rex/rex_encoding.h"

#include <stdio.h>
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
    UconvObject fallback_object;
    ULONG codepage;
    ULONG fallback_codepage;
    int identity;
    int fallback_utf8;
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

static void codepage_name(ULONG codepage, UniChar *name)
{
    char text[24];
    int length;
    int index;

    length = snprintf(
        text,
        sizeof(text),
        "IBM-%lu",
        (unsigned long)codepage
    );
    if (length < 0)
        length = 0;
    if (length >= (int)sizeof(text))
        length = (int)sizeof(text) - 1;
    for (index = 0; index < length; ++index)
        name[index] = (UniChar)(unsigned char)text[index];
    name[length] = 0U;
}

typedef enum {
    REX_CONVERT_OK = 0,
    REX_CONVERT_INCOMPLETE,
    REX_CONVERT_FAILED
} rex_convert_status;

static rex_convert_status convert_with_object(
    UconvObject object,
    const rex_u8 *data,
    rex_size len,
    rex_buf *out,
    rex_bool allow_partial,
    rex_size *consumed
)
{
    UniChar *ucs;
    UniChar *ucs_out;
    void *input;
    size_t capacity;
    size_t inbytes;
    size_t outchars;
    size_t substitutions = 0U;
    int rc;

    *consumed = 0U;
    capacity = len + 1U;
    ucs = (UniChar *)malloc(capacity * sizeof(UniChar));
    if (ucs == NULL)
        return REX_CONVERT_FAILED;
    input = (void *)data;
    inbytes = len;
    ucs_out = ucs;
    outchars = capacity;
    rc = UniUconvToUcs(
        object,
        &input,
        &inbytes,
        &ucs_out,
        &outchars,
        &substitutions
    );
    {
        size_t written = capacity - outchars;
        if (rc == ULS_SUCCESS && substitutions == 0U) {
            if (append_ucs(out, ucs, written) != REX_OK) {
                free(ucs);
                return REX_CONVERT_FAILED;
            }
            *consumed = len;
            free(ucs);
            return REX_CONVERT_OK;
        }
        if (rc == UCONV_EINVAL && allow_partial) {
            if (append_ucs(out, ucs, written) != REX_OK) {
                free(ucs);
                return REX_CONVERT_FAILED;
            }
            *consumed = (inbytes <= len) ? (len - inbytes) : 0U;
            free(ucs);
            return REX_CONVERT_INCOMPLETE;
        }
    }
    free(ucs);
    return REX_CONVERT_FAILED;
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

static void apply_strict_attributes(UconvObject object)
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

static UconvObject create_conversion_object(const UniChar *name)
{
    UconvObject object = NULL;

    if (UniCreateUconvObject((UniChar *)name, &object) != ULS_SUCCESS)
        return NULL;
    apply_strict_attributes(object);
    return object;
}

rex_result rex_encoding_create(rex_encoding **out, rex_error *err)
{
    rex_encoding *encoding;
    ULONG codepages[8];
    ULONG returned = (ULONG)sizeof(codepages);
    ULONG count;
    ULONG index;
    UniChar empty[1];
    UniChar name[24];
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
    count = (rc == NO_ERROR) ? (returned / (ULONG)sizeof(ULONG)) : 0UL;
    encoding->codepage = (count != 0UL) ? codepages[0] : 850UL;
    for (index = 1UL; index < count; ++index) {
        if (codepages[index] != 0UL
            && codepages[index] != encoding->codepage) {
            encoding->fallback_codepage = codepages[index];
            break;
        }
    }
    if (encoding->codepage == REX_CP_UTF8) {
        encoding->identity = 1;
        *out = encoding;
        return REX_OK;
    }
    empty[0] = 0U;
    encoding->object = create_conversion_object(empty);
    if (encoding->object == NULL) {
        encoding->utf8_fallback = 1;
        *out = encoding;
        return REX_OK;
    }
    if (encoding->fallback_codepage == REX_CP_UTF8) {
        encoding->fallback_utf8 = 1;
    } else if (encoding->fallback_codepage != 0UL) {
        codepage_name(encoding->fallback_codepage, name);
        encoding->fallback_object = create_conversion_object(name);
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
    if (encoding->fallback_object != NULL)
        (void)UniFreeUconvObject(encoding->fallback_object);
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
    rex_size consumed = 0U;

    if (used_fallback != NULL)
        *used_fallback = REX_FALSE;
    if (encoding == NULL || carry == NULL || out == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid encoding request");
        return REX_ERR_INVALID;
    }
    if (encoding->identity)
        return rex_buf_append(out, data, len, err);
    if (encoding->utf8_fallback)
        return fallback_utf8(encoding, bytes, len, carry, out, flush, used_fallback);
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

    if (encoding->object != NULL) {
        rex_convert_status status = convert_with_object(
            encoding->object,
            raw.data,
            raw.len,
            out,
            REX_TRUE,
            &consumed
        );
        if (status == REX_CONVERT_OK) {
            rex_buf_free(&raw);
            return REX_OK;
        }
        if (status == REX_CONVERT_INCOMPLETE) {
            if (flush) {
                result = append_utf8_codepoint(out, 0xFFFDU);
            } else if (consumed <= raw.len) {
                result = rex_buf_append(
                    carry,
                    raw.data + consumed,
                    raw.len - consumed,
                    err
                );
            } else {
                result = REX_OK;
            }
            rex_buf_free(&raw);
            return result;
        }
    }

    if (encoding->fallback_object != NULL) {
        rex_buf fallback_output;
        rex_convert_status status;
        rex_buf_init(&fallback_output);
        status = convert_with_object(
            encoding->fallback_object,
            raw.data,
            raw.len,
            &fallback_output,
            REX_FALSE,
            &consumed
        );
        if (status == REX_CONVERT_OK) {
            result = rex_buf_append(
                out,
                fallback_output.data,
                fallback_output.len,
                err
            );
            if (result == REX_OK && used_fallback != NULL)
                *used_fallback = REX_TRUE;
            rex_buf_free(&fallback_output);
            rex_buf_free(&raw);
            return result;
        }
        rex_buf_free(&fallback_output);
    }

    result = fallback_utf8(
        encoding,
        raw.data,
        raw.len,
        carry,
        out,
        flush,
        used_fallback
    );
    rex_buf_free(&raw);
    return result;
}
