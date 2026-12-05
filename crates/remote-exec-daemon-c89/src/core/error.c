#include "rex/rex_error.h"
#include "rex/rex_buf.h"

void rex_error_clear(rex_error *err)
{
    if (err == NULL)
        return;
    err->code = REX_OK;
    err->message[0] = '\0';
}

void rex_error_set(rex_error *err, rex_result code, const char *message)
{
    if (err == NULL)
        return;
    err->code = code;
    rex_strlcpy(
        err->message,
        (message != NULL) ? message : rex_result_name(code),
        sizeof(err->message)
    );
}

const char *rex_result_name(rex_result code)
{
    switch (code) {
    case REX_OK:
        return "ok";
    case REX_ERR_INVALID:
        return "invalid";
    case REX_ERR_NOMEM:
        return "no-memory";
    case REX_ERR_IO:
        return "io";
    case REX_ERR_TIMEOUT:
        return "timeout";
    case REX_ERR_CLOSED:
        return "closed";
    case REX_ERR_AGAIN:
        return "again";
    case REX_ERR_UNSUPPORTED:
        return "unsupported";
    case REX_ERR_INTERNAL:
        return "internal";
    case REX_ERR_INTERRUPTED:
        return "interrupted";
    }
    return "unknown";
}
