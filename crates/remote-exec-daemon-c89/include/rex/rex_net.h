#ifndef REX_NET_H
#define REX_NET_H

#include "rex/rex_types.h"
#include "rex/rex_error.h"

typedef struct rex_net rex_net;

/* All sockets stay non-blocking. Connect begins without waiting; finish only
   resolves a started connect, and the caller supplies the wait. Accept and
   recv wait explicitly up to timeout_ms; send_partial never waits for space. */
rex_result rex_net_connect_begin(const char *host, rex_u16 port, rex_net **out, rex_error *err);
rex_result rex_net_connect_finish(rex_net *net, rex_bool *ready, rex_error *err);
/* Waits until the socket is readable or the timeout expires. */
rex_result rex_net_wait_readable(rex_net *net, rex_u32 timeout_ms, rex_error *err);
/* Binds and listens on all local interfaces when host is NULL or empty.
   A zero port selects an ephemeral port and reports the bound port in
   *port_out. */
rex_result
rex_net_listen(const char *host, rex_u16 port, rex_net **out, rex_u16 *port_out, rex_error *err);
/* Waits up to timeout_ms for an inbound connection. AGAIN means an accepted
   connection was discarded during setup; the listener remains usable. */
rex_result rex_net_accept(rex_net *listener, rex_u32 timeout_ms, rex_net **out, rex_error *err);
/* Waits until the non-blocking socket can accept more bytes. */
rex_result rex_net_wait_writable(rex_net *net, rex_u32 timeout_ms, rex_error *err);
/* Progress returns REX_OK with *sent > 0, possibly less than len.
   REX_ERR_AGAIN means the socket would block and *sent == 0. */
rex_result
rex_net_send_partial(rex_net *net, const void *data, rex_size len, rex_size *sent, rex_error *err);
/* Returns REX_ERR_TIMEOUT when no bytes arrive in time; *got == 0 means EOF. */
rex_result rex_net_recv(
    rex_net *net,
    void *data,
    rex_size capacity,
    rex_size *got,
    rex_u32 timeout_ms,
    rex_error *err
);
void rex_net_close(rex_net *net);

#endif
