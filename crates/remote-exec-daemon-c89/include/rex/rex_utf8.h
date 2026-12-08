#ifndef REX_UTF8_H
#define REX_UTF8_H

#include "rex/rex_types.h"

/* Sequence checks shared by strict validation and output sanitizers. The
   length includes the first byte; zero means an invalid first byte. */
rex_size rex_utf8_sequence_length(rex_u8 first);
/* offset is the continuation position, starting at one. */
rex_bool rex_utf8_sequence_byte(rex_u8 first, rex_size offset, rex_u8 next);

typedef struct {
    rex_u8 first;
    rex_u8 length;
    rex_u8 offset;
    rex_u8 failed;
} rex_utf8_validator;

void rex_utf8_validator_init(rex_utf8_validator *validator);
/* A valid incomplete suffix is retained in the state without copying input.
   Invalid input latches failure until init; NULL is valid only at len zero. */
rex_bool rex_utf8_validator_feed(rex_utf8_validator *validator, const rex_u8 *data, rex_size len);
/* Checks completeness without changing state; an incomplete prefix may still
   be completed by another feed. */
rex_bool rex_utf8_validator_finish(const rex_utf8_validator *validator);

/* Convenience check for one complete byte span. */
rex_bool rex_utf8_valid(const rex_u8 *data, rex_size len);

#endif
