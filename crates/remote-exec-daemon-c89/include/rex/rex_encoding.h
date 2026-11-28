#ifndef REX_ENCODING_H
#define REX_ENCODING_H

#include "rex/rex_types.h"
#include "rex/rex_buf.h"
#include "rex/rex_error.h"

typedef struct rex_encoding rex_encoding;

rex_result rex_encoding_create(rex_encoding **out, rex_error *err);
void rex_encoding_destroy(rex_encoding *encoding);
rex_bool rex_encoding_is_identity(const rex_encoding *encoding);
/* Converts a broker UTF-8 string to the process codepage.  The result is
   allocated with malloc() and must be freed by the caller. */
rex_result rex_encoding_input(
    const char *text,
    char **out,
    rex_error *err
);
/* Converts one output chunk to UTF-8.  Incomplete input is retained in
   carry; flush emits a replacement for an incomplete trailing sequence. */
rex_result rex_encoding_output(
    rex_encoding *encoding,
    const void *data,
    rex_size len,
    rex_buf *carry,
    rex_buf *out,
    rex_bool flush,
    rex_bool *used_fallback,
    rex_error *err
);

#endif
