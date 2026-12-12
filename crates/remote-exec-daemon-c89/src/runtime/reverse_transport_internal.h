#ifndef REX_REVERSE_TRANSPORT_INTERNAL_H
#define REX_REVERSE_TRANSPORT_INTERNAL_H

#include "reverse_internal.h"

void reverse_transport_init(link_state *link);
void reverse_transport_close(link_state *link);
void reverse_transport_set_net(link_state *link, rex_net *net);
rex_size reverse_transport_pending(const link_state *link);
rex_result reverse_transport_flush(
    daemon_state *daemon,
    link_state *link,
    rex_bool *made_progress,
    rex_error *err
);
rex_result reverse_transport_poll(
    link_state *link,
    rex_u32 first_timeout_ms,
    rex_bool *got_input,
    rex_bool *peer_closed,
    rex_error *err
);
#endif
