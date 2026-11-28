#include "sup_core.h"

#include <string.h>

#define SUP_GUARD_PAGE 0x80000001UL

int sup_build_args(char *out, size_t capacity, int argc, char **argv)
{
    size_t used = 0U;
    int index;

    if (out == NULL || capacity < 2U || argc < 1 || argv == NULL)
        return 0;
    for (index = 0; index < argc; ++index) {
        size_t length = strlen(argv[index]);
        size_t separator = (index > 1) ? 1U : 0U;

        if (used + separator + length + 2U > capacity)
            return 0;
        if (separator != 0U)
            out[used++] = ' ';
        memcpy(out + used, argv[index], length);
        used += length;
        if (index == 0)
            out[used++] = '\0';
    }
    out[used++] = '\0';
    return 1;
}

void sup_hex_text(char *out, unsigned long value, int digits)
{
    int index;

    if (out == NULL)
        return;
    if (digits > 8)
        digits = 8;
    if (digits < 0)
        digits = 0;
    for (index = 0; index < digits; ++index) {
        unsigned long nibble =
            (value >> ((digits - 1 - index) * 4)) & 0xFU;
        out[index] = (char)((nibble < 10U) ? ('0' + nibble)
                                           : ('A' + nibble - 10U));
    }
    out[digits] = '\0';
}

int sup_join_path(char *out, size_t capacity, const char *dir, const char *name)
{
    size_t dir_length;
    size_t name_length;
    size_t separator;

    if (out == NULL || dir == NULL || name == NULL || capacity == 0U)
        return 0;
    dir_length = strlen(dir);
    name_length = strlen(name);
    separator = (dir_length != 0U && dir[dir_length - 1U] != '\\'
                 && dir[dir_length - 1U] != '/')
        ? 1U
        : 0U;
    if (dir_length + separator + name_length + 1U > capacity)
        return 0;
    memcpy(out, dir, dir_length);
    if (separator != 0U)
        out[dir_length] = '\\';
    memcpy(out + dir_length + separator, name, name_length);
    out[dir_length + separator + name_length] = '\0';
    return 1;
}

int sup_is_guard_page(unsigned long exception_number)
{
    return exception_number == SUP_GUARD_PAGE;
}

int sup_stack_range(
    unsigned long low,
    unsigned long high,
    unsigned long limit,
    unsigned long *start,
    unsigned long *end
)
{
    unsigned long size;

    if (start == NULL || end == NULL || high <= low)
        return 0;
    size = high - low;
    if (size == 0UL || size > limit)
        return 0;
    *start = low;
    *end = high;
    return 1;
}
