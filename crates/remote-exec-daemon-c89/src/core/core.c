#include "rex/rex_core.h"

#include <string.h>

rex_result rex_core_init(
    rex_core *core,
    rex_port *port,
    const rex_config *config,
    rex_error *err
)
{
    rex_u32 block_count;
    rex_result result;

    if (core == NULL || port == NULL || config == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid core arguments");
        return REX_ERR_INVALID;
    }
    memset(core, 0, sizeof(*core));
    core->port = port;
    core->config = *config;
    core->stopping = REX_FALSE;

    if (config->max_open_sessions >= 64U)
        block_count = 256U;
    else
        block_count = config->max_open_sessions * 4U;
    if (block_count < 4U)
        block_count = 4U;

    result = rex_block_pool_init(&core->blocks, 16384U, block_count, err);
    if (result != REX_OK) {
        memset(core, 0, sizeof(*core));
        return result;
    }
    rex_port_set_block_pool(port, &core->blocks);
    core->started_ms = rex_port_now_ms(port);
    return REX_OK;
}

void rex_core_shutdown(rex_core *core)
{
    if (core == NULL)
        return;
    rex_block_pool_free(&core->blocks);
    memset(core, 0, sizeof(*core));
}

void rex_core_request_stop(rex_core *core)
{
    if (core != NULL)
        core->stopping = REX_TRUE;
}

rex_result rex_core_poll(rex_core *core, rex_u32 timeout_ms, rex_error *err)
{
    rex_event event;
    int got;

    if (core == NULL || core->port == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid core poll");
        return REX_ERR_INVALID;
    }
    memset(&event, 0, sizeof(event));
    got = rex_port_wait_event(core->port, &event, timeout_ms);
    if (got < 0) {
        rex_error_set(err, REX_ERR_IO, "port event wait failed");
        return REX_ERR_IO;
    }
    if (got == 0)
        return REX_OK;

    /* The reverse runtime owns the protocol state machine.  This poll is only
       used by the self-test, so drain the event and return its block. */
    if (event.block != NULL)
        rex_block_release(&core->blocks, event.block);
    return REX_OK;
}

rex_result rex_core_run(rex_core *core, rex_error *err)
{
    rex_result result;

    if (core == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid core");
        return REX_ERR_INVALID;
    }
    while (!core->stopping) {
        result = rex_core_poll(core, 100U, err);
        if (result != REX_OK)
            return result;
    }
    return REX_OK;
}
