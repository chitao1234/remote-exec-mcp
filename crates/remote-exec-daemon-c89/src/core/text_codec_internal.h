#ifndef REX_TEXT_CODEC_INTERNAL_H
#define REX_TEXT_CODEC_INTERNAL_H
#include "rex/rex_text_codec.h"

/* Small label mapping only; character mappings belong to the system. */
rex_result rex_text_codec_name(rex_str label, char *out, rex_size capacity);
rex_text_status rex_text_utf8_next(const rex_u8 *, rex_size, rex_size *, rex_u32 *, rex_bool);
rex_size rex_text_utf8_put(rex_u8 *, rex_u32);
rex_text_status
rex_text_utf8_copy(const rex_u8 *, rex_size, rex_size *, rex_u8 *, rex_size, rex_size *, rex_bool);
#endif
