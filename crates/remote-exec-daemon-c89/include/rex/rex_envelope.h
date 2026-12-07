#ifndef REX_ENVELOPE_H
#define REX_ENVELOPE_H

#include "rex/rex_types.h"
#include "rex/rex_error.h"
#include "rex/rex_buf.h"
#include "rex/rex_wire.h"
#include "rex/generated/messages.h"

typedef enum {
    REX_ENVELOPE_OK = 0,
    REX_ENVELOPE_TRUNCATED,
    REX_ENVELOPE_INVALID
} rex_envelope_status;

rex_result rex_envelope_encode(rex_buf *out, rex_message_kind kind, rex_view body, rex_error *err);
/* Prepend framing in the same owned buffer. Existing headroom avoids moving
   the body; otherwise reserve and shift it once. Failure retains the body. */
rex_result rex_envelope_wrap(rex_buf *body, rex_message_kind kind, rex_error *err);

rex_envelope_status rex_envelope_decode(
    rex_view input,
    rex_message_kind *kind,
    rex_view *body,
    rex_size *consumed,
    rex_error *err
);

/* max_envelope_bytes == 0 disables the local limit; the protocol and per-kind
   limits still apply. */
rex_envelope_status rex_envelope_decode_limited(
    rex_view input,
    rex_u64 max_envelope_bytes,
    rex_message_kind *kind,
    rex_view *body,
    rex_size *consumed,
    rex_error *err
);

#endif
