#include "../../core/text_codec_internal.h"
#include <stdlib.h>
#include <string.h>
#define INCL_DOS
#include <os2.h>
#include <types.h>
#define _ULS_CALLCONV_
#define CALLCONV _System
#include <uconv.h>

struct rex_text_codec {
    UconvObject handle;
    rex_bool encode;
    UniChar ucs[256];
    rex_size at, len;
    rex_bool invalid;
};

static int configure(UconvObject object)
{
    uconv_attribute_t attr;
    int rc;
    memset(&attr, 0, sizeof(attr));
    rc = UniQueryUconvObject(object, &attr, sizeof(attr), NULL, NULL, NULL);
    if (rc != ULS_SUCCESS)
        return rc;
    /* Stateful EBCDIC objects need a different finalization contract. Do not
       claim support for them merely because the system can create one. */
    if (attr.esid == ESID_mbcs_ebcdic)
        return UCONV_NOTIMPLEMENTED;
    attr.options = 0;
    attr.displaymask = DSPMASK_DATA;
    attr.converttype = CVTTYPE_CTRL7F;
    attr.state = 0;
    return UniSetUconvObject(object, &attr);
}
rex_result rex_text_codec_open(rex_text_codec **out, rex_str label, rex_bool encode, rex_error *err)
{
    char name[128];
    UniChar native_name[128];
    UconvObject handle = NULL;
    rex_size i;
    int rc;
    *out = NULL;
    if (rex_text_codec_name(label, name, sizeof(name)) != REX_OK)
        return REX_ERR_UNSUPPORTED;
    if (name[0] == '\0')
        return REX_OK;
    for (i = 0U; name[i] != '\0'; ++i)
        native_name[i] = (unsigned char)name[i];
    native_name[i] = 0U;
    rc = UniCreateUconvObject(native_name, &handle);
    if (rc == ULS_SUCCESS)
        rc = configure(handle);
    if (rc != ULS_SUCCESS) {
        rex_result result = rc == UCONV_EINVAL || rc == UCONV_NOTIMPLEMENTED ? REX_ERR_UNSUPPORTED
                            : rc == UCONV_ENOMEM                             ? REX_ERR_NOMEM
                                                                             : REX_ERR_IO;
        if (handle != NULL)
            UniFreeUconvObject(handle);
        rex_error_set(err, result, "cannot open system text converter");
        return result;
    }
    *out = (rex_text_codec *)calloc(1U, sizeof(**out));
    if (*out == NULL) {
        UniFreeUconvObject(handle);
        return REX_ERR_NOMEM;
    }
    (*out)->handle = handle;
    (*out)->encode = encode;
    return REX_OK;
}
void rex_text_codec_free(rex_text_codec *codec)
{
    if (codec != NULL) {
        UniFreeUconvObject(codec->handle);
        free(codec);
    }
}
rex_result rex_text_codec_reset(rex_text_codec *codec)
{
    if (codec == NULL)
        return REX_OK;
    if (configure(codec->handle) != ULS_SUCCESS)
        codec->invalid = REX_TRUE;
    else
        codec->invalid = REX_FALSE;
    codec->at = codec->len = 0U;
    return codec->invalid ? REX_ERR_IO : REX_OK;
}

