#include "rex/rex_text.h"

#include <string.h>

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
