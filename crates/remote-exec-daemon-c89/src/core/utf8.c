#include "rex/rex_utf8.h"

rex_bool rex_utf8_valid(const rex_u8 *data, rex_size len)
{
    rex_size index = 0U;

    if (data == NULL && len != 0U)
        return REX_FALSE;
    while (index < len) {
        rex_u8 first = data[index];
        rex_u32 code;
        rex_u32 minimum;
        rex_size need;
        rex_size offset;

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
        for (offset = 0U; offset < need; ++offset) {
            rex_u8 next = data[index + offset];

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
