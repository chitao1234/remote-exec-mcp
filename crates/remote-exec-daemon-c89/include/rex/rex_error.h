#ifndef REX_ERROR_H
#define REX_ERROR_H

#include "rex/rex_types.h"

typedef enum {
    REX_OK = 0,
    REX_ERR_INVALID,
    REX_ERR_NOMEM,
    REX_ERR_IO,
    REX_ERR_TIMEOUT,
    REX_ERR_CLOSED,
    /* Temporary refusal: this submission was not accepted; retain it and
       retry after capacity/readiness changes. The resource remains usable. */
    REX_ERR_AGAIN,
    REX_ERR_UNSUPPORTED,
    REX_ERR_INTERNAL,
    /* A graceful stop was requested. The operation did not complete; unwind
       to the stop boundary. This is not an I/O failure and is not logged as
       one. Output parameters still report any progress already made. */
    REX_ERR_INTERRUPTED
} rex_result;

typedef struct {
    rex_result code;
    char message[256];
} rex_error;

REX_INLINE void rex_error_clear(rex_error *err)
{
    if (err == NULL)
        return;
    err->code = REX_OK;
    err->message[0] = '\0';
}

void rex_error_set(rex_error *err, rex_result code, const char *message);
const char *rex_result_name(rex_result code);

#endif
