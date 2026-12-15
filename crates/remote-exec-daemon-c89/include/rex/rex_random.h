#ifndef REX_RANDOM_H
#define REX_RANDOM_H

#include "rex/rex_types.h"
#include "rex/rex_error.h"

/* Fills out with length bytes from the platform random source. Zero length
   succeeds. A failed source returns REX_ERR_IO without a time-based fallback. */
rex_result rex_random_bytes(void *out, rex_size length, rex_error *err);

#endif
