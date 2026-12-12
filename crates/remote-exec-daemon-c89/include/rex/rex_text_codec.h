#ifndef REX_TEXT_CODEC_H
#define REX_TEXT_CODEC_H

#include "rex/rex_wire.h"

typedef struct rex_text_codec rex_text_codec;
typedef enum {
    REX_TEXT_INPUT,
    REX_TEXT_OUTPUT,
    REX_TEXT_DONE,
    REX_TEXT_INVALID
} rex_text_status;

/* A codec belongs to one text stream. NULL is the strict UTF-8 identity codec.
   Labels select an installed system encoding; no detection or substitution.
   encode selects UTF-8 -> file bytes, otherwise file bytes -> UTF-8. */
rex_result
rex_text_codec_open(rex_text_codec **out, rex_str label, rex_bool encode, rex_error *err);
void rex_text_codec_free(rex_text_codec *codec);
rex_result rex_text_codec_reset(rex_text_codec *codec);
/* Unconsumed input stays with the caller, including incomplete trailing bytes.
   Written output is valid even when a later input sequence reports INVALID.
   Keep calling with final=true until DONE, draining OUTPUT in between. */
rex_text_status rex_text_codec_step(
    rex_text_codec *codec,
    const rex_u8 *input,
    rex_size len,
    rex_size *consumed,
    rex_u8 *output,
    rex_size capacity,
    rex_size *written,
    rex_bool final
);

#endif
