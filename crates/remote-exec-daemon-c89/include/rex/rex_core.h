#ifndef REX_CORE_H
#define REX_CORE_H

#include "rex/rex_block.h"
#include "rex/rex_config.h"
#include "rex/rex_runtime.h"

typedef enum {
    REX_STOP_NONE = 0,
    REX_STOP_SIGNAL,
    REX_STOP_SHUTDOWN,
    REX_STOP_COMPLETED,
    REX_STOP_ERROR
} rex_stop_reason;

typedef struct {
    rex_loop *loop;
    rex_spawner *spawner;
    rex_config config;
    rex_block_pool blocks;
    rex_stop_reason stop_reason;
    rex_time started;
} rex_core;

const char *rex_stop_reason_name(rex_stop_reason reason);

rex_result rex_core_init(
    rex_core *core,
    rex_loop *loop,
    rex_spawner *spawner,
    const rex_config *config,
    rex_error *err
);
void rex_core_shutdown(rex_core *core);
rex_result rex_core_self_test(rex_core *core, rex_error *err);

#if defined(REX_PORT_TEST)
void rex_core_test_self_test_command(const char *command);
#endif

#endif
