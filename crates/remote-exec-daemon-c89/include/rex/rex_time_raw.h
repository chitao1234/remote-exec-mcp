#ifndef REX_TIME_RAW_H
#define REX_TIME_RAW_H

#include "rex/rex_time.h"

/* Explicit raw conversions for wire/log boundaries, synthetic tests, and
   identifier generation. Runtime code should keep rex_time values. */
rex_time rex_time_from_ms(rex_u64 ms);
rex_u64 rex_time_ms(rex_time value);

#endif
