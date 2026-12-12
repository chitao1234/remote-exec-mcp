#ifndef REX_UTF8_H
#define REX_UTF8_H

#include "rex/rex_types.h"

/* Sequence checks shared by strict validation and output sanitizers. The
   length includes the first byte; zero means an invalid first byte. */
REX_INLINE rex_size rex_utf8_sequence_length(rex_u8 first)
{
    if (first < 0x80U)
        return 1U;
    if (first >= 0xC2U && first <= 0xDFU)
        return 2U;
    if (first >= 0xE0U && first <= 0xEFU)
        return 3U;
    if (first >= 0xF0U && first <= 0xF4U)
        return 4U;
    return 0U;
}

/* offset is the continuation position, starting at one. */
REX_INLINE rex_bool rex_utf8_sequence_byte(rex_u8 first, rex_size offset, rex_u8 next)
{
    if (offset > 1U)
        return (next & 0xC0U) == 0x80U;
    if (first == 0xE0U)
        return next >= 0xA0U && next <= 0xBFU;
    if (first == 0xEDU)
        return next >= 0x80U && next <= 0x9FU;
    if (first == 0xF0U)
        return next >= 0x90U && next <= 0xBFU;
    if (first == 0xF4U)
        return next >= 0x80U && next <= 0x8FU;
    return (next & 0xC0U) == 0x80U;
}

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
