
#include <string.h>

#include "rex/rex_net.h"
#include "rex/rex_runtime.h"
#include "rex/rex_time_raw.h"
#include "rex/rex_yamux.h"
#include "reverse_internal.h"
#include "reverse_transport_internal.h"

rex_result reverse_transport_flush(
    daemon_state *daemon,
    link_state *link,
    rex_bool *made_progress,
    rex_error *err
)
{
    rex_size budget = REVERSE_TX_BATCH_BYTES;

    REX_UNUSED(daemon);
    *made_progress = REX_FALSE;
    while (budget != 0U) {
        const rex_u8 *data = NULL;
        rex_size len = 0U;
        rex_size sent = 0U;
        rex_result result = rex_yamux_peek_output(link->mux, &data, &len, err);

        if (result != REX_OK)
            return result;
        if (len == 0U)
            return REX_OK;
        if (len > budget)
            len = budget;
        /* The mux owns these bytes through the socket call. No borrowed
           pointer survives consumption or the next event-loop turn. */
        result = rex_net_send_partial(link->transport.net, data, len, &sent, err);
        if (result == REX_ERR_AGAIN)
            return REX_OK;
        if (result != REX_OK)
            return result;
        if (sent == 0U || sent > len) {
            rex_error_set(err, REX_ERR_IO, "socket send made invalid progress");
            return REX_ERR_IO;
        }
        result = rex_yamux_consume_output(link->mux, sent, err);
        if (result != REX_OK)
            return result;
        budget -= sent;
        *made_progress = REX_TRUE;
    }
    return REX_OK;
}

rex_result reverse_transport_poll(
    link_state *link,
    rex_u32 first_timeout_ms,
    rex_bool *got_input,
    rex_bool *peer_closed,
    rex_error *err
)
{
    rex_size total = 0U;

    *got_input = REX_FALSE;
    *peer_closed = REX_FALSE;
    while (total < REVERSE_INPUT_BUDGET && !rex_yamux_input_blocked(link->mux)) {
        rex_u8 *buffer = NULL;
        rex_size capacity = 0U;
        rex_size got = 0U;
        rex_result result = rex_yamux_input_reserve(link->mux, &buffer, &capacity, err);

        if (result == REX_ERR_AGAIN)
            break;
        if (result != REX_OK)
            return result;
        if (capacity == 0U)
            break;
        if (capacity > REVERSE_INPUT_BUDGET - total)
            capacity = REVERSE_INPUT_BUDGET - total;
        result = rex_net_recv(link->transport.net, buffer, capacity, &got, first_timeout_ms, err);
        first_timeout_ms = 0U;
        if (result == REX_ERR_TIMEOUT)
            break;
        if (result != REX_OK)
            return result;
        if (got == 0U) {
            *peer_closed = REX_TRUE;
            break;
        }
        result = rex_yamux_input_commit(link->mux, got, err);
        if (result != REX_OK)
            return result;
        *got_input = REX_TRUE;
        total += got;
        if (got < capacity)
            break;
    }
    return REX_OK;
}

void reverse_transport_init(link_state *link)
{
    memset(&link->transport, 0, sizeof(link->transport));
}

void reverse_transport_close(link_state *link)
{
    if (link->transport.net != NULL) {
        rex_net_close(link->transport.net);
        link->transport.net = NULL;
    }
}

void reverse_transport_set_net(link_state *link, rex_net *net)
{
    link->transport.net = net;
}

rex_size reverse_transport_pending(const link_state *link)
{
    return link != NULL ? rex_yamux_output_bytes(link->mux) : 0U;
}
