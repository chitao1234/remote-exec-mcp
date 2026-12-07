#ifndef REX_REVERSE_TRANSFER_INTERNAL_H
#define REX_REVERSE_TRANSFER_INTERNAL_H

#include "reverse_internal.h"

void reverse_transfer_abort_slots(link_state *link);
rex_result reverse_transfer_abort_stream(link_state *link, rex_u32 stream_id, rex_error *err);
rex_result reverse_transfer_process_input(
    daemon_state *daemon,
    link_state *link,
    exec_stream *stream,
    rex_error *err
);
rex_result reverse_transfer_expire(link_state *link, rex_time now, rex_error *err);
int reverse_transfer_active(const link_state *link);
rex_transfer *reverse_transfer_find(link_state *link, rex_u32 stream_id);
rex_result reverse_transfer_stream_failed(
    daemon_state *daemon,
    link_state *link,
    rex_u32 stream_id,
    rex_error *err
);
rex_result reverse_transfer_send_link(
    void *ctx,
    rex_u32 stream_id,
    rex_message_kind kind,
    const void *data,
    rex_size len,
    rex_error *err
);
rex_u32 reverse_transfer_window_link(void *ctx, rex_u32 stream_id);
rex_result reverse_transfer_open(
    daemon_state *daemon,
    link_state *link,
    exec_stream *stream,
    rex_view body,
    int importing,
    rex_error *err
);
rex_result reverse_transfer_flush(
    daemon_state *daemon,
    link_state *link,
    rex_bool *made_progress,
    rex_error *err
);

#endif
