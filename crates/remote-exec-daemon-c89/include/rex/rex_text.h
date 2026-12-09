#ifndef REX_TEXT_H
#define REX_TEXT_H

#include "rex/rex_types.h"

/* Fixed-capacity NUL-terminated text builder. Appends either fit completely
   or fail without changing the current text. No allocation is performed. */
typedef struct {
    char *data;
    rex_size capacity;
    rex_size length;
    rex_bool failed;
} rex_text;

void rex_text_init(rex_text *text, char *data, rex_size capacity);
rex_bool rex_text_append_n(rex_text *text, const char *value, rex_size length);
rex_bool rex_text_append(rex_text *text, const char *value);
rex_bool rex_text_append_char(rex_text *text, char value);
rex_bool rex_text_append_ulong(rex_text *text, unsigned long value);
rex_bool rex_text_append_long(rex_text *text, long value);
rex_bool rex_text_append_ulong_padded(rex_text *text, unsigned long value, rex_size width);
rex_bool
rex_text_append_hex_ulong(rex_text *text, unsigned long value, rex_size width, rex_bool uppercase);

#endif
