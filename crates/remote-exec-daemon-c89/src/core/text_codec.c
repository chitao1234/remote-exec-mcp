#include "text_codec_internal.h"
#include "rex/rex_utf8.h"
#include <string.h>

rex_result rex_text_codec_name(rex_str label, char *out, rex_size capacity)
{
    static const struct {
        const char *alias, *posix, *os2;
    } aliases[] = {
        {"ibm-1208", "", ""},
        {"cp1208", "", ""},
        {"utf-8", "", ""},
        {"utf8", "", ""},
        {"ascii", "", ""},
        {"us-ascii", "", ""},
        {"utf-16", "UTF-16LE", "IBM-1200@endian=little"},
        {"utf-16le", "UTF-16LE", "IBM-1200@endian=little"},
        {"utf16le", "UTF-16LE", "IBM-1200@endian=little"},
        {"utf-16be", "UTF-16BE", "IBM-1200@endian=big"},
        {"utf16be", "UTF-16BE", "IBM-1200@endian=big"},
        {"gb2312", "GB2312", "IBM-1381"},
        {"gbk", "GBK", "IBM-1381"},
        {"gb18030", "GB18030", "IBM-1381"},
        {"shift_jis", "SHIFT_JIS", "IBM-943"},
        {"shift-jis", "SHIFT_JIS", "IBM-943"},
        {"sjis", "SHIFT_JIS", "IBM-943"},
        {"cp932", "CP932", "IBM-943"},
        {"big5", "BIG5", "IBM-950"},
        {"big5-hkscs", "BIG5-HKSCS", "IBM-950"},
        {"euc-kr", "EUC-KR", "IBM-970"},
        {"euc_kr", "EUC-KR", "IBM-970"},
        {"cp949", "CP949", "IBM-949"},
        {"uhc", "CP949", "IBM-949"},
        {"euc-jp", "EUC-JP", "IBM-954"},
        {"euc_jp", "EUC-JP", "IBM-954"}
    };
    char normalized[128];
    rex_size start = 0U, end = label.len, n, i;
    const char *name = normalized;
    if (label.data == NULL)
        return REX_ERR_UNSUPPORTED;
    while (start < end && (unsigned char)label.data[start] <= 0x20U)
        ++start;
    while (end > start && (unsigned char)label.data[end - 1U] <= 0x20U)
        --end;
    n = end - start;
    if (n == 0U || n >= sizeof(normalized))
        return REX_ERR_UNSUPPORTED;
    for (i = 0U; i < n; ++i) {
        unsigned char c = (unsigned char)label.data[start + i];
        if (c >= 'A' && c <= 'Z')
            c = (unsigned char)(c - 'A' + 'a');
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.'))
            return REX_ERR_UNSUPPORTED;
        normalized[i] = (char)c;
    }
    normalized[n] = '\0';
    for (i = 0U; i < REX_ARRAY_SIZE(aliases); ++i) {
        if (strcmp(normalized, aliases[i].alias) == 0) {
#if defined(REX_PLATFORM_OS2)
            name = aliases[i].os2;
#else
            name = aliases[i].posix;
#endif
            break;
        }
    }
#if defined(REX_PLATFORM_OS2)
    if (name == normalized && strncmp(normalized, "windows-", 8U) == 0) {
        if (strlen(normalized + 8U) + 5U > capacity)
            return REX_ERR_UNSUPPORTED;
        strcpy(out, "IBM-");
        strcpy(out + 4U, normalized + 8U);
        return REX_OK;
    }
    if (name == normalized && strncmp(normalized, "cp", 2U) == 0 && normalized[2] >= '0'
        && normalized[2] <= '9') {
        if (strlen(normalized + 2U) + 5U > capacity)
            return REX_ERR_UNSUPPORTED;
        strcpy(out, "IBM-");
        strcpy(out + 4U, normalized + 2U);
        return REX_OK;
    }
#endif
    if (strlen(name) >= capacity)
        return REX_ERR_UNSUPPORTED;
    strcpy(out, name);
    return REX_OK;
}

rex_text_status rex_text_utf8_next(
    const rex_u8 *input,
    rex_size len,
    rex_size *used,
    rex_u32 *value,
    rex_bool final
)
{
    rex_size size, i;
    *used = 0U;
    if (len == 0U)
        return final ? REX_TEXT_DONE : REX_TEXT_INPUT;
    size = rex_utf8_sequence_length(input[0]);
    if (size == 0U)
        return REX_TEXT_INVALID;
    for (i = 1U; i < size && i < len; ++i)
        if (!rex_utf8_sequence_byte(input[0], i, input[i]))
            return REX_TEXT_INVALID;
    if (len < size)
        return final ? REX_TEXT_INVALID : REX_TEXT_INPUT;
    *value = size == 1U ? input[0] : input[0] & (0x7fU >> size);
    for (i = 1U; i < size; ++i)
        *value = (*value << 6U) | (input[i] & 0x3fU);
    *used = size;
    return REX_TEXT_OUTPUT;
}

rex_size rex_text_utf8_put(rex_u8 *out, rex_u32 cp)
{
    if (cp < 0x80U) {
        out[0] = (rex_u8)cp;
        return 1U;
    }
    if (cp < 0x800U) {
        out[0] = (rex_u8)(0xc0U | (cp >> 6U));
        out[1] = (rex_u8)(0x80U | (cp & 63U));
        return 2U;
    }
    if (cp < 0x10000U) {
        out[0] = (rex_u8)(0xe0U | (cp >> 12U));
        out[1] = (rex_u8)(0x80U | ((cp >> 6U) & 63U));
        out[2] = (rex_u8)(0x80U | (cp & 63U));
        return 3U;
    }
    out[0] = (rex_u8)(0xf0U | (cp >> 18U));
    out[1] = (rex_u8)(0x80U | ((cp >> 12U) & 63U));
    out[2] = (rex_u8)(0x80U | ((cp >> 6U) & 63U));
    out[3] = (rex_u8)(0x80U | (cp & 63U));
    return 4U;
}

rex_text_status rex_text_utf8_copy(
    const rex_u8 *in,
    rex_size len,
    rex_size *used,
    rex_u8 *out,
    rex_size cap,
    rex_size *written,
    rex_bool final
)
{
    *used = *written = 0U;
    while (*used < len) {
        rex_size size;
        rex_u32 cp;
        rex_text_status status = rex_text_utf8_next(in + *used, len - *used, &size, &cp, final);
        if (status != REX_TEXT_OUTPUT)
            return status;
        if (size > cap - *written)
            return REX_TEXT_OUTPUT;
        memcpy(out + *written, in + *used, size);
        *used += size;
        *written += size;
    }
    return final ? REX_TEXT_DONE : REX_TEXT_INPUT;
}
