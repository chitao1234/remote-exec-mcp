#ifndef REX_CORE_H
#define REX_CORE_H

#include "rex/rex_block.h"
#include "rex/rex_config.h"
#include "rex/rex_port.h"

typedef struct {
    rex_port *port;
    rex_config config;
    rex_block_pool blocks;
    rex_bool stopping;
    rex_u64 started_ms;
} rex_core;

rex_result rex_core_init(
    rex_core *core,
    rex_port *port,
    const rex_config *config,
    rex_error *err
);
void rex_core_shutdown(rex_core *core);
void rex_core_request_stop(rex_core *core);
rex_result rex_core_poll(rex_core *core, rex_u32 timeout_ms, rex_error *err);
rex_result rex_core_run(rex_core *core, rex_error *err);

#endif
