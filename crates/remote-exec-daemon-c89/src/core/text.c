#include "rex/rex_text.h"

#include <limits.h>
#include <string.h>

static rex_bool text_has_room(rex_text *text, rex_size length)
{
    if (text == NULL || text->failed || text->data == NULL)
        return REX_FALSE;
    if (text->length >= text->capacity || length > text->capacity - text->length - 1U) {
        text->failed = REX_TRUE;
        return REX_FALSE;
    }
    return REX_TRUE;
}

static rex_bool text_append_unsigned(
    rex_text *text,
    unsigned long value,
    unsigned base,
    rex_size width,
    int negative,
    rex_bool uppercase
)
{
    static const char lower_digits[] = "0123456789abcdef";
    static const char upper_digits[] = "0123456789ABCDEF";
    const char *digits = uppercase ? upper_digits : lower_digits;
    char reversed[sizeof(unsigned long) * CHAR_BIT];
    rex_size count = 0U;
    rex_size total;
    rex_size index;

    do {
        reversed[count++] = digits[value % base];
        value /= base;
    } while (value != 0UL);
    if (width < count)
        width = count;
    if (width > REX_SIZE_MAX - (negative ? 1U : 0U)) {
        if (text != NULL)
            text->failed = REX_TRUE;
        return REX_FALSE;
    }
    total = width + (negative ? 1U : 0U);
    if (!text_has_room(text, total))
        return REX_FALSE;
    if (negative)
        text->data[text->length++] = '-';
    for (index = count; index < width; ++index)
        text->data[text->length++] = '0';
    while (count != 0U)
        text->data[text->length++] = reversed[--count];
    text->data[text->length] = '\0';
    return REX_TRUE;
}

void rex_text_init(rex_text *text, char *data, rex_size capacity)
{
    if (text == NULL)
        return;
    text->data = data;
    text->capacity = capacity;
    text->length = 0U;
    text->failed = (data == NULL || capacity == 0U) ? REX_TRUE : REX_FALSE;
    if (!text->failed)
        data[0] = '\0';
}

rex_bool rex_text_append_n(rex_text *text, const char *value, rex_size length)
{
    if (text == NULL || text->failed)
        return REX_FALSE;
    if (value == NULL && length != 0U) {
        text->failed = REX_TRUE;
        return REX_FALSE;
    }
    if (text->length >= text->capacity) {
        text->failed = REX_TRUE;
        return REX_FALSE;
    }
    if (length != 0U && memchr(value, '\0', length) != NULL) {
        text->failed = REX_TRUE;
        return REX_FALSE;
    }
    if (length > text->capacity - text->length - 1U) {
        text->failed = REX_TRUE;
        return REX_FALSE;
    }
    if (length != 0U)
        memmove(text->data + text->length, value, length);
    text->length += length;
    text->data[text->length] = '\0';
    return REX_TRUE;
}

rex_bool rex_text_append(rex_text *text, const char *value)
{
    if (value == NULL) {
        if (text != NULL)
            text->failed = REX_TRUE;
        return REX_FALSE;
    }
    return rex_text_append_n(text, value, strlen(value));
}

rex_bool rex_text_append_char(rex_text *text, char value)
{
    return rex_text_append_n(text, &value, 1U);
}

rex_bool rex_text_append_ulong(rex_text *text, unsigned long value)
{
    return text_append_unsigned(text, value, 10U, 0U, 0, REX_FALSE);
}

rex_bool rex_text_append_long(rex_text *text, long value)
{
    int negative = (value < 0L);
    unsigned long magnitude = negative ? 0UL - (unsigned long)value : (unsigned long)value;

    return text_append_unsigned(text, magnitude, 10U, 0U, negative, REX_FALSE);
}

rex_bool rex_text_append_ulong_padded(rex_text *text, unsigned long value, rex_size width)
{
    return text_append_unsigned(text, value, 10U, width, 0, REX_FALSE);
}

rex_bool
rex_text_append_hex_ulong(rex_text *text, unsigned long value, rex_size width, rex_bool uppercase)
{
    return text_append_unsigned(text, value, 16U, width, 0, uppercase);
}
