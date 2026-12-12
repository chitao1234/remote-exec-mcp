#include "../../core/text_codec_internal.h"
#include <errno.h>
#include <iconv.h>
#include <stdlib.h>

struct rex_text_codec {
    iconv_t handle;
};

rex_result rex_text_codec_open(rex_text_codec **out, rex_str label, rex_bool encode, rex_error *err)
{
    char name[128];
    iconv_t handle;
    *out = NULL;
    if (rex_text_codec_name(label, name, sizeof(name)) != REX_OK)
        return REX_ERR_UNSUPPORTED;
    if (name[0] == '\0')
        return REX_OK;
    handle = iconv_open(encode ? name : "UTF-8", encode ? "UTF-8" : name);
    if (handle == (iconv_t)-1) {
        rex_result result = errno == EINVAL   ? REX_ERR_UNSUPPORTED
                            : errno == ENOMEM ? REX_ERR_NOMEM
                                              : REX_ERR_IO;
        rex_error_set(err, result, "cannot open system text converter");
        return result;
    }
    *out = (rex_text_codec *)malloc(sizeof(**out));
    if (*out == NULL) {
        iconv_close(handle);
        rex_error_set(err, REX_ERR_NOMEM, "text codec allocation failed");
        return REX_ERR_NOMEM;
    }
    (*out)->handle = handle;
    return REX_OK;
}
void rex_text_codec_free(rex_text_codec *codec)
{
    if (codec != NULL) {
        iconv_close(codec->handle);
        free(codec);
    }
}
rex_result rex_text_codec_reset(rex_text_codec *codec)
{
    return codec == NULL || iconv(codec->handle, NULL, NULL, NULL, NULL) != (size_t)-1 ? REX_OK
                                                                                       : REX_ERR_IO;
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
    char empty = 0;
    char *source = in != NULL ? (char *)in : &empty, *destination = (char *)out;
    size_t left = len, room = cap, result;
    int saved;
    if (codec == NULL)
        return rex_text_utf8_copy(in, len, used, out, cap, written, final);
    result = iconv(codec->handle, &source, &left, &destination, &room);
    saved = errno;
    *used = len - left;
    *written = cap - room;
    if (result == (size_t)-1) {
        if (saved == E2BIG)
            return REX_TEXT_OUTPUT;
        if (saved == EINVAL && !final)
            return REX_TEXT_INPUT;
        return REX_TEXT_INVALID;
    }
    if (result != 0U) {
        /* The system reported a lossy conversion but does not locate it. */
        *written = 0U;
        return REX_TEXT_INVALID;
    }
    if (!final)
        return REX_TEXT_INPUT;
    result = iconv(codec->handle, NULL, NULL, &destination, &room);
    *written = cap - room;
    if (result == (size_t)-1)
        return errno == E2BIG ? REX_TEXT_OUTPUT : REX_TEXT_INVALID;
    return result == 0U ? REX_TEXT_DONE : REX_TEXT_INVALID;
}