static rex_text_status encode(
    rex_text_codec *codec,
    const rex_u8 *in,
    rex_size len,
    rex_size *used,
    rex_u8 *out,
    rex_size cap,
    rex_size *written,
    rex_bool final
)
{
    rex_text_status status = REX_TEXT_INPUT;
    void *destination = out;
    size_t room = cap, left, substitutions = 0U;
    UniChar *source;
    int rc;
    *used = *written = 0U;
    if (codec->at == codec->len) {
        codec->at = codec->len = 0U;
        while (*used < len && codec->len + 2U <= REX_ARRAY_SIZE(codec->ucs)) {
            rex_size count;
            rex_u32 cp;
            status = rex_text_utf8_next(in + *used, len - *used, &count, &cp, final);
            if (status != REX_TEXT_OUTPUT)
                break;
            *used += count;
            if (cp >= 0x10000U) {
                cp -= 0x10000U;
                codec->ucs[codec->len++] = (UniChar)(0xd800U | (cp >> 10U));
                codec->ucs[codec->len++] = (UniChar)(0xdc00U | (cp & 0x3ffU));
            } else
                codec->ucs[codec->len++] = (UniChar)cp;
        }
        if (status == REX_TEXT_INVALID)
            codec->invalid = REX_TRUE;
    }
    if (codec->at < codec->len) {
        source = codec->ucs + codec->at;
        left = codec->len - codec->at;
        rc = UniUconvFromUcs(codec->handle, &source, &left, &destination, &room, &substitutions);
        codec->at = codec->len - left;
        *written = cap - room;
        if (substitutions != 0U || (rc != ULS_SUCCESS && rc != UCONV_E2BIG))
            return REX_TEXT_INVALID;
        if (left != 0U)
            return REX_TEXT_OUTPUT;
    }
    if (codec->invalid)
        return REX_TEXT_INVALID;
    if (*used < len)
        return status == REX_TEXT_INPUT ? REX_TEXT_INPUT : REX_TEXT_OUTPUT;
    return final ? REX_TEXT_DONE : REX_TEXT_INPUT;
}

static rex_text_status decode(
    rex_text_codec *codec,
    const rex_u8 *in,
    rex_size len,
    rex_size *used,
    rex_u8 *out,
    rex_size cap,
    rex_size *written,
    rex_bool final
)
{
    rex_bool need_input = REX_FALSE;
    *used = *written = 0U;
    for (;;) {
        while (codec->at < codec->len) {
            rex_u32 cp = codec->ucs[codec->at];
            rex_size units = 1U, bytes;
            rex_u8 utf8[4];
            if (cp >= 0xd800U && cp <= 0xdbffU) {
                if (codec->at + 1U == codec->len)
                    break;
                if (codec->ucs[codec->at + 1U] < 0xdc00U || codec->ucs[codec->at + 1U] > 0xdfffU)
                    return REX_TEXT_INVALID;
                cp = 0x10000U + ((cp - 0xd800U) << 10U) + codec->ucs[codec->at + 1U] - 0xdc00U;
                units = 2U;
            } else if (cp >= 0xdc00U && cp <= 0xdfffU)
                return REX_TEXT_INVALID;
            bytes = rex_text_utf8_put(utf8, cp);
            if (bytes > cap - *written)
                return REX_TEXT_OUTPUT;
            memcpy(out + *written, utf8, bytes);
            *written += bytes;
            codec->at += units;
        }
        if (codec->invalid)
            return REX_TEXT_INVALID;
        if (need_input || *used == len) {
            if (final)
                return codec->at == codec->len ? REX_TEXT_DONE : REX_TEXT_INVALID;
            return REX_TEXT_INPUT;
        }
        {
            void *source = (void *)(in + *used);
            size_t left = len - *used, room, substitutions = 0U;
            UniChar *destination;
            int rc;
            codec->len -= codec->at;
            if (codec->len != 0U)
                codec->ucs[0] = codec->ucs[codec->at];
            codec->at = 0U;
            destination = codec->ucs + codec->len;
            room = REX_ARRAY_SIZE(codec->ucs) - codec->len;
            rc = UniUconvToUcs(codec->handle, &source, &left, &destination, &room, &substitutions);
            *used = len - left;
            codec->len = REX_ARRAY_SIZE(codec->ucs) - room;
            if (rc == UCONV_EINVAL) {
                if (final)
                    codec->invalid = REX_TRUE;
                else
                    need_input = REX_TRUE;
            } else if ((rc != ULS_SUCCESS && rc != UCONV_E2BIG) || substitutions != 0U)
                codec->invalid = REX_TRUE;
        }
    }
}
rex_text_status rex_text_codec_step(
    rex_text_codec *codec,
    const rex_u8 *in,
    rex_size len,
    rex_size *used,
    rex_u8 *out,
    rex_size cap,
    rex_size *written,
    rex_bool final
)
{
    /* The target ULS UTF-8 converter mishandles supplementary characters.
       Use the shared Unicode algorithms, never IBM-1208, as the UTF-8 bridge. */
    if (codec == NULL)
        return rex_text_utf8_copy(in, len, used, out, cap, written, final);
    return codec->encode ? encode(codec, in, len, used, out, cap, written, final)
                         : decode(codec, in, len, used, out, cap, written, final);
}
