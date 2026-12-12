#include "runtime_backend.h"

#include <assert.h>
#include <stdlib.h>
#include <string.h>

struct rex_net {
    struct rex_net *next;
    runtime_test_net state;
};
static rex_net *nets;

rex_net *runtime_test_net_open(void)
{
    rex_net *net = (rex_net *)calloc(1U, sizeof(*net));
    assert(net != NULL);
    net->state.send_allowance = REX_SIZE_MAX;
    net->state.send_chunk = 16384U;
    net->next = nets;
    nets = net;
    ++runtime_test.net_count;
    return net;
}
runtime_test_net *runtime_test_net_state(rex_net *net)
{
    assert(net != NULL);
    return &net->state;
}
void runtime_test_net_feed(rex_net *net, const void *data, rex_size len)
{
    rex_result result;
    assert(net != NULL && !net->state.closed);
    result = rex_buf_append(&net->state.input, data, len, NULL);
    assert(result == REX_OK);
    (void)result;
}
void runtime_test_net_cleanup(void)
{
    while (nets != NULL) {
        rex_net *next = nets->next;
        assert(nets->state.closed);
        rex_buf_free(&nets->state.input);
        rex_buf_free(&nets->state.output);
        free(nets);
        nets = next;
    }
}
rex_result rex_net_connect_begin(const char *host, rex_u16 port, rex_net **out, rex_error *err)
{
    REX_UNUSED(host);
    REX_UNUSED(port);
    REX_UNUSED(err);
    *out = runtime_test_net_open();
    return REX_OK;
}
rex_result rex_net_connect_finish(rex_net *net, rex_bool *ready, rex_error *err)
{
    assert(net != NULL && ready != NULL);
    REX_UNUSED(err);
    *ready = REX_TRUE;
    return REX_OK;
}
rex_result rex_net_wait_readable(rex_net *net, rex_u32 ms, rex_error *err)
{
    assert(net != NULL && !net->state.closed);
    REX_UNUSED(err);
    runtime_test_advance(rex_duration_ms(ms));
    return REX_ERR_TIMEOUT;
}
rex_result
rex_net_listen(const char *host, rex_u16 port, rex_net **out, rex_u16 *bound, rex_error *err)
{
    REX_UNUSED(host);
    REX_UNUSED(err);
    *out = runtime_test_net_open();
    *bound = port != 0U ? port : 1U;
    return REX_OK;
}
rex_result rex_net_accept(rex_net *net, rex_u32 ms, rex_net **out, rex_error *err)
{
    assert(net != NULL && !net->state.closed);
    REX_UNUSED(err);
    *out = NULL;
    runtime_test_advance(rex_duration_ms(ms));
    return REX_ERR_TIMEOUT;
}
rex_result rex_net_wait_writable(rex_net *net, rex_u32 ms, rex_error *err)
{
    assert(net != NULL && !net->state.closed);
    ++net->state.writable_calls;
    runtime_test_advance(rex_duration_ms(ms));
    rex_error_set(err, REX_ERR_TIMEOUT, "socket send timed out");
    return REX_ERR_TIMEOUT;
}
rex_result
rex_net_send_partial(rex_net *net, const void *data, rex_size len, rex_size *sent, rex_error *err)
{
    runtime_test_net *state = runtime_test_net_state(net);
    assert(!state->closed);
    ++state->send_calls;
    *sent = 0U;
    if (state->send_allowance == 0U)
        return REX_ERR_AGAIN;
    if (len > state->send_allowance)
        len = state->send_allowance;
    if (len > state->send_chunk)
        len = state->send_chunk;
    if (rex_buf_append(&state->output, data, len, err) != REX_OK)
        return REX_ERR_NOMEM;
    state->send_allowance -= len;
    *sent = len;
    return REX_OK;
}
rex_result
rex_net_recv(rex_net *net, void *data, rex_size cap, rex_size *got, rex_u32 ms, rex_error *err)
{
    runtime_test_net *state = runtime_test_net_state(net);
    assert(!state->closed);
    REX_UNUSED(err);
    ++state->recv_calls;
    *got = state->input.len < cap ? state->input.len : cap;
    if (*got != 0U) {
        memcpy(data, state->input.data, *got);
        rex_buf_consume(&state->input, *got);
        return REX_OK;
    }
    if (state->eof)
        return REX_OK;
    runtime_test_advance(rex_duration_ms(ms));
    return REX_ERR_TIMEOUT;
}
void rex_net_close(rex_net *net)
{
    if (net == NULL)
        return;
    assert(!net->state.closed && runtime_test.net_count != 0U);
    net->state.closed = 1;
    --runtime_test.net_count;
    ++runtime_test.net_closes;
    runtime_test.last_closed_net = net;
}
