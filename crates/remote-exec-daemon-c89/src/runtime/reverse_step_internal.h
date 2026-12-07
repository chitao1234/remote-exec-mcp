#ifndef REX_REVERSE_STEP_INTERNAL_H
#define REX_REVERSE_STEP_INTERNAL_H
#include "reverse_internal.h"

/* The step leaves socket/event waits to the caller. The loop consumes this
   derived decision immediately; it is not saved alongside resource state. */
typedef enum {
    REVERSE_STEP_PROGRESS,
    REVERSE_STEP_WAIT_NETWORK,
    REVERSE_STEP_WAIT_SOURCE,
    REVERSE_STEP_CLOSED
} reverse_step_action;
typedef struct {
    reverse_step_action action;
    rex_u32 wait_ms;
} reverse_step;
rex_result reverse_link_step(daemon_state *, link_state *, reverse_step *, rex_error *);
rex_result reverse_direct_process_link(daemon_state *, link_state *, rex_bool *, rex_bool *);
rex_result reverse_process_direct_candidate(daemon_state *, rex_bool *);
#if defined(REX_RUNTIME_TEST)
rex_u32 reverse_test_next_backoff(rex_u32);
rex_bool reverse_test_stop_result(rex_core *, rex_result);
#endif
#endif
