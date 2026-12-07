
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
    REX_UNUSED(daemon);
    *made_progress = REX_FALSE;
    while (link->transport.tx_offset < link->transport.tx.len) {
        rex_size sent = 0U;
        rex_result result;

        if (link->transport.tx.data == NULL) {
            rex_log_line line;
            rex_log_begin(&line, REX_LOG_ERROR, "reverse", "tx buffer is null");
            rex_log_uint(&line, "len", link->transport.tx.len);
            rex_log_uint(&line, "offset", link->transport.tx_offset);
            rex_log_flush(&line);
            link->transport.tx_offset = 0U;
            rex_buf_clear(&link->transport.tx);
            return REX_ERR_INTERNAL;
        }
        result = rex_net_send_partial(
            link->transport.net,
            link->transport.tx.data + link->transport.tx_offset,
            link->transport.tx.len - link->transport.tx_offset,
            &sent,
            err
        );
        if (result == REX_ERR_AGAIN)
            return REX_OK;
        if (result != REX_OK) {
            rex_log_line line;
            rex_log_begin(&line, REX_LOG_ERROR, "reverse", "tx send failed");
            rex_log_uint(&line, "len", link->transport.tx.len);
            rex_log_uint(&line, "offset", link->transport.tx_offset);
            rex_log_uint(&line, "cap", link->transport.tx.cap);
            rex_log_str(&line, "message", (err != NULL) ? err->message : "");
            rex_log_flush(&line);
            return result;
        }
        result = rex_yamux_consume_output(link->mux, sent, err);
        if (result != REX_OK)
            return result;
        link->transport.tx_offset += sent;
        if (sent != 0U)
            *made_progress = REX_TRUE;
    }
    if (link->transport.tx_offset == link->transport.tx.len) {
        rex_buf_clear(&link->transport.tx);
        link->transport.tx_offset = 0U;
    }
    return REX_OK;
}

rex_result reverse_transport_fill(link_state *link, rex_bool *made_progress, rex_error *err)
{
    rex_size copied = 0U;
    rex_result result;

    *made_progress = REX_FALSE;
    if (link->transport.tx_offset != link->transport.tx.len)
        return REX_OK;
    result = rex_buf_reserve(&link->transport.tx, REVERSE_TX_BATCH_BYTES, err);
    if (result != REX_OK)
        return result;
    /* This is a bounded serialization cache. The mux still owns every byte
       and keeps its capacity charged until reverse_transport_flush reports socket progress. */
    result = rex_yamux_copy_output(
        link->mux,
        link->transport.tx.data,
        REVERSE_TX_BATCH_BYTES,
        &copied,
        err
    );
    if (result != REX_OK)
        return result;
    link->transport.tx_offset = 0U;
    link->transport.tx.len = copied;
    *made_progress = copied != 0U;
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

rex_u32 reverse_transport_remaining_timeout_ms(rex_time deadline)
{
    rex_u64 remaining = rex_duration_value(rex_time_remaining(rex_time_now(), deadline));

    if (remaining > REX_U64_C(0xFFFFFFFF))
        remaining = REX_U64_C(0xFFFFFFFF);
    return (rex_u32)remaining;
}

rex_result reverse_transport_recv_exact(
    link_state *link,
    void *data,
    rex_size len,
    rex_time deadline,
    rex_error *err
)
{
    rex_u8 *bytes = (rex_u8 *)data;
    rex_size offset = 0U;

    while (offset < len) {
        rex_size got = 0U;
        rex_u32 remaining = reverse_transport_remaining_timeout_ms(deadline);
        rex_result result;

        if (remaining == 0U) {
            rex_error_set(err, REX_ERR_TIMEOUT, "reverse registration timed out");
            return REX_ERR_TIMEOUT;
        }
        result =
            rex_net_recv(link->transport.net, bytes + offset, len - offset, &got, remaining, err);
        if (result == REX_ERR_TIMEOUT) {
            rex_error_set(err, REX_ERR_TIMEOUT, "reverse registration timed out");
            return REX_ERR_TIMEOUT;
        }
        if (result != REX_OK)
            return result;
        if (got == 0U) {
            rex_error_set(err, REX_ERR_CLOSED, "reverse connection closed during registration");
            return REX_ERR_CLOSED;
        }
        offset += got;
    }
    return REX_OK;
}

void reverse_transport_init(link_state *link)
{
    memset(&link->transport, 0, sizeof(link->transport));
    rex_buf_init(&link->transport.tx);
}

void reverse_transport_close(link_state *link)
{
    if (link->transport.net != NULL) {
        rex_net_close(link->transport.net);
        link->transport.net = NULL;
    }
}

void reverse_transport_reset(link_state *link)
{
    rex_buf_free(&link->transport.tx);
    rex_buf_init(&link->transport.tx);
    link->transport.tx_offset = 0U;
}

void reverse_transport_set_net(link_state *link, rex_net *net)
{
    link->transport.net = net;
}

rex_result reverse_transport_connect(
    link_state *link,
    const char *host,
    rex_u16 port,
    rex_u32 timeout_ms,
    rex_error *err
)
{
    rex_net *net = NULL;
    rex_result result = rex_net_connect(host, port, timeout_ms, &net, err);

    if (result == REX_OK)
        reverse_transport_set_net(link, net);
    return result;
}

rex_size reverse_transport_pending(const link_state *link)
{
    if (link->transport.tx.len <= link->transport.tx_offset)
        return 0U;
    return link->transport.tx.len - link->transport.tx_offset;
}

rex_result reverse_transport_send_all(
    link_state *link,
    const void *data,
    rex_size len,
    rex_time deadline,
    const char *timeout_message,
    rex_error *err
)
{
    const rex_u8 *bytes = (const rex_u8 *)data;
    rex_size offset = 0U;

    while (offset < len) {
        rex_size sent = 0U;
        rex_u32 remaining = reverse_transport_remaining_timeout_ms(deadline);
        rex_result result;

        if (remaining == 0U) {
            rex_error_set(err, REX_ERR_TIMEOUT, timeout_message);
            return REX_ERR_TIMEOUT;
        }
        result =
            rex_net_send_partial(link->transport.net, bytes + offset, len - offset, &sent, err);
        if (result == REX_ERR_AGAIN) {
            result = rex_net_wait_writable(link->transport.net, remaining, err);
            if (result == REX_ERR_TIMEOUT) {
                rex_error_set(err, REX_ERR_TIMEOUT, timeout_message);
                return REX_ERR_TIMEOUT;
            }
            if (result == REX_OK)
                continue;
            return result;
        }
        if (result != REX_OK)
            return result;
        if (sent == 0U) {
            rex_error_set(err, REX_ERR_CLOSED, "reverse registration send closed");
            return REX_ERR_CLOSED;
        }
        offset += sent;
    }
    return REX_OK;
}
