#ifndef REX_REVERSE_TRANSPORT_INTERNAL_H
#define REX_REVERSE_TRANSPORT_INTERNAL_H

#include "reverse_internal.h"

void reverse_transport_init(link_state *link);
void reverse_transport_close(link_state *link);
void reverse_transport_reset(link_state *link);
void reverse_transport_set_net(link_state *link, rex_net *net);
rex_result reverse_transport_connect(
    link_state *link,
    const char *host,
    rex_u16 port,
    rex_u32 timeout_ms,
    rex_error *err
);
rex_size reverse_transport_pending(const link_state *link);
rex_result reverse_transport_flush(
    daemon_state *daemon,
    link_state *link,
    rex_bool *made_progress,
    rex_error *err
);
rex_result reverse_transport_fill(link_state *link, rex_bool *made_progress, rex_error *err);
rex_result reverse_transport_poll(
    link_state *link,
    rex_u32 first_timeout_ms,
    rex_bool *got_input,
    rex_bool *peer_closed,
    rex_error *err
);
rex_u32 reverse_transport_remaining_timeout_ms(rex_time deadline);
rex_result reverse_transport_recv_exact(
    link_state *link,
    void *data,
    rex_size len,
    rex_time deadline,
    rex_error *err
);
rex_result reverse_transport_send_all(
    link_state *link,
    const void *data,
    rex_size len,
    rex_time deadline,
    const char *timeout_message,
    rex_error *err
);

#endif
