#ifndef REX_TRANSFER_H
#define REX_TRANSFER_H

#include "rex/rex_types.h"
#include "rex/rex_error.h"
#include "rex/rex_buf.h"
#include "rex/rex_time.h"
#include "rex/generated/messages.h"
#include "rex/generated/wire_types.h"

/* Single-threaded: a transfer and its send/window callbacks must be used
   from the daemon event-loop owner. No internal locking is provided. */
typedef struct rex_transfer rex_transfer;

typedef rex_result (*rex_transfer_send_fn)(
    void *ctx,
    rex_u32 stream_id,
    rex_message_kind kind,
    const void *data,
    rex_size len,
    rex_error *err
);
typedef rex_u32 (*rex_transfer_window_fn)(void *ctx, rex_u32 stream_id);

/* The transfer copies this table but borrows ctx. ctx must outlive the
   transfer and every callback invocation. */
typedef struct {
    void *ctx;
    rex_transfer_send_fn send;
    rex_transfer_window_fn window;
} rex_transfer_io;

typedef struct {
    rex_u64 max_archive_bytes;
    rex_u64 max_entry_bytes;
    rex_u64 max_entries;
    rex_u64 max_path_bytes;
    rex_u64 max_envelope_bytes;
    rex_u64 request_timeout_ms;
} rex_transfer_limits;

/* Open returns owned state in *out for both prepared work and typed rejection.
   Non-OK with *out != NULL means its terminal reply cannot be encoded: free
   the state and reset the stream, without generating another Error reply.
   Non-OK with *out == NULL means initialization did not produce a reply. */
rex_result rex_transfer_export_open(
    rex_transfer **out,
    const rex_transfer_io *io,
    rex_u32 stream_id,
    rex_u16 protocol_minor,
    const char *daemon_id,
    const char *instance,
    const rex_wire_ExportOpen *open,
    const rex_transfer_limits *limits,
    rex_error *err
);
rex_result rex_transfer_import_open(
    rex_transfer **out,
    const rex_transfer_io *io,
    rex_u32 stream_id,
    rex_u16 protocol_minor,
    const char *daemon_id,
    const char *instance,
    const rex_wire_ImportOpen *open,
    const rex_transfer_limits *limits,
    rex_error *err
);
/* The caller retains input; handled complete frames are consumed. An import
   removal step may yield with its initiating frame still at the head.
   made_progress reports consumed frames or work stepped.
   Operation failures are queued as typed terminal replies, including the
   destination's partial outcome. OK may mean such a reply is pending.
   These rules also apply to expire. Non-OK means protocol progress cannot
   continue: the stream owner must abort, without sending another typed error.
   Send AGAIN retains the exact pending frame and never repeats filesystem work. */
rex_result rex_transfer_process(
    rex_transfer *transfer,
    rex_buf *input,
    unsigned max_frames,
    rex_time now,
    rex_bool *made_progress,
    rex_error *err
);
rex_result rex_transfer_flush(
    rex_transfer *transfer,
    rex_size budget,
    rex_time now,
    rex_bool *made_progress,
    rex_error *err
);
rex_result rex_transfer_expire(rex_transfer *transfer, rex_time now, rex_error *err);
void rex_transfer_touch(rex_transfer *transfer, rex_time now);
int rex_transfer_finished(const rex_transfer *transfer);
int rex_transfer_failed(const rex_transfer *transfer);
void rex_transfer_abort(rex_transfer *transfer);
void rex_transfer_free(rex_transfer *transfer);

#endif
